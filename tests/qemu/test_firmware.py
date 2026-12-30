import json
import queue
import random
import re
import threading
import time

import httpx
import pytest
from conftest import BUILD, HOST, TEXT, free_port

from espet import Device, Image, NotFound, Rejected, RolledBack, SerialDevice, builds, crash, trace
from espet.device import changed_sectors
from espet.elf import Elf
from espet.errors import NoAnswer
from espet.release import Server, announce


def test_http_api(board):
    d = board.dev
    i = d.info()
    assert i["project"] == "pet-test" and i["version"] == "1.0.0" and i["chip"] == "esp32"
    assert i["id"].startswith("pet-test-") and i["reset_reason"] == "power_on" and not i["safe_mode"]
    page = httpx.get(f"http://{d.host}/pet")
    assert page.status_code == 200 and "/api/pet/" in page.text
    # "/" leads to the page while the app has no use for it. Nothing else does.
    home = httpx.get(f"http://{d.host}/")
    assert home.status_code == 302 and home.headers["location"] == "/pet"
    assert httpx.get(f"http://{d.host}/generate_204").status_code == 404
    assert httpx.post(f"http://{d.host}/", content=b"x").status_code == 404
    assert httpx.get(f"http://{d.host}/api/pet/nothing").json()["error"] == "not found"

    schema = d.schema()
    assert {"level", "label", "mqtt_host"} <= {s["key"] for s in schema["settings"]}
    assert {"echo", "reboot", "rollback", "factory-reset"} <= {c["name"] for c in schema["commands"]}

    # settings: typed, ranged, all or nothing, secrets hidden
    assert d.config()["app"]["level"] == 7
    assert d.set_config({"level": "55", "label": 'a "b" é'})["app"] == {"level": 55, "label": 'a "b" é', "crash_at_start": False, "big": 0}
    for bad in ({"level": 101}, {"level": "x"}, {"nope": 1}, {"label": "changed", "level": -1}):
        with pytest.raises(Rejected) as e:
            d.set_config(bad)
        assert e.value.status in (400, 404)
    assert d.config()["app"]["label"] == 'a "b" é'
    c = d.set_config({"mqtt_pass": "hunter2"})
    assert c["secrets"]["mqtt_pass"] is True and "hunter2" not in json.dumps(d.config())

    # numbers: large ones, text, and the last of two equal keys
    base = f"http://{d.host}/api/pet"
    d.set_config({"big": 10**15})
    assert d.config()["app"]["big"] == 10**15
    r = httpx.patch(f"{base}/config", content=b'{"level": 1, "level": 55}', headers={"X-Pet": "1"})
    assert r.json()["app"]["level"] == 55

    # commands
    assert d.cmd("echo", {"value": 5}) == {"value": 5}
    assert d.cmd("echo", {"value": "-6"}) == {"value": -6}
    assert d.cmd("wifi-scan")["networks"][0]["ssid"] == "qemu"
    assert httpx.get(f"http://{d.host}/hello").text == "hello"  # the app's own route
    for name, args in (("echo", {}), ("echo", {"value": "x"}), ("missing", {})):
        with pytest.raises(Rejected):
            d.cmd(name, args)

    # writes from another site's page are refused, and so is junk
    assert httpx.patch(f"{base}/config", json={"level": 1}).status_code == 403
    assert httpx.post(f"{base}/cmd/factory-reset").status_code == 403
    assert httpx.post(f"{base}/ota", content=b"x" * 500).status_code == 403
    # even when it makes a name of its own lead here
    id = i["id"]
    for name, status in (("evil.example", 403), (f"{id}x.example", 403), ("1.2.3.4.example", 403), ("", 403), ("x" * 100, 403),
                         ("192.168.1.2", 200), ("[fe80::1]:80", 200), (id, 200), (f"{id.upper()}.local:80", 200)):  # fmt: skip
        h = {"Host": name, "X-Pet": "1"}
        assert httpx.get(f"{base}/config", headers=h).status_code == status, name
        assert httpx.post(f"{base}/cmd/echo", json={"value": 1}, headers=h).status_code == status, name
    assert httpx.post(f"{base}/cmd/echo", content=b"{", headers={"X-Pet": "1"}).status_code == 400
    assert httpx.patch(f"{base}/config", content=b"x" * 100_000, headers={"X-Pet": "1"}).status_code == 413
    assert d.config()["app"]["level"] == 55

    tasks = {t["name"] for t in d.cmd("tasks")["tasks"]}
    assert {"esp_pet", "httpd", "app"} <= tasks

    # settings survive a power cut, then clear-app and factory-reset
    board.power_off()
    board.power_on()
    board.wait()
    c = d.config()
    assert c["app"]["level"] == 55 and c["secrets"]["mqtt_pass"]
    d.cmd("clear-app")
    board.wait_boot(3)
    board.wait()
    c = d.config()
    assert c["app"]["level"] == 7 and c["secrets"]["mqtt_pass"]
    d.cmd("factory-reset")
    board.wait_boot(4)
    board.wait()
    assert not d.config()["secrets"]["mqtt_pass"]


