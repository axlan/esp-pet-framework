import hashlib
import json
import os
import random
import stat
import subprocess
import sys
from contextlib import contextmanager

import pytest
from fake import FakeDevice

from espet import builds, cli, crash, device, discover, known, ops, release, settings, setup, softap
from espet.discover import Found
from espet.errors import EspetError, NotFound, NoAnswer, Rejected, RolledBack
from espet.image import Image


@pytest.fixture(autouse=True)
def clean(monkeypatch, tmp_path):
    for v in settings.ENV:
        monkeypatch.delenv(v, raising=False)
    monkeypatch.delenv(cli.DEVICE_ID, raising=False)
    monkeypatch.setenv("ESPET_CONFIG", str(tmp_path / "c" / "config.toml"))
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "builds"))
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path / "cache"))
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
    code, out, _ = run(monkeypatch, capsys, "--json", "info", "-d", dev.host)
    assert code == 0 and json.loads(out)["id"] == dev.id
    assert "mqtt.connected" in run(monkeypatch, capsys, "info", "-d", dev.host)[1]
    assert run(monkeypatch, capsys, "config", "set", "-d", dev.host, "level=5=5")[0] == 0
    assert run(monkeypatch, capsys, "config", "get", "-d", dev.host, "level")[1].strip() == "5=5"
    assert run(monkeypatch, capsys, "config", "reset", "-d", dev.host, "level")[0] == 0
    assert dev.requests[-1] == ("PATCH", "config", {"level": None})
    assert json.loads(run(monkeypatch, capsys, "--json", "cmd", "-d", dev.host, "echo", "value=4")[1]) == {"value": 4}
    assert "value=int" in run(monkeypatch, capsys, "cmd", "-d", dev.host)[1]


def test_the_device_can_come_from_the_environment(monkeypatch, capsys, dev):
    code, _, err = run(monkeypatch, capsys, "info")
    assert code == 2 and "--device" in err and "DEVICE_ID" in err
    monkeypatch.setenv("DEVICE_ID", "")
    assert run(monkeypatch, capsys, "info")[0] == 2
    monkeypatch.setenv("DEVICE_ID", dev.host)
    assert json.loads(run(monkeypatch, capsys, "--json", "info")[1])["id"] == dev.id
    assert run(monkeypatch, capsys, "config", "set", "level=7")[0] == 0
    assert run(monkeypatch, capsys, "config", "get", "level")[1].strip() == "7"
    assert json.loads(run(monkeypatch, capsys, "--json", "cmd", "echo", "value=4")[1]) == {"value": 4}
    assert run(monkeypatch, capsys, "info", "-d", "127.0.0.1:1")[0] == 3  # the option goes first


def test_ota_to_all_ignores_the_device_from_the_environment(monkeypatch, capsys, tmp_path):
    (tmp_path / "a.bin").touch()
    monkeypatch.setattr(cli, "load_image", lambda path: None)
    monkeypatch.setattr(cli, "connect", lambda name: pytest.fail("updated only one"))
    monkeypatch.setattr(ops, "update_all", lambda *a, **k: [])
    monkeypatch.setenv("DEVICE_ID", "p-000001")
    assert run(monkeypatch, capsys, "ota", "a.bin", "--all")[0] == 0
    assert run(monkeypatch, capsys, "ota", "a.bin", "--all", "-d", "p-000001")[0] == 1


def test_failures_have_exit_codes(monkeypatch, capsys, dev):
    code, _, err = run(monkeypatch, capsys, "config", "set", "-d", dev.host, "bad=1")
    assert code == 1 and "unknown setting" in err
    code, _, err = run(monkeypatch, capsys, "cmd", "-d", dev.host, "echo", "value=x")
    assert code == 1 and "expected int" in err
    assert run(monkeypatch, capsys, "config", "get", "-d", dev.host, "mqtt_pass")[0] == 1
    code, out, _ = run(monkeypatch, capsys, "--json", "info", "-d", "127.0.0.1:1")
    assert code == 3 and json.loads(out)["ok"] is False


def test_dangerous_commands_ask_first(monkeypatch, capsys, dev):
    monkeypatch.setattr("sys.stdin", open(os.devnull))
    assert run(monkeypatch, capsys, "factory-reset", "-d", dev.host)[0] != 0
    assert dev.requests == []


