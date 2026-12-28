import hashlib
import json
import os
import stat
import sys
from contextlib import contextmanager

import pytest
from fake import FakeDevice

from espet import builds, cli, crash, device, discover, ops, release, settings, setup, softap
from espet.discover import Found
from espet.errors import EspetError, NotFound, Rejected, RolledBack
from espet.image import Image


@pytest.fixture(autouse=True)
def clean(monkeypatch, tmp_path):
    for v in settings.ENV:
        monkeypatch.delenv(v, raising=False)
    monkeypatch.setenv("ESPET_CONFIG", str(tmp_path / "c" / "config.toml"))
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "builds"))
    monkeypatch.chdir(tmp_path)  # a build in the current folder would be found


@pytest.fixture
def dev():
    d = FakeDevice()
    yield d
    d.close()


def run(monkeypatch, capsys, *args):
    monkeypatch.setattr(sys, "argv", ["espet", *args])
    try:
        cli.main()
        code = 0
    except SystemExit as e:
        code = e.code or 0
    out = capsys.readouterr()
    return code, out.out, out.err


def test_info_config_and_cmd(monkeypatch, capsys, dev):
    code, out, _ = run(monkeypatch, capsys, "--json", "info", dev.host)
    assert code == 0 and json.loads(out)["id"] == dev.id
    assert "mqtt.connected" in run(monkeypatch, capsys, "info", dev.host)[1]
    assert run(monkeypatch, capsys, "config", "set", dev.host, "level=5=5")[0] == 0
    assert run(monkeypatch, capsys, "config", "get", dev.host, "level")[1].strip() == "5=5"
    assert run(monkeypatch, capsys, "config", "reset", dev.host, "level")[0] == 0
    assert dev.requests[-1] == ("PATCH", "config", {"level": None})
    assert json.loads(run(monkeypatch, capsys, "--json", "cmd", dev.host, "echo", "value=4")[1]) == {"value": 4}
    assert "value=int" in run(monkeypatch, capsys, "cmd", dev.host)[1]


def test_failures_have_exit_codes(monkeypatch, capsys, dev):
    code, _, err = run(monkeypatch, capsys, "config", "set", dev.host, "bad=1")
    assert code == 1 and "unknown setting" in err
    code, _, err = run(monkeypatch, capsys, "cmd", dev.host, "echo", "value=x")
    assert code == 1 and "expected int" in err
    assert run(monkeypatch, capsys, "config", "get", dev.host, "mqtt_pass")[0] == 1
    code, out, _ = run(monkeypatch, capsys, "--json", "info", "127.0.0.1:1")
    assert code == 3 and json.loads(out)["ok"] is False


def test_dangerous_commands_ask_first(monkeypatch, capsys, dev):
    monkeypatch.setattr("sys.stdin", open(os.devnull))
    assert run(monkeypatch, capsys, "factory-reset", dev.host)[0] != 0
    assert dev.requests == []


def test_a_command_that_may_have_run_is_not_sent_again(monkeypatch, capsys, dev):
    monkeypatch.setenv("MQTT_HOSTNAME", "127.0.0.1")
    monkeypatch.setattr(discover, "resolve", lambda n: Found(id=dev.id, host=dev.host))
    monkeypatch.setattr(ops, "Device", lambda host: device.Device(host, timeout=0.3))
    monkeypatch.setattr(ops, "Broker", lambda cfg: pytest.fail("fell back to MQTT"))
    dev.delay_cmd = 1
    assert run(monkeypatch, capsys, "cmd", "proj", "echo", "value=4")[0] == 3
    assert sum(p == "cmd/echo" for _, p, _ in dev.requests) == 1