def test_good_ota_is_confirmed_and_can_be_undone(board):
    asked = []
    decoder = trace.Decoder(lambda build: asked.append(build) or Elf((BUILD / "pet-test.elf").read_bytes()))
    decoder.read(board.dev.log)
    i = board.dev.ota(board.image("2.0.0"), timeout=150)
    # The version in the text is that of the ELF file, which is the same one here.
    assert "image not confirmed yet" in trace.text(decoder.read(board.dev.log))
    assert asked[1:] == [i["build_id"]] != asked[:1]
    assert i["version"] == "2.0.0" and i["ota"]["slot"] == "ota_1" and i["ota"]["confirmed"]
    board.power_off()
    board.power_on()
    assert board.wait()["version"] == "2.0.0"
    board.dev.cmd("rollback")
    assert board.wait(lambda i: i["version"] == "1.0.0")["ota"]["confirmed"]


def install(board, image) -> int:
    sent = board.dev.push(image)
    board.wait(lambda i: i["ota"]["elf_sha256"] == image.elf_sha256 and i["ota"]["confirmed"], 150)
    return sent


def test_updates_keep_what_the_slot_has(board):
    d = board.dev
    base = board.archive()
    assert "other_elf_sha256" not in d.info()["ota"]  # that slot is empty
    first, second, third = board.image("2.0.0", fill=True), board.image("3.0.0"), board.image("4.0.0", moved=True)
    assert install(board, first) == len(first.data)
    board.archive("2.0.0")
    assert d.info()["ota"]["other_elf_sha256"] == Image.load(BUILD / "pet-test.bin").elf_sha256
    assert install(board, second) < 4 * 4096  # it goes where the first image was
    assert board.flash.read_bytes()[0x20000:][: len(second.data)] == second.data != base
    assert 32 * 4096 < install(board, third) < 45 * 4096  # in place of the one with 128 KB of noise
    assert board.flash.read_bytes()[0x200000:][: len(third.data)] == third.data
    assert d.info()["ota"]["slot"] == "ota_1"


def test_a_slot_with_other_contents_gets_the_whole_image(board):
    d = board.dev
    board.archive()
    install(board, board.image("2.0.0"))
    board.power_off()
    flash = bytearray(board.flash.read_bytes())
    flash[0x20000 + 300_000] ^= 1  # still with the ID of the archived image
    board.flash.write_bytes(flash)
    board.power_on()
    board.wait()
    said = []
    image = board.image("3.0.0")
    assert d.push(image, status=said.append) == len(image.data) and "damaged" in said[1]
    board.wait(lambda i: i["version"] == "3.0.0" and i["ota"]["confirmed"], 150)


def test_bad_lists_of_sectors_are_refused(board):
    d = board.dev
    base = board.archive()
    install(board, board.image("2.0.0"))
    image, id = board.image("3.0.0"), d.info()["ota"]["other_elf_sha256"]

    def refused(data: bytes, why: str, base: str = id, size: int = len(image.data)) -> None:
        with pytest.raises(Rejected, match=why):
            d._upload(data, {"X-Pet-Base": base, "X-Pet-Size": str(size)}, None)

    good = changed_sectors(base, image.data)
    refused(good, "another build", base="0" * 64)
    refused(good, "the slot holds", size=2**31)
    refused(b"\0" + good[1:], "first sector is missing")
    refused(b"junk" * 5000, "first sector is missing|not an ESP")
    assert d.info()["ota"]["other_elf_sha256"] == id  # nothing was erased for these
    refused(good + b"x", "more data")
    assert "other_elf_sha256" not in d.info()["ota"] and not d.info()["ota"]["can_rollback"]
    refused(good, "another build")  # as the slot has nothing any more
    assert board.boots() == 2 and not d.info()["ota"]["busy"]
    install(board, image)