def test_a_command_that_may_have_run_is_not_sent_again(monkeypatch, capsys, dev):
    monkeypatch.setenv("MQTT_HOSTNAME", "127.0.0.1")
    monkeypatch.setattr(discover, "resolve", lambda n: Found(id=dev.id, host=dev.host))
    monkeypatch.setattr(ops, "Device", lambda host: device.Device(host, timeout=0.3))
    monkeypatch.setattr(ops, "Broker", lambda cfg: pytest.fail("fell back to MQTT"))
    dev.delay_cmd = 1
    assert run(monkeypatch, capsys, "cmd", "-d", "proj", "echo", "value=4")[0] == 3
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


@pytest.mark.parametrize("target", [("-d", "10.0.0.9"), ("--all",)])
@pytest.mark.parametrize("skip", [True, False])
def test_ota_can_skip_waiting_for_the_confirmation(monkeypatch, capsys, tmp_path, target, skip):
    elf = b"\x7fELF" + b"\0" * 100
    (tmp_path / "a.bin").write_bytes(app_image(elf))
    old, trying, good = _boot("a", "ota_0"), _boot("b", "ota_1", False), _boot("b", "ota_1")
    seen = iter([old, old, trying, good])
    monkeypatch.setattr(device.Device, "info", lambda self, **k: next(seen))
    monkeypatch.setattr(device.Device, "push", lambda *a: None)
    monkeypatch.setattr(device.time, "sleep", lambda s: None)
    monkeypatch.setattr(discover, "mdns", lambda s: [Found("p", project="proj", host="10.0.0.9")])
    code, out, err = run(monkeypatch, capsys, "ota", "a.bin", *target, *(["--no-confirm"] if skip else []))
    assert code == 0, err
    assert ("p" in out) and ("runs ota_1, not confirmed yet" in out) == skip and ("confirmed ota_1" in out) != skip
    assert list(seen) == ([good] if skip else [])


def test_ota_does_not_upload_while_the_last_one_is_not_confirmed(monkeypatch):
    d = device.Device("x")
    monkeypatch.setattr(d, "info", lambda **k: _boot("b", "ota_1", False))
    monkeypatch.setattr(d, "push", lambda *a: pytest.fail("uploaded"))
    with pytest.raises(Rejected, match="not confirmed yet"):
        d.ota(type("I", (), {"chip": "esp32"}))


def test_ota_reports_a_rollback_without_waiting_for_the_confirmation(monkeypatch):
    seen = iter([_boot("a", "ota_0"), _boot("c", "ota_0")])
    d = device.Device("x")
    monkeypatch.setattr(d, "info", lambda **k: next(seen))
    monkeypatch.setattr(d, "push", lambda *a: None)
    with pytest.raises(RolledBack):
        d.ota(type("I", (), {"chip": "esp32"}), confirm=False)


class Pushes(device.Device):
    """Notes what would be uploaded, and refuses the first `refusals` of it."""

    def __init__(self, info, *refusals):
        super().__init__("x")
        self.sent, self.refusals = [], list(refusals)
        self.info = lambda timeout=None: info

    def _request(self, method, path, **kw):
        assert (method, path) == ("POST", "ota")
        self.sent.append((b"".join(kw["content"]), kw["headers"]))
        assert kw["headers"]["Content-Length"] == str(len(self.sent[-1][0]))
        if self.refusals:
            raise self.refusals.pop(0)


def noise(seed: int, size: int = 60_000) -> bytes:
    return random.Random(seed).randbytes(size)


@pytest.fixture
def update(tmp_path):
    """The info of a device whose other slot has an archived image, that image, and the next one."""
    (tmp_path / "old.bin").write_bytes(app_image(b"old", more=noise(1)))
    (tmp_path / "new.bin").write_bytes(app_image(b"new", more=noise(1)[:30_000] + b"other" + noise(1)[30_005:] + noise(2, 5000)))
    old, new = Image.load(tmp_path / "old.bin"), Image.load(tmp_path / "new.bin")
    assert builds.archive(tmp_path / "old.bin", old) is None  # without its ELF file, which this does not need
    return {"ota": {"elf_sha256": "1" * 64, "other_elf_sha256": old.elf_sha256}}, old, new