def test_mqtt_arguments_are_sent_as_text(monkeypatch):
    sent = []

    class FakeBroker:
        def __init__(self, cfg): ...
        __enter__ = lambda self: self
        __exit__ = lambda self, *_: None
        collect = lambda self, seconds: {"p-000001": {"info": {"project": "p"}, "online": True}}
        cmd = lambda self, *a: sent.append(a) or {}

    monkeypatch.setattr(ops, "Broker", FakeBroker)
    monkeypatch.setattr(discover, "Broker", lambda cfg: pytest.fail("connected twice"))
    cli.run_command("p-000001", "wifi-add", {"ssid": "x", "password": "12345678"}, "mqtt")
    assert sent == [("p-000001", "wifi-add", {"ssid": "x", "password": "12345678"})]


def test_release_address_is_reachable_from_devices(monkeypatch):
    routes = {"127.0.0.1": "127.0.0.1", "192.0.2.1": "192.168.1.5", "10.0.0.9": "10.0.0.2"}
    monkeypatch.setattr(release, "_route", routes.__getitem__)
    assert release.local_address("127.0.0.1") == "192.168.1.5"
    assert release.local_address("10.0.0.9") == "10.0.0.2"


def _boot(id, slot, confirmed=True):
    return {"id": "p", "chip": "esp32", "version": slot, "boot_id": id, "uptime_s": 0,
            "ota": {"slot": slot, "confirmed": confirmed}}  # fmt: skip


@pytest.mark.parametrize("last, good", [(_boot("b", "ota_1"), True), (_boot("c", "ota_0"), False)])
def test_ota_recognizes_a_restart_by_its_boot_id(monkeypatch, last, good):
    # Uptime 0 throughout: a device that had only just started when asked.
    seen = iter([_boot("a", "ota_0"), _boot("a", "ota_0"), _boot("b", "ota_1", False), last])
    d = device.Device("x")
    monkeypatch.setattr(d, "_request", lambda *a, **k: type("R", (), {"json": lambda self: next(seen)})())
    monkeypatch.setattr(d, "push", lambda *a: None)
    monkeypatch.setattr(device.time, "sleep", lambda s: None)
    image = type("I", (), {"chip": "esp32"})
    if good:
        assert d.ota(image)["boot_id"] == "b"
    else:
        with pytest.raises(RolledBack):
            d.ota(image)
    assert next(seen, None) is None


def test_only_sectors_that_no_slot_has_are_sent():
    old, older, new = (bytes([n]) * 4096 for n in (1, 2, 3))
    image = older + old + new + older + b"end"

    def hashes(slot: bytes) -> bytes:
        return b"".join(hashlib.md5(slot[i : i + 4096]).digest()[:8] for i in range(0, len(slot), 4096))

    running, other = old * 5, older * 5
    def where(*sectors: int) -> bytes:
        return b"".join(n.to_bytes(2, "little") for n in sectors)

    running, other = old * 5, older * 5
    sent = device.changed_sectors(image, hashes(running) + hashes(other))
    assert sent == where(device.KEEP, 4, device.DATA, device.KEEP, device.DATA) + new + b"end".ljust(4096, b"\xff")
    padded = image.ljust(5 * 4096, b"\xff")
    assert device.changed_sectors(image, hashes(running) + hashes(padded)) == where(*[device.KEEP] * 5)
    # What moved is copied from where the running slot has it.
    running = bytes(4096) + new + old * 3
    assert device.changed_sectors(image, hashes(running) + hashes(other))[:6] == where(device.KEEP, 4, 1)


def test_ota_sends_a_whole_image_to_firmware_that_takes_nothing_else(monkeypatch):
    sent = []

    def request(method, path, **kw):
        if method == "GET":
            raise Rejected("not found", 404)
        sent.append((b"".join(kw["content"]), kw["headers"]))

    d = device.Device("x")
    monkeypatch.setattr(d, "_request", request)
    image = type("I", (), {"data": b"image" * 2000, "sha256": "ab"})
    assert d.push(image) == 10000
    assert sent[0][0] == image.data and "X-Pet-Size" not in sent[0][1] and sent[0][1]["Content-Length"] == "10000"