def test_interrupted_update_leaves_no_image_to_roll_back_to(board):
    d = board.dev
    board.archive()
    install(board, board.image("2.0.0"))
    assert d.info()["ota"]["can_rollback"]
    image = board.image("3.0.0", fill=True)

    def cut(done, total):
        assert total < 45 * 4096
        if done > total // 2:
            # All of it can be on the way before the device begins.
            deadline = time.monotonic() + 60
            while board.flash.read_bytes()[0x20000:0x21000] != b"\xff" * 4096:
                assert time.monotonic() < deadline
                time.sleep(0.02)
            board.power_off()

    with pytest.raises(NotFound):
        d.push(image, progress=cut)
    board.power_on()
    i = board.wait()
    assert i["version"] == "2.0.0" and not i["ota"]["can_rollback"] and "other_elf_sha256" not in i["ota"]
    with pytest.raises(Rejected):
        d.cmd("rollback")
    assert install(board, image) == len(image.data)


def test_raw_image_is_accepted(board):
    r = httpx.post(f"http://{board.dev.host}/api/pet/ota", content=board.image("2.0.0").data, headers={"X-Pet": "1"}, timeout=180)
    assert r.json() == {"ok": True}
    board.wait(lambda i: i["version"] == "2.0.0" and i["ota"]["confirmed"], 150)


def test_polling_does_not_break_rollback(board):
    """Two image checks at once fail in IDF, so status must never start one."""
    board.dev.ota(board.image("2.0.0"), timeout=150)
    stop = threading.Event()
    slowest = 0.0

    def poll():
        nonlocal slowest
        while not stop.is_set():
            t = time.monotonic()
            try:
                # Closed each time. The device drops the connection that was idle longest
                # for a new one, and that could be the one that asks for the rollback.
                with board.dev.__class__(board.dev.host) as d:
                    d.info()
                slowest = max(slowest, time.monotonic() - t)
            except NotFound:
                pass

    threads = [threading.Thread(target=poll) for _ in range(2)]
    for t in threads:
        t.start()
    try:
        time.sleep(2)
        assert slowest < 1.5
        board.dev.cmd("rollback")
        board.wait(lambda i: i["version"] == "1.0.0")
    finally:
        stop.set()
        for t in threads:
            t.join()


def test_ota_refuses_wrong_images(board):
    d = board.dev
    before = d.info()
    good = board.image("2.0.0")
    with pytest.raises(Rejected, match="project"):
        d.push(board.image("2.0.1", project="other"))
    with pytest.raises(Rejected, match="chip"):
        d.push(board.image("2.0.2", chip=9))
    good.sha256 = "0" * 64
    with pytest.raises(Rejected, match="hash"):
        d.push(good)
    flipped = bytearray(good.data)
    flipped[200_000] ^= 1
    good.data = bytes(flipped)
    with pytest.raises(Rejected, match="damaged"):
        d.push(good)
    time.sleep(2)
    after = d.info()
    assert after["uptime_s"] >= before["uptime_s"] and after["ota"]["slot"] == "ota_0" and not after["ota"]["busy"]
    assert not after["ota"]["can_rollback"] and "other_elf_sha256" not in after["ota"]


def test_busy_while_unconfirmed(board):
    board.dev.push(board.image("2.0.0-mute"))
    board.wait(lambda i: i["version"] == "2.0.0-mute")
    with pytest.raises(Rejected) as e:
        board.dev.push(board.image("3.0.0"))
    assert e.value.status == 409


@pytest.mark.parametrize("fault", ["panic", "hang", "mute", "stuck"])
def test_bad_ota_rolls_back(board, fault):
    board.dev.set_config({"level": 33})
    with pytest.raises(RolledBack):
        board.dev.ota(board.image(f"2.0.0-{fault}"), timeout=150)
    i = board.wait()
    assert i["version"] == "1.0.0" and i["ota"]["confirmed"] and not i["safe_mode"]
    assert board.dev.config()["app"]["level"] == 33