def test_an_update_has_only_the_sectors_that_the_slot_lacks(update):
    info, old, new = update
    d, said = Pushes(info), []
    size = d.push(new, status=said.append)
    (data, headers), = d.sent
    assert (headers["X-Pet-Base"], headers["X-Pet-Size"]) == (old.elf_sha256, str(len(new.data))) and headers["X-Pet-Sha256"] == new.sha256
    count = -(-len(new.data) // 4096)
    bits, sectors = int.from_bytes(data[:2], "little"), data[2:]
    sent = [n for n in range(count) if bits >> n & 1]
    assert count == 16 and sent == [0, 7, 14, 15] and size == len(data) == 2 + 4 * 4096 and "16 of 63 KB" in said[0]
    slot = bytearray(old.data.ljust(count * 4096, b"\xff"))
    for k, n in enumerate(sent):
        slot[n * 4096 : n * 4096 + 4096] = sectors[k * 4096 : k * 4096 + 4096]
    assert slot[: len(new.data)] == new.data
    # The same build once more, and one that is smaller.
    assert device.changed_sectors(new.data, new.data) == b"\1\0" + new.data[:4096]
    assert device.changed_sectors(new.data, new.data[:5000]) == b"\3" + new.data[:5000].ljust(8192, b"\xff")


def test_an_update_whose_answer_got_lost_still_counts(update, monkeypatch):
    info, old, new = update
    before = {"chip": new.chip, "version": "1", "boot_id": "a", "ota": {"slot": "ota_0", "confirmed": True}}
    after = {"chip": new.chip, "version": "2", "boot_id": "b", "ota": {"slot": "ota_1", "confirmed": True}}
    monkeypatch.setattr(device.time, "sleep", lambda s: None)

    class Loses(device.Device):
        def __init__(self, *infos):
            super().__init__("192.0.2.1")
            self.infos = list(infos)

        def info(self, timeout=None):
            return self.infos.pop(0) if len(self.infos) > 1 else self.infos[0]

        def push(self, *_):
            raise NoAnswer("timed out")

    # Still on the old boot for a moment (pet_restart(1000)) before restarting into the new slot.
    assert Loses(before, before, after).ota(new) == after
    # Restarted into the old slot, as after a power loss. Nothing says that the new firmware ran.
    with pytest.raises(NoAnswer, match="still runs 1"):
        Loses(before, before | {"boot_id": "b"}).ota(new)
    # The new firmware was seen running, and then went back.
    trying = after | {"ota": {"slot": "ota_1", "confirmed": False}}
    with pytest.raises(RolledBack):
        Loses(before, trying, trying, before | {"boot_id": "c"}).ota(new)
    # Never restarted -> original NoAnswer propagates.
    with pytest.raises(NoAnswer, match="timed out"):
        Loses(before, before).ota(new, timeout=0.05)


def test_the_whole_image_is_sent_where_that_does_not_work(update, tmp_path):
    info, old, new = update

    def whole(d):
        said = []
        assert d.push(new, status=said.append) == len(new.data)
        assert d.sent[-1][0] == new.data and "X-Pet-Base" not in d.sent[-1][1]
        return len(d.sent), " ".join(said)

    assert whole(Pushes({"ota": {"elf_sha256": old.elf_sha256}})) == (1, "")  # CONFIG_PET_OTA_SECTORS=n, or an empty slot
    assert whole(Pushes({"ota": {"other_elf_sha256": "0" * 64}})) == (1, "")  # not archived here
    times, said = whole(Pushes(info, Rejected("image is damaged", 400)))
    assert times == 2 and "image is damaged" in said
    with pytest.raises(Rejected, match="busy"):
        Pushes(info, Rejected("busy", 409)).push(new)
    assert builds.find_image(old.elf_sha256[:16]).data == old.data
    (tmp_path / "builds" / "proj" / f"{old.elf_sha256[:16]}.bin").write_bytes(b"cut")
    assert builds.find_image(old.elf_sha256) is None and whole(Pushes(info)) == (1, "")


def test_a_chip_that_only_the_device_knows_is_left_to_it(monkeypatch):
    d = Pushes(_boot("a", "ota_0"))
    monkeypatch.setattr(d, "push", lambda *a: (_ for _ in ()).throw(Rejected("image is for another chip")))
    with pytest.raises(EspetError, match="image is for esp32s3, the device is esp32"):
        d.ota(type("I", (), {"chip": "esp32s3"}))
    with pytest.raises(Rejected):
        d.ota(type("I", (), {"chip": "chip 99"}))


def test_mdns_finds_a_device_by_part_of_its_id(monkeypatch):
    zero = discover.Zeroconf
    monkeypatch.setattr(discover, "Zeroconf", lambda: zero(interfaces=["127.0.0.1"]))
    d = FakeDevice()
    zc = d.advertise()
    try:
        f = discover.resolve("aabbcc")
        assert (f.id, f.host, f.project) == (d.id, "127.0.0.1", "proj")
        assert known.complete("") == [d.id]
        with pytest.raises(NotFound):
            discover.resolve("nothing")
    finally:
        zc.close()
        d.close()


def test_devices_on_the_broker_are_remembered():
    class Broker:
        def collect(self, seconds):
            return {"p-000002": {"info": {}, "online": False}, "p-000001": {"info": {}, "online": True}}

    assert len(discover.on_broker(Broker())) == 2
    assert known.complete("") == ["p-000001", "p-000002"]


def test_only_safe_and_recent_ids_are_completed(monkeypatch, tmp_path):
    assert known.complete("") == []
    known.remember(["lamp-000001", "lamp-000002", "clock-000003", "", "../x", "$(id)", "a b", "-d", "a\n"])
    assert known.complete("") == ["clock-000003", "lamp-000001", "lamp-000002"]
    assert known.complete("lamp") == ["lamp-000001", "lamp-000002"]
    (known.folder() / "$(id)").touch()
    os.utime(known.folder() / "lamp-000001", (0, 0))
    assert known.complete("") == ["clock-000003", "lamp-000002"]
    known.remember(["lamp-000001"])  # seen again
    assert known.complete("lamp") == ["lamp-000001", "lamp-000002"]

    (tmp_path / "file").touch()
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path / "file"))
    known.remember(["lamp-000001"])  # cannot be saved, which is no error
    assert known.complete("") == []