def test_mdns_finds_a_device_by_part_of_its_id(monkeypatch):
    zero = discover.Zeroconf
    monkeypatch.setattr(discover, "Zeroconf", lambda: zero(interfaces=["127.0.0.1"]))
    d = FakeDevice()
    zc = d.advertise()
    try:
        f = discover.resolve("aabbcc")
        assert (f.id, f.host, f.project) == (d.id, "127.0.0.1", "proj")
        with pytest.raises(NotFound):
            discover.resolve("nothing")
    finally:
        zc.close()
        d.close()


def test_merge_and_pick():
    a = discover.merge([
        [Found("p-000001", host="1.2.3.4", state="online")],
        [Found("p-000001", version="2", state="offline", mqtt=False), Found("p-000002", mqtt=False, state="offline")],
        [Found("p-000003", setup_ap=True)],
    ])  # fmt: skip
    assert [d.id for d in a] == ["p-000001", "p-000002", "p-000003"]
    assert (a[0].state, a[0].version, a[0].mqtt) == ("online", "2", False)
    assert [d.needs_setup for d in a] == [False, False, True]
    assert discover.pick(a, "02").id == "p-000002"
    with pytest.raises(EspetError, match="several"):
        discover.pick(a, "p-")


def test_config_file_is_private_and_round_trips(monkeypatch):
    s = settings.Settings()
    s.wifi.ssid, s.wifi.password = "Caf\u00e9 \"x\" \\ y", "tab\tnew\nline"
    s.mqtt.host, s.mqtt.tls = "broker", True
    p = settings.save(s)
    assert stat.S_IMODE(p.stat().st_mode) == 0o600
    assert settings.load() == s and "tab" not in repr(s)
    assert s.mqtt.real_port == 8883
    monkeypatch.setenv("MQTT_PORT", "1234")
    monkeypatch.setenv("MQTT_USE_TLS", "false")
    assert settings.load().mqtt.real_port == 1234 and settings.load().mqtt.tls is False


def test_setup(monkeypatch, capsys, dev):
    joined = []

    @contextmanager
    def join(ssid, password):
        joined.append((ssid, password))
        yield dev.host

    sent = []
    cmd = device.Device.cmd
    monkeypatch.setattr(device.Device, "cmd", lambda self, name, args=None: sent.append((name, args)) if name == "wifi-add" else cmd(self, name, args))
    monkeypatch.setattr(softap, "joined", join)
    monkeypatch.setattr(softap, "scan", lambda: [dev.id])
    monkeypatch.setattr(setup, "mdns", lambda s, want: [Found(want, host=dev.host)])
    monkeypatch.setenv("MQTT_HOSTNAME", "broker")
    args = ("--json", "setup", "--ssid", "net", "--password", "pw", "--ap-password", "ap", "--name", "Desk", "--set", "level=3")
    code, out, _ = run(monkeypatch, capsys, *args)
    assert code == 0 and json.loads(out) == [{"ok": True, "id": dev.id, "host": dev.host, "mqtt": True}]
    assert joined == [(dev.id, "ap")] and sent == [("wifi-add", {"ssid": "net", "password": "pw"})]
    assert dev.config["framework"]["mqtt_host"] == "broker" and dev.config["framework"]["name"] == "Desk"
    assert dev.config["app"]["level"] == "3"
    assert sum(m == "PATCH" for m, *_ in dev.requests) == 1

    monkeypatch.setattr(softap, "scan", lambda: ["p-000001", "p-000002"])
    code, _, err = run(monkeypatch, capsys, "setup", "--ssid", "net")
    assert code == 1 and "p-000001, p-000002" in err