def test_slow_start_is_confirmed(board):
    """Its task needs longer to start than its timeout, and another check is fed only once."""
    boots = board.boots()
    i = board.dev.ota(board.image("2.0.0-slow"), timeout=150)
    assert i["version"] == "2.0.0-slow" and i["ota"]["confirmed"]
    i = board.wait(lambda j: j["uptime_s"] >= i["uptime_s"] + 5)
    assert i["version"] == "2.0.0-slow" and i["crashes"] == 0 and board.boots() == boots + 1


def test_power_cut_during_ota(board):
    image = board.image("2.0.0")

    def cut(done, total):
        if done > total // 2:
            board.power_off()

    with pytest.raises(NotFound):
        board.dev.push(image, progress=cut)
    board.power_on()
    i = board.wait()
    assert i["version"] == "1.0.0" and i["ota"]["slot"] == "ota_0"
    assert board.dev.ota(image, timeout=150)["version"] == "2.0.0"


def test_crash_loop_enters_safe_mode_and_recovers(board):
    d = board.dev
    d.set_config({"crash_at_start": True, "name": "kept"})
    d.cmd("reboot")
    i = board.wait(lambda i: i["safe_mode"], 150)
    assert i["reset_reason"] == "panic" and i["crashes"] == 3 and i["coredump"]
    assert len(d.coredump()) > 1000
    assert d.config()["app"]["crash_at_start"] is True
    d.cmd("clear-app")
    i = board.wait(lambda i: not i["safe_mode"])
    assert i["name"] == "kept" and i["crashes"] == 0


def test_reboot_leaves_safe_mode(board):
    board.dev.cmd("safe-mode")
    assert board.wait(lambda i: i["safe_mode"])["reset_reason"] == "software"
    board.dev.cmd("reboot")
    board.wait(lambda i: not i["safe_mode"])


def test_crashing_in_safe_mode_returns_to_the_old_image(board):
    board.dev.ota(board.image("2.0.0"), timeout=150)
    boots = board.boots()
    for n in range(1, 7):  # three to reach safe mode, three more to leave the image
        assert board.wait()["safe_mode"] is (n > 3)
        board.dev.cmd("crash")
        board.wait_boot(boots + n)
    i = board.wait()
    assert i["version"] == "1.0.0" and i["ota"]["confirmed"] and not i["safe_mode"]


def test_crash_is_reported_until_cleared(board, mosquitto):
    d = board.dev
    i = d.info()
    elf = BUILD / "pet-test.elf"
    assert builds.matches(elf, i["build_id"]) and len(i["build_id"]) == 16
    with pytest.raises(Rejected, match="no crash saved"):
        d.cmd("crash-info")
    d.set_config({"mqtt_host": HOST, "mqtt_port": mosquitto.port})
    board.wait(lambda i: i["mqtt"]["connected"])
    decoder = trace.Decoder(lambda build: Elf(elf.read_bytes()))

    def new() -> str:
        return trace.text(decoder.read(d.log))

    text = new()
    assert "pet: pet-test-" in text and "pet_mqtt: connected\n" in text and "\033" not in text
    d.cmd("echo", {"value": 1})
    text = new()
    assert text.endswith("pet_cmd: running echo\n") and len(text) < 100
    d.set_config({"log_esp": 2})
    new()
    d.cmd("echo", {"value": 1})
    assert "running echo" not in new()
    d.set_config({"log_esp": 5})
    d.cmd("crash")
    board.wait_boot(2)
    board.wait(lambda i: i["mqtt"]["connected"])
    c = d.cmd("crash-info")
    assert i["build_id"].startswith(c["build_id"]) and c["task"] == "crash" and "abort()" in c["reason"]
    assert "crash_task at " in "\n".join(crash.locate(elf, c["backtrace"]))
    dump = board.folder / "core.bin"
    dump.write_bytes(d.coredump())
    text = crash.report(elf, dump, i["chip"])
    before = trace.text(trace.log_from_dump(elf.read_bytes(), dump.read_bytes()))
    assert before.endswith("pet_cmd: running crash\n") and "SAFE" not in before
    assert "last reset: panic" in new() and not decoder.lost  # a new start, not a gap
    assert "crash_task" in text and "esp_pet" in text

    def retained() -> dict | None:
        with mosquitto.connect() as b:
            b.subscribe(f"pet/{i['id']}/crash")
            try:
                return json.loads(b.messages.get(timeout=2)[1])
            except queue.Empty:
                return None

    assert retained() == c
    d.cmd("clear-coredump")
    assert not d.info()["coredump"] and retained() is None