@pytest.mark.parametrize("line", ["info -d la", "config get -d la", "wifi list --device la", "ota x.bin -d la", "ota x.bin --device la"])
def test_the_shell_completes_device_ids(monkeypatch, capsys, line):
    known.remember(["lamp-000001", "clock-000002"])
    monkeypatch.setattr(discover, "Zeroconf", lambda: pytest.fail("searched the network"))
    monkeypatch.setenv("_ESPET_COMPLETE", "complete_bash")
    monkeypatch.setenv("COMP_WORDS", f"espet {line}")
    monkeypatch.setenv("COMP_CWORD", str(len(line.split())))
    code, out, _ = run(monkeypatch, capsys)
    assert code == 0 and out.split() == ["lamp-000001"]


def test_merge_and_pick():
    a = discover.merge([
        [Found("p-000001", host="1.2.3.4", state="online")],
        [Found("p-000001", version="2", state="offline", mqtt=False), Found("p-000002", mqtt=False, state="offline")],
        [Found("p-000003", setup_ap=True)],
    ])  # fmt: skip
    assert [d.id for d in a] == ["p-000001", "p-000002", "p-000003"]
    assert (a[0].state, a[0].version, a[0].mqtt) == ("online", "2", False)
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
    assert settings.load(use_env=False) == s


def test_concurrent_saves_do_not_collide(tmp_path):
    from concurrent.futures import ThreadPoolExecutor

    elf = tmp_path / "fw.elf"
    elf.write_bytes(b"same-elf")
    sha = hashlib.sha256(b"same-elf").hexdigest()
    img = Image(b"bin-data", "proj", "1", "esp32", sha, "")
    s = settings.Settings()
    s.wifi.ssid = "net"

    def work(n: int) -> None:
        builds.archive(tmp_path / "fw.bin", img)
        builds.seen({"id": "proj-aabbcc", "build_id": f"{n:016x}"})
        builds.in_use()
        settings.save(s)

    with ThreadPoolExecutor(8) as pool:
        list(pool.map(work, range(32)))
    assert settings.load(use_env=False).wifi.ssid == "net"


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
        if "--active" in args:
            return "802-11-wireless:home-uuid\n"
        if args[-2:] == ("con", "show"):
            new = f"new-uuid:{dev.id} 1\n" if any("connect" in a for a in log) else ""
            return f"saved-uuid:{dev.id}\nhome-uuid:Home\n{new}"
        return ""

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
    assert [a for a in log if "show" not in a][1:] == [("con", "delete", "uuid", "new-uuid"), ("con", "up", "uuid", "home-uuid")]
    assert dev.config["framework"]["name"] == "x"