def test_setup_over_access_point(monkeypatch, dev):
    log = []

    def nmcli(*args, timeout=45):
        log.append(args)
        return "802-11-wireless:home-uuid\n" if "--active" in args else ""

    monkeypatch.setattr(softap, "available", lambda: True)
    monkeypatch.setattr(softap, "_nmcli", nmcli)
    monkeypatch.setattr(softap, "ADDRESS", dev.host)
    monkeypatch.setattr(setup, "mdns", lambda s, want: [Found(want, host=dev.host)])
    cfg = settings.Settings()
    cfg.wifi.ssid = "net"
    # The fake has no wifi-add, which shows that the PC's own network comes
    # back even when setup fails.
    with pytest.raises(EspetError):
        setup.over_ap(dev.id, cfg, {"name": "x"})
    assert ("dev", "wifi", "connect", dev.id) in log
    assert log[-2:] == [("con", "delete", "id", dev.id), ("con", "up", "uuid", "home-uuid")]
    assert dev.config["framework"]["name"] == "x"


def test_scan_reads_escaped_names(monkeypatch):
    monkeypatch.setattr(softap, "available", lambda: True)
    monkeypatch.setattr(softap, "_nmcli", lambda *a, **k: "pcb-map-a1b2c3\nCaf\\:e\npcb-map-a1b2c3\n\nHome-123456x\n")
    assert softap.scan() == ["pcb-map-a1b2c3"]


def test_scan_without_permission_says_so(monkeypatch):
    replies = {"dev": "Home\n", "general": "org.freedesktop.NetworkManager.wifi.scan:auth\n"}
    monkeypatch.setattr(softap, "available", lambda: True)
    monkeypatch.setattr(softap, "_nmcli", lambda *a, **k: replies["general" if "general" in a else "dev"])
    with pytest.raises(EspetError, match="does not let"):
        softap.scan()
    replies["general"] = "org.freedesktop.NetworkManager.wifi.scan:yes\n"
    assert softap.scan() == []


def test_setup_without_devices_explains_the_phone_route(monkeypatch, capsys):
    monkeypatch.setattr(softap, "available", lambda: False)
    code, _, err = run(monkeypatch, capsys, "setup", "--ssid", "x")
    assert code == 3 and "phone" in err


def test_builds_are_archived_only_with_their_own_elf(monkeypatch, tmp_path):
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "builds"))
    monkeypatch.setattr(builds, "KEEP", 2)
    ids = []
    for n in range(3):
        elf = tmp_path / "fw.elf"
        elf.write_bytes(b"elf %d" % n)
        sha = hashlib.sha256(elf.read_bytes()).hexdigest()
        image = Image(b"", "proj", "1", "esp32", sha, "")
        kept = builds.archive(tmp_path / "fw.bin", image)
        assert kept and kept.read_bytes() == b"elf %d" % n and builds.matches(kept, sha[:16])
        os.utime(kept, (n, n))
        ids.append(sha[:16])
    assert builds.find(ids[0]) is None  # the oldest made room
    assert builds.find(ids[2]) == kept == builds.find(ids[2][:9])
    assert builds.find("*") is None and builds.find("../../../x") is None
    assert builds.archive(tmp_path / "fw.bin", Image(b"", "proj", "1", "esp32", "0" * 64, "")) is None
    assert builds.archive(tmp_path / "other.bin", image) is None


def app_image(elf: bytes, project: bytes = b"proj") -> bytes:
    b = bytearray(400)
    b[0], b[23], b[32:36] = 0xE9, 1, b"\x32\x54\xcd\xab"
    b[80 : 80 + len(project)] = project
    b[32 + 144 : 32 + 176] = hashlib.sha256(elf).digest()
    return bytes(b) + hashlib.sha256(b).digest()


def build_id(elf: bytes) -> str:
    return hashlib.sha256(elf).hexdigest()[:16]