def test_log_lines_are_what_the_console_shows(board):
    d = board.dev
    decoder = trace.Decoder(lambda build: Elf((BUILD / "pet-test.elf").read_bytes()))

    def console() -> list[str]:
        text = board.log_path.read_text(errors="replace").replace("\r", "")
        return re.sub(r"\033\[[0-9;]*m", "", text).splitlines()

    decoder.read(d.log)
    d.cmd("log-all")
    time.sleep(1)
    lines = [e.value for e in decoder.read(d.log) if "httpd_" not in e.value]  # it notes closed connections at any time
    assert len(lines) == 8 and not decoder.lost, lines
    shown = console()
    whole = [n for n in lines if "xxx" not in n]
    assert [n for n in shown if n in whole] == whole
    (cut,) = set(lines) - set(whole)
    assert cut.endswith("x…") and len(cut) > 200 and any(n.startswith(cut[:-1]) for n in shown)
    assert "no prefix 5" in lines and any("is rare" in n for n in lines)

    d.set_config({"log_console": 2})
    before = len(console())
    d.cmd("log-all")
    time.sleep(1)
    quiet = "\n".join(console()[before:])
    assert "test: -1 4000000000" in quiet and "test: 44 " in quiet and "constant" not in quiet and "no prefix" not in quiet
    assert len([e for e in decoder.read(d.log) if "test: " in e.value or "ram tag" in e.value]) == 6


def test_levels_of_log_tags(board):
    d = board.dev
    decoder = trace.Decoder(lambda build: Elf((BUILD / "pet-test.elf").read_bytes()))

    def logged(tags: str | None) -> tuple[bool, ...]:
        if tags is not None:
            d.set_config({"log_tags": tags})
        d.cmd("log-all")
        text = trace.text(decoder.read(d.log))
        return tuple(n in text for n in ("for debugging", "test: 0x1p+0 is rare", "test: -1 ", "ram tag: "))

    assert logged("") == (False, True, True, True)
    assert logged("test=debug") == (True, True, True, True)
    assert logged("oops, test=error,x=loud") == (False, False, True, True)
    assert logged("test=debug,*=none") == (True, True, True, False)  # * comes first anyway
    boots = board.boots()
    d.cmd("reboot")
    board.wait_boot(boots + 1)
    board.wait()
    assert logged(None) == (True, True, True, False)
    assert logged("ram tag=info") == (False, True, True, True)
    d.set_config({"log_tags": "oops,*=info"})
    assert "ignoring 'oops'" in trace.text(decoder.read(d.log))
    assert logged("") == (False, True, True, True)


def test_trace(board):
    d = board.dev
    firmware = (BUILD / "pet-test.elf").read_bytes()
    decoder = trace.Decoder(lambda build: Elf(firmware))

    def new() -> list[trace.Event]:
        return decoder.read(d.trace)

    def points(events: list[trace.Event]) -> list[tuple]:
        return [(e.kind, e.name, e.value) for e in events if e.kind not in ("switch", "log")]

    new()
    d.cmd("trace")
    events = new()
    assert not decoder.lost and [e.time for e in events] == sorted(e.time for e in events)
    assert points(events) == [
        ("begin", "trace command", None),
        ("value", "small", 200),
        ("value", "sum", 201.25),
        ("event", "nothing special", None),
        ("value", "inline", -5),
        ("value", "method", 1.5),
        ("begin", "template", None),
        ("value", "in template", True),
        ("end", "template", None),
        ("begin", "template", None),
        ("value", "in template", 1 << 40),
        ("end", "template", None),
        ("event", "short", None),
        ("event", "short", None),
        ("event", "short", None),
        ("end", "trace command", None),
    ]
    both = [e for new, _ in trace.follow(d, lambda build: Elf(firmware), 0) for e in new]
    names = [e.value if e.kind == "log" else e.name for e in both if e.kind != "switch"]
    at = next(i for i, n in enumerate(names) if str(n).endswith("test: a warning, 7"))
    assert names[at - 1] == "nothing special" and names[at + 1] == "inline"  # the same clock
    assert next(e.where for e in events if e.name == "inline").startswith("trace.cpp:")
    assert [e.task for e in events if e.name == "short"] == ["first", "second", "third"]
    assert {e.task for e in events if e.name == "small"} == {"httpd"}
    ran = [(e.core, e.task) for e in events if e.kind == "switch"]
    assert {"IDLE0", "IDLE1", "httpd", "second"} <= {task for _, task in ran}

    d.set_config({"trace_tasks": False})
    new()
    d.cmd("trace")
    events = new()
    assert len(events) == 16 and "switch" not in {e.kind for e in events}

    boots = board.boots()
    d.cmd("trace")
    d.cmd("crash")
    board.wait_boot(boots + 1)
    board.wait()
    events = trace.from_dump(firmware, d.coredump())
    # The web server may still report a lost connection of the polling before.
    lines = [e.value for e in events if e.kind == "log" and " httpd_" not in e.value]
    assert lines[-1].endswith("running crash") and "a warning, 7" in "".join(lines)
    events = [e for e in events if e.kind != "log"]
    assert points(events[-16:]) == points(events[-32:-16]) and events[-1].name == "trace command"
    assert [e.task for e in events[-5:]] == ["httpd", "first", "second", "third", "httpd"]