def test_setup_of_firmware_without_mqtt(monkeypatch, dev):
    @contextmanager
    def join(ssid, password):
        yield dev.host

    dev.has_mqtt = False
    cmd = device.Device.cmd
    monkeypatch.setattr(device.Device, "cmd", lambda self, name, args=None: {} if name == "wifi-add" else cmd(self, name, args))
    monkeypatch.setattr(softap, "joined", join)
    monkeypatch.setattr(setup, "mdns", lambda s, want: [Found(want, host=dev.host)])
    cfg = settings.Settings()
    cfg.wifi.ssid, cfg.mqtt.host = "net", "broker"
    assert setup.over_ap(dev.id, cfg, {"name": "x"}).mqtt is None
    assert [b for m, _, b in dev.requests if m == "PATCH"] == [{"name": "x"}]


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
    assert not list((tmp_path / "builds" / "proj").glob(f"{ids[0]}.*"))  # its image went too
    assert builds.archive(tmp_path / "fw.bin", Image(b"", "proj", "1", "esp32", "0" * 64, "")) is None
    assert builds.archive(tmp_path / "other.bin", image) is None


def app_image(elf: bytes, project: bytes = b"proj", more: bytes = b"") -> bytes:
    b = bytearray(400) + more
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
    assert run(monkeypatch, capsys, "info", "-d", dev.host)[0] == 0
    assert builds.in_use() == {"0123456789abcdef"}
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "file" / "x"))
    (tmp_path / "file").write_text("")  # so nothing can be saved there
    assert run(monkeypatch, capsys, "info", "-d", dev.host)[0] == 0


def test_crash(monkeypatch, capsys, dev, tmp_path):
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "builds"))
    assert "No crash" in run(monkeypatch, capsys, "crash", "-d", dev.host)[1]
    elf = tmp_path / "fw.elf"
    elf.write_bytes(b"elf")
    build = hashlib.sha256(b"elf").hexdigest()[:16]
    dev.crash = {"build_id": build, "task": "app", "pc": "0x400d0000", "cause": 28, "address": "0x00000000", "backtrace": ["0x400d0000"]}
    code, out, err = run(monkeypatch, capsys, "crash", "-d", dev.host)
    assert code == 0 and "0x400d0000" in out and "exception 28" in out and "--elf" in err
    monkeypatch.setattr(crash, "locate", lambda elf, addresses: [f"{a}: f at x.c:1" for a in addresses])
    assert "f at x.c:1" in run(monkeypatch, capsys, "crash", "-d", dev.host, "--elf", str(elf))[1]
    elf.write_bytes(b"another")
    code, _, err = run(monkeypatch, capsys, "crash", "-d", dev.host, "--elf", str(elf))
    assert code == 1 and "not the firmware in question" in err
    assert run(monkeypatch, capsys, "crash", "-d", dev.host, "--clear")[0] == 0 and dev.crash is None


def test_crash_tools_from_docker(monkeypatch, tmp_path):
    seen = []

    def ends(code, stderr):
        def run(command, **kw):
            seen.append(command)
            assert kw["timeout"] > crash.TIMEOUT
            return subprocess.CompletedProcess(command, code, "", stderr)

        monkeypatch.setattr(crash.subprocess, "run", run)

    monkeypatch.setattr(crash.shutil, "which", lambda tool: "docker" if tool == "docker" else None)
    elf = tmp_path / "x.elf"
    elf.write_bytes(bytes(20))
    for code, stderr, say in ((125, "docker: Error response from daemon: No such image: x", "docker pull espressif/idf"), (124, "", "did not finish"), (1, "oh", "failed:\noh")):
        ends(code, stderr)
        with pytest.raises(EspetError, match=say):
            crash.locate(elf, ["0x1"])
    assert "--pull never" in " ".join(seen[0])  # it is several GB


def test_reading_an_image_loads_no_network_libraries():
    code = "import sys, espet.image, espet; espet.Image; assert not {'httpx', 'zeroconf', 'serial'} & set(sys.modules); espet.Device, espet.find; from espet import trace, Broker"
    subprocess.run([sys.executable, "-c", code], check=True)


def test_gui_is_optional(monkeypatch, capsys):
    monkeypatch.setitem(sys.modules, "espet_gui", None)  # as if not installed
    code, _, err = run(monkeypatch, capsys, "gui", "--no-browser")
    assert code == 1 and "host[gui]" in err