@pytest.mark.parametrize("name", ["build/my-lamp", ".pio/build/esp32dev/firmware"])
def test_a_build_in_the_current_folder_is_found_and_kept(tmp_path, name):
    path = tmp_path / name
    path.parent.mkdir(parents=True)
    path.with_name("ota_data_initial.bin").write_bytes(b"\xff" * 8192)  # not an application
    path.with_suffix(".elf").write_bytes(b"elf")
    path.with_suffix(".bin").write_bytes(app_image(b"elf"))
    assert builds.find(build_id(b"other")) is None
    kept = tmp_path / "builds" / "proj" / f"{build_id(b'elf')}.elf"
    builds.seen({"id": "proj-aabbcc", "build_id": build_id(b"elf")})
    assert kept.exists()  # asking the device is enough
    kept.unlink()
    assert builds.find(build_id(b"elf")) == kept
    path.with_suffix(".elf").write_bytes(b"new")  # half of a new build
    assert builds.find(build_id(b"elf")) == kept and kept.read_bytes() == b"elf"
    assert builds.find(build_id(b"new")) is None


def test_builds_in_use_are_kept(monkeypatch, tmp_path):
    monkeypatch.setattr(builds, "KEEP", 1)

    def keep(n):
        elf = tmp_path / "x.elf"
        elf.write_bytes(b"%d" % n)
        os.utime(builds.keep(elf, builds.digest(elf), "proj"), (n, n))

    def there():
        return [n for n in range(9) if builds.find(build_id(b"%d" % n))]

    def runs(n, id="proj-aabbcc"):
        builds.seen({"id": id, "build_id": build_id(b"%d" % n)})

    keep(0)
    runs(0)
    for n in (1, 2, 3):
        keep(n)
    assert there() == [0, 3]
    runs(3)
    runs(3)
    keep(4)
    keep(5)
    assert there() == [0, 3, 5]  # what it ran before is still in use
    runs(5)
    keep(6)
    keep(7)
    assert there() == [3, 5, 7]
    builds.seen({"id": "../evil", "build_id": build_id(b"0")})
    builds.seen({"id": "proj-aabbcc", "build_id": "no hash"})
    builds.seen({})
    assert [p.name for p in (tmp_path / "builds" / "devices").iterdir()] == ["proj-aabbcc"]


def test_asking_a_device_notes_its_build(monkeypatch, capsys, dev, tmp_path):
    assert run(monkeypatch, capsys, "info", dev.host)[0] == 0
    assert builds.in_use() == {"0123456789abcdef"}
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "file" / "x"))
    (tmp_path / "file").write_text("")  # so nothing can be saved there
    assert run(monkeypatch, capsys, "info", dev.host)[0] == 0


def test_crash(monkeypatch, capsys, dev, tmp_path):
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "builds"))
    assert "No crash" in run(monkeypatch, capsys, "crash", dev.host)[1]
    elf = tmp_path / "fw.elf"
    elf.write_bytes(b"elf")
    build = hashlib.sha256(b"elf").hexdigest()[:16]
    dev.crash = {"build_id": build, "task": "app", "pc": "0x400d0000", "cause": 28, "address": "0x00000000", "backtrace": ["0x400d0000"]}
    code, out, err = run(monkeypatch, capsys, "crash", dev.host)
    assert code == 0 and "0x400d0000" in out and "exception 28" in out and "--elf" in err
    monkeypatch.setattr(crash, "locate", lambda elf, addresses: [f"{a}: f at x.c:1" for a in addresses])
    assert "f at x.c:1" in run(monkeypatch, capsys, "crash", dev.host, "--elf", str(elf))[1]
    elf.write_bytes(b"another")
    code, _, err = run(monkeypatch, capsys, "crash", dev.host, "--elf", str(elf))
    assert code == 1 and "not the firmware in question" in err
    assert run(monkeypatch, capsys, "crash", dev.host, "--clear")[0] == 0 and dev.crash is None


def test_gui_is_optional(monkeypatch, capsys):
    monkeypatch.setitem(sys.modules, "espet_gui", None)  # as if not installed
    code, _, err = run(monkeypatch, capsys, "gui", "--no-browser")
    assert code == 1 and "host[gui]" in err