def test_missed_health_deadline_restarts(board):
    boots = board.boots()
    board.dev.cmd("hang")
    board.wait_boot(boots + 1)
    i = board.wait()
    assert i["crashes"] == 1 and not i["safe_mode"] and i["reset_reason"] == "panic"
    assert board.dev.cmd("crash-info")["reason"] == "health check 'app' missed its deadline"


def test_stuck_http_server_restarts(board):
    """CONFIG_PET_HTTP_STUCK_S is 20 here."""
    d = board.dev

    def slowly():
        for _ in range(35):
            time.sleep(1)
            yield b"x" * 1000

    # Busy for longer than that, but not stuck.
    r = httpx.post(f"http://{d.host}/api/pet/ota", content=slowly(), timeout=60, headers={"X-Pet": "1", "Content-Length": "35000"})
    assert r.status_code == 400 and board.boots() == 1

    with pytest.raises(NoAnswer):
        d.cmd("block")
    board.wait_boot(2)
    i = board.wait()
    assert i["crashes"] == 1 and "'HTTP server'" in d.cmd("crash-info")["reason"]
    assert "block" in crash.report(BUILD / "pet-test.elf", dump_of(board), i["chip"])


def dump_of(board):
    path = board.folder / "core.bin"
    path.write_bytes(board.dev.coredump())
    return path


def test_mqtt(board, mosquitto):
    d = board.dev
    id = d.info()["id"]
    d.set_config({"mqtt_host": HOST, "mqtt_port": mosquitto.port})
    board.wait(lambda i: i["mqtt"]["connected"])
    with mosquitto.connect() as b:
        b.subscribe("homeassistant/#")
        topic, payload = b.messages.get(timeout=10)
        assert id in topic
        config = json.loads(payload)
        assert config["dev"] and config["o"] and config["cmps"]
    with mosquitto.connect() as b:
        assert b.collect(1.5)[id]["online"]
    with mosquitto.connect() as b:
        assert b.cmd(id, "echo", {"value": 9}) == {"value": 9}
        assert id in b.collect(1) and b.cmd(id, "echo", {"value": 9}) == {"value": 9}  # as espet does
        with pytest.raises(Rejected):
            b.cmd(id, "missing")

    # A broker outage must not restart the device, and it must come back.
    up = d.info()["uptime_s"]
    mosquitto.stop()
    board.wait(lambda i: not i["mqtt"]["connected"])
    assert d.info()["state"] == "lan_only"
    mosquitto.start()
    i = board.wait(lambda i: i["mqtt"]["connected"])
    assert i["uptime_s"] > up
    with mosquitto.connect() as b:
        assert b.cmd(id, "echo", {"value": 1}) == {"value": 1}  # subscriptions restored

    # Power loss is reported by the broker, through the last will.
    board.power_off()
    deadline = time.monotonic() + 60
    while True:
        with mosquitto.connect() as b:
            if not b.collect(1)[id]["online"]:
                break
        assert time.monotonic() < deadline


def test_settings_are_all_or_nothing_when_flash_is_full(board):
    d = board.dev
    before = d.set_config({"label": "kept"})
    d = Device(d.host, timeout=240)  # emulated flash is slow on a busy PC
    deadline = time.monotonic() + 400
    while not d.cmd("fill")["done"]:
        assert time.monotonic() < deadline
        time.sleep(1)
    # The number fits and is written first. The text then does not.
    with pytest.raises(Rejected, match="cannot save"):
        d.set_config({"level": 9, "label": "x" * 200})
    assert d.config() == before
    board.power_off()
    board.power_on()
    board.wait()
    assert d.config() == before


def test_reconfiguring_mqtt_under_load(board, mosquitto):
    """The client is replaced while other tasks publish through it."""
    d = board.dev
    id = d.info()["id"]
    d.set_config({"mqtt_host": HOST, "mqtt_port": mosquitto.port})
    board.wait(lambda i: i["mqtt"]["connected"])
    d.cmd("flood")
    for n in range(12):
        d.set_config({"ha_prefix": f"ha{n}"})
        time.sleep(0.4)
        board.wait(lambda i: i["mqtt"]["connected"])
    assert board.boots() == 1

    # Home Assistant's restart is noticed under the new prefix only.
    with mosquitto.connect() as b:
        b.subscribe("ha11/device/#")
        b.messages.get(timeout=10)  # the retained one
        b.publish("ha0/status", "online")
        with pytest.raises(queue.Empty):
            b.messages.get(timeout=4)
        b.publish("ha11/status", "online")
        b.messages.get(timeout=10)
        # text arguments and malformed messages
        assert b.cmd(id, "echo", {"value": "7"}) == {"value": 7}
        b.publish(f"pet/{id}/cmd/echo", "{broken")
        b.publish("pet/pet-test/release", "{broken")
        assert b.cmd(id, "echo", {"value": 8}) == {"value": 8}
    assert board.boots() == 1


def test_serial(board):
    with SerialDevice(board.serial) as d:
        assert d.info()["id"] == board.dev.info()["id"]
        assert d.set_config({"level": "55", "label": 'a "b" é'})["app"]["label"] == 'a "b" é'
        assert d.schema() == board.dev.schema()
        assert d.config() == board.dev.config() and d.config()["app"]["level"] == 55
        with pytest.raises(Rejected, match="nope: unknown setting"):
            d.set_config({"nope": 1, "level": 1})
        assert d.set_config({"level": None})["app"]["level"] == 7
        with pytest.raises(Rejected, match="expected int"):
            d.cmd("echo", {"value": "x"})
        with pytest.raises(Rejected, match="unknown command"):
            d.cmd("x" * 60)
        assert d.cmd("echo", {"value": "4"}) == {"value": 4}

        # Long lines, on both sides of the limit. Then junk, and typing by hand.
        text = "x" * 200
        for _ in range(20):
            assert d.set_config({"label": text})["app"]["label"] == text
        # Keys with "_" belong to the request, so they can fill a line up to its limit.
        text = "y" * 200
        assert d.set_config({"label": text, "_pad": "x" * 750})["app"]["label"] == text
        d.serial.write(b"info " + b"x" * 5000 + b"\n\x00\xff\n{}\n  \r\n[[[[\necho {\"value\": 1\n")
        assert d.cmd("echo", {"value": 5}) == {"value": 5}
        d.serial.write(b"ecko\x08\x08ho {\"value\":6,\"_id\":\"me\"}\r\n")
        end = time.monotonic() + 10
        replies = []
        while not any(r.get("_id") == "me" for r in replies):
            assert time.monotonic() < end
            replies += d._replies()
        assert next(r for r in replies if r.get("_id") == "me")["result"] == {"value": 6}

        # Replies stay whole while other tasks write to the log.
        stop = threading.Event()
        def noise():
            while not stop.is_set():
                try:
                    Device(board.dev.host).cmd("echo", {"value": 1})
                except NoAnswer:
                    pass
        t = threading.Thread(target=noise)
        t.start()
        try:
            for i in range(40):
                assert d.cmd("echo", {"value": i}) == {"value": i}
        finally:
            stop.set()
            t.join()
        d.cmd("reboot")
    board.wait_boot(2)
    with SerialDevice(board.serial) as d:
        assert d.config()["app"]["label"] == text
        d.cmd("factory-reset")
        with pytest.raises((Rejected, NoAnswer)):  # about to erase and restart
            d._call("info", {}, 0.2)
    # The emulator, unlike a board, crashes on serial input during a restart.
    board.wait_boot(3)
    board.wait()
    with SerialDevice(board.serial) as d:
        assert d.set_config({"level": 8})["app"] == {"level": 8, "label": "none", "crash_at_start": False, "big": 0}


def test_settings_can_be_saved_until_a_restart(board):
    d = board.dev
    d.set_config({"label": "restart"})  # restarts 3 s later
    assert d.info()["boot_id"] and d.set_config({"level": 44})["app"]["level"] == 44 and board.boots() == 1
    board.wait_boot(2)
    board.wait()
    app = d.config()["app"]
    assert (app["level"], app["big"]) == (44, 77)  # the app saved the second one when told of the restart


def test_retained_command_is_ignored(board, mosquitto):
    d = board.dev
    id = d.info()["id"]
    with mosquitto.connect() as b:
        b.publish(f"pet/{id}/cmd/reboot", "{}", retain=True)
    d.set_config({"mqtt_host": HOST, "mqtt_port": mosquitto.port})
    board.wait(lambda i: i["mqtt"]["connected"])
    deadline = time.monotonic() + 30
    while "ignoring retained command" not in board.log:
        assert time.monotonic() < deadline
        time.sleep(0.2)
    time.sleep(2)
    assert board.boots() == 1


def test_release_pull(board, mosquitto):
    d = board.dev
    id = d.info()["id"]
    d.set_config({"mqtt_host": HOST, "mqtt_port": mosquitto.port})
    board.wait(lambda i: i["mqtt"]["connected"])
    image = board.image("2.0.0")
    with mosquitto.connect() as b:
        b.subscribe(f"pet/{id}/resp")
        b.cmd(id, "update", {"url": f"http://{HOST}:{free_port()}/nothing.bin"})  # starts, and fails later
        reply = json.loads(b.messages.get(timeout=30)[1])
        assert reply["cmd"] == "update" and not reply["ok"] and "download" in reply["error"]
    with mosquitto.connect() as b, Server(image, "fw.bin", free_port()) as server:
        announce(b, "pet-test", image, f"http://{HOST}:{server.port}/fw.bin")
        b.subscribe(f"pet/{id}/update")
        deadline = time.monotonic() + 15
        while b"2.0.0" not in b.messages.get(timeout=10)[1]:
            assert time.monotonic() < deadline
        b.cmd(id, "update")
        i = board.wait(lambda i: i["version"] == "2.0.0" and i["ota"]["confirmed"], 150)
    assert i["ota"]["slot"] == "ota_1"


def test_simple_variant(text_board):
    """With text in the log, whole images only, and no MQTT."""
    d = text_board.dev
    i = d.info()
    assert "mqtt" not in i and "other_elf_sha256" not in i["ota"] and i["state"] == "online"
    schema = d.schema()
    assert not [s["key"] for s in schema["settings"] if s["key"].startswith(("mqtt", "ha_", "trace"))]
    assert "update" not in {c["name"] for c in schema["commands"]}

    decoder = trace.Decoder(lambda build: pytest.fail("needed the ELF file"))
    decoder.read(d.log)
    d.cmd("log-all")
    time.sleep(1)
    lines = [e.value for e in decoder.read(d.log)]
    assert "no prefix 5" in lines and any(n.endswith("test: 44 4464 -5 -1099511627776 8000000000000000 6 " + n.split()[-1]) for n in lines), lines
    with pytest.raises(Rejected) as e:
        d.trace()
    assert e.value.status == 404

    with pytest.raises(Rejected, match="whole images"):
        d._upload(b"junk" * 1000, {"X-Pet-Base": "0" * 64, "X-Pet-Size": "1000000"}, None)
    assert not d.info()["ota"]["busy"]
    path = TEXT / "pet-test.bin"
    builds.archive(path, Image.load(path))  # which it has no use for
    assert d.push(image := Image.load(path)) == len(image.data)
    i = text_board.wait(lambda i: i["ota"]["slot"] == "ota_1" and i["ota"]["confirmed"], 150)
    d.cmd("crash")
    text_board.wait_boot(3)
    text_board.wait()
    lines = trace.log_from_dump((TEXT / "pet-test.elf").read_bytes(), d.coredump())
    assert lines[-1].value.endswith("running crash")
