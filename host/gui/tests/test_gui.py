import hashlib
import json
import socket
import time
from urllib.parse import quote

import httpx
import pytest
from fake import FakeDevice, part, record
from test_cable import Board
from test_cli import clean, dev  # noqa: F401  (fixtures)
from test_log import FLASH, make_elf

from espet import builds, crash, discover, ops, release, settings, setup, softap, trace as traces
from espet.discover import Found
from espet.errors import EspetError, NotFound, RolledBack
from espet_gui import server as gui

ELF = b"\x7fELF\x01\x01" + b"\0" * 100


@pytest.fixture
def web(monkeypatch, tmp_path):
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "builds"))
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path / "cache"))
    with gui.Server() as s, httpx.Client(base_url=s.url, headers={"X-Espet": "1"}, timeout=10) as c:
        c.backend = s.backend
        yield c


def firmware(elf=ELF):
    b = bytearray(400)
    b[0], b[23], b[32:36] = 0xE9, 1, b"\x32\x54\xcd\xab"
    b[48:51], b[80:84] = b"2.0", b"proj"
    b[32 + 144 : 32 + 176] = hashlib.sha256(elf).digest()
    return bytes(b) + hashlib.sha256(b).digest()


def job(web, reply):
    assert reply.status_code == 200, reply.text
    id = reply.json()["job"]
    for _ in range(100):
        j = next(j for j in web.get("api/jobs").json() if j["id"] == id)
        if j["state"] != "running":
            return j
        time.sleep(0.05)
    raise AssertionError("the job does not end")


def test_page_is_served_and_other_sites_are_kept_out(web):
    for path in ("/", "/app.js", "/style.css"):
        r = web.get(path)
        assert r.status_code == 200 and "default-src 'self'" in r.headers["content-security-policy"]
    # Directly, as httpx would tidy up the path first.
    with socket.create_connection((web.base_url.host, web.base_url.port), 5) as s:
        s.sendall(b"GET /../server.py HTTP/1.0\r\nHost: localhost\r\n\r\n")
        assert s.makefile("rb").readline().split()[1] == b"404"
    assert web.get("api/nothing").status_code == 404
    assert httpx.get(f"{web.base_url}api/defaults").status_code == 403  # without the header
    assert web.get("api/defaults", headers={"Host": "evil.example:8071"}).status_code == 403
    assert web.get("api/defaults", headers={"Host": "localhost:8071"}).status_code == 200


def test_page_can_be_opened_to_the_network(monkeypatch):
    monkeypatch.setattr(release, "_route", lambda towards: "127.0.0.1" if towards == "127.0.0.1" else "192.168.1.5")
    with gui.Server(0, "0.0.0.0") as s:
        assert s.url.startswith("http://192.168.1.5:")
        at = f"http://127.0.0.1:{s.httpd.server_address[1]}/api/jobs"
        for host, status in (("192.168.1.5:8071", 200), ("evil.example:8071", 403), ("", 403)):
            assert httpx.get(at, headers={"X-Espet": "1", "Host": host}).status_code == status


def test_device(web, dev):  # noqa: F811
    at = f"api/devices/{dev.host}"
    assert web.get(f"{at}/info").json()["id"] == dev.id
    assert web.get(f"{at}/schema").json()["commands"][0]["name"] == "echo"
    assert web.patch(f"{at}/config", json={"level": 5}).json()["app"]["level"] == 5
    assert web.get(f"{at}/config").json()["app"]["level"] == 5
    r = web.patch(f"{at}/config", json={"bad": 1})
    assert r.status_code == 400 and r.json() == {"error": "unknown setting 'bad'", "kind": "Rejected"}
    assert web.patch(f"{at}/config", content=b"[1]").status_code == 400
    assert web.post(f"{at}/cmd/echo", json={"value": "4"}).json() == {"value": 4}
    elf = make_elf(address=FLASH, memory=b"I (1) a: b\n\0")
    dev.build = hashlib.sha256(elf).hexdigest()[:16]
    dev.lines = [FLASH.to_bytes(4, "little")]
    r = web.get(f"{at}/log")
    assert r.json()["kind"] == "NoElf" and r.json()["build"] == dev.build
    assert web.post("api/elf", params={"build": dev.build}, content=elf).status_code == 200
    pages = [web.get(f"{at}/log").json() for _ in range(2)]
    dev.lines.append("I (2) c: d\n")
    for log in pages:  # each reads on by itself
        assert log["text"] == "I (1) a: b\n"
        new = [web.get(f"{at}/log", params={"after": log["cursor"]}).json()["text"] for _ in range(2)]
        assert new == ["I (2) c: d\n", ""]
    assert web.get("api/devices/127.0.0.1:1/info").status_code == 502


def test_find_gives_addresses_to_later_requests(web, dev, monkeypatch):  # noqa: F811
    monkeypatch.setattr(discover, "find", lambda cfg: ([Found(dev.id, host=dev.host)], ["MQTT: down"]))
    monkeypatch.setattr(discover, "resolve", lambda n: pytest.fail("looked again"))
    r = web.get("api/devices").json()
    assert r["devices"][0]["host"] == dev.host and "MQTT: down" in r["problems"]
    assert web.get(f"api/devices/{dev.id}/info").json()["id"] == dev.id


def test_a_device_that_moved_is_looked_up_again(web, dev, monkeypatch):  # noqa: F811
    web.backend._hosts[dev.id] = "127.0.0.1:1", time.monotonic() + 60
    monkeypatch.setattr(discover, "resolve", lambda n: Found(dev.id, host=dev.host))
    assert web.get(f"api/devices/{dev.id}/info").status_code == 502
    assert web.get(f"api/devices/{dev.id}/info").json()["id"] == dev.id


def test_mqtt_is_used_where_http_cannot_reach(web, monkeypatch):
    sent = []

    class FakeBroker:
        def __init__(self, cfg): ...
        __enter__ = lambda self: self
        __exit__ = lambda self, *_: None
        collect = lambda self, seconds: {"p-000001": {"info": {"project": "p"}, "online": True}}
        cmd = lambda self, *a: sent.append(a) or {"id": "p-000001"}

    def missing(name):
        raise NotFound("no")

    monkeypatch.setenv("MQTT_HOSTNAME", "broker")
    monkeypatch.setattr(ops, "Broker", FakeBroker)
    monkeypatch.setattr(discover, "resolve", missing)
    assert web.get("api/devices/p-000001/info").json() == {"id": "p-000001"}
    web.get("api/devices/p-000001/schema")
    web.patch("api/devices/p-000001/config", json={"level": 1})
    assert sent == [("p-000001", "info", {}), ("p-000001", "schema", {}), ("p-000001", "config-set", {"level": 1})]


def test_serial_port(web):
    board = Board()
    at = f"api/devices/{board.url.replace('/', '%2F')}"
    assert web.get(f"{at}/info").json()["id"] == "p-000001"
    assert web.get(f"{at}/schema").json() == {"settings": [], "commands": []}
    assert web.patch(f"{at}/config", json={"level": 3}).json()["framework"] == {"level": 3}
    assert "network" in web.get(f"{at}/log").json()["error"]
    board.listener.close()


def test_only_ports_are_opened(web, tmp_path):
    file = tmp_path / "file"
    file.write_text("precious")
    url = f"spy://loop://?file={file}"
    assert web.get(f"api/devices/{quote(url, safe='')}/info").status_code == 400
    assert web.post("api/setup", json={"port": url}).status_code == 400
    assert file.read_text() == "precious"


def test_crash(web, dev, monkeypatch):  # noqa: F811
    at, build = f"api/devices/{dev.host}", hashlib.sha256(ELF).hexdigest()[:16]
    assert web.get(f"{at}/crash").json() is None
    dev.crash = {"build_id": build, "task": "app", "cause": 28, "address": "0x0", "backtrace": ["0x400d0000"]}
    c = web.get(f"{at}/crash").json()
    assert c["lines"] == ["0x400d0000"] and not c["has_elf"]
    r = web.get(f"{at}/crash/log")
    assert r.json()["kind"] == "NoElf" and r.json()["build"] == build

    for wrong in (b"text", ELF + b"1"):
        assert web.post("api/elf", params={"build": build}, content=wrong).status_code == 400
    assert web.post("api/elf", content=ELF).status_code == 400
    assert builds.find(build) is None
    assert web.post("api/elf", params={"build": build}, content=ELF).status_code == 200
    monkeypatch.setattr(crash, "locate", lambda elf, addresses: [f"{a}: f at x.c:1" for a in addresses])
    assert web.get(f"{at}/crash").json()["lines"] == ["0x400d0000: f at x.c:1"]


def test_update(web, dev, monkeypatch, tmp_path):  # noqa: F811
    assert "not an ESP" in web.post("api/upload", content=b"x").json()["error"]
    up = web.post("api/upload", content=firmware()).json()
    assert (up["project"], up["version"], up["chip"]) == ("proj", "2.0", "esp32")
    assert web.post("api/upload", params={"for": up["upload"]}, content=ELF + b"1").status_code == 400
    assert web.post("api/upload", params={"for": up["upload"]}, content=ELF).status_code == 200
    for _ in range(2):  # neither again, nor in place of the right ELF file
        assert web.post("api/upload", content=firmware()).json() == up
    web.post("api/upload", params={"for": up["upload"]}, content=ELF + b"1")
    assert sorted(p.suffix for p in web.backend.folder.iterdir()) == [".bin", ".elf"]
    seen = []

    def ota(self, image, force, progress, status):
        seen.append((self.host, image.version, force))
        progress(1, 2)
        return {"id": dev.id, "version": image.version}

    monkeypatch.setattr(ops.Device, "ota", ota)
    at = f"api/devices/{dev.host}/ota"
    j = job(web, web.post(at, json={"upload": up["upload"]}))
    assert j["state"] == "done" and seen == [(dev.host, "2.0", False)] and "confirmed 2.0" in j["lines"][-1]
    assert builds.find(hashlib.sha256(ELF).hexdigest()[:16])

    def fails(self, *_):
        raise RolledBack("went back")

    monkeypatch.setattr(ops.Device, "ota", fails)
    path = tmp_path / "fw.bin"
    path.write_bytes(firmware(b"another"))
    j = job(web, web.post(at, json={"path": str(path)}))
    assert j["state"] == "failed" and j["error"]["kind"] == "RolledBack" and "No matching ELF" in j["lines"][0]
    for gone in ({"upload": "../../x"}, {"path": "fw.bin"}, {}):
        assert web.post("api/image", json=gone).status_code == 400


def test_old_uploads_make_room(web, monkeypatch):
    monkeypatch.setattr(gui, "KEEP_UPLOADS", 2)
    ids = []
    for n in range(4):
        elf = ELF + b"%d" % n
        ids.append(web.post("api/upload", content=firmware(elf)).json()["upload"])
        assert web.post("api/upload", params={"for": ids[-1]}, content=elf).status_code == 200
        time.sleep(0.02)
    assert {p.stem for p in web.backend.folder.iterdir()} == set(ids[2:])
    assert "Choose the file again" in web.post("api/image", json={"upload": ids[0]}).json()["error"]


def test_mistakes_in_requests_are_not_bugs(web, dev):  # noqa: F811
    good = {"ssid": "a"}, {"host": "", "user": ""}
    for method, path, body in (
        ("PUT", "defaults", {}), ("PUT", "defaults", {"wifi": [], "mqtt": {}}), ("PUT", "defaults", {"wifi": good[0], "mqtt": {}}),
        ("PUT", "defaults", {"wifi": good[0], "mqtt": {**good[1], "port": 70000}}),
        ("POST", f"devices/{dev.host}/trace", {"seconds": "x"}), ("POST", f"devices/{dev.host}/trace", {"seconds": -1}),
        ("POST", "setup", {"targets": "p-000001"}), ("POST", "setup", {"targets": [1]}), ("POST", "setup", {"port": 3}),
        ("POST", "image", {"path": 5}), ("POST", "image", {"upload": ["x"]}),
    ):  # fmt: skip
        r = web.request(method, f"api/{path}", json=body)
        assert r.status_code == 400 and "must be" in r.json()["error"], (path, body)
    assert web.post(f"api/devices/{dev.host}/trace", content=b'{"seconds": NaN}').status_code == 400
    for length in (b"x", b"-1", b"1_0"):
        with socket.create_connection((web.base_url.host, web.base_url.port), 5) as s:
            s.sendall(b"POST /api/image HTTP/1.1\r\nHost: localhost\r\nX-Espet: 1\r\nContent-Length: " + length + b"\r\n\r\n")
            assert s.makefile("rb").readline().split()[1] == b"400"


def test_a_trace_that_ends_early_is_kept(web, dev, monkeypatch):  # noqa: F811
    monkeypatch.setattr(ops.Device, "trace", lambda self, cursor: junk.pop(0))
    monkeypatch.setattr(traces, "sleep", lambda s: None)
    junk = [part(0, record(5, 0, 1)), b"junk"]
    reply = web.post(f"api/devices/{dev.host}/trace", json={"seconds": 5})
    j = job(web, reply)
    assert j["state"] == "done" and j["file"]
    r = web.get(f"api/jobs/{j['id']}/result").json()
    assert "another format" in r["problem"] and r["switches"] == 1


def test_a_release_is_withdrawn_when_stopped(monkeypatch, web, tmp_path):
    sent = []

    class FakeBroker:
        def __init__(self, cfg): ...
        __enter__ = lambda self: self
        __exit__ = lambda self, *_: None
        publish = lambda self, topic, text, retain=False: sent.append((topic, text))

    monkeypatch.setattr(gui, "Broker", FakeBroker)
    monkeypatch.setattr(release, "local_address", lambda broker: "127.0.0.1")
    path = tmp_path / "fw.bin"
    path.write_bytes(firmware())
    id = web.post("api/release", json={"path": str(path)}).json()["job"]
    for _ in range(100):
        if sent:
            break
        time.sleep(0.05)
    message = json.loads(sent[0][1])
    assert httpx.get(message["url"]).content == firmware()
    assert web.delete(f"api/jobs/{id}").status_code == 400
    web.backend.close()  # as at the end of `espet gui`
    assert sent[1:] == [("pet/proj/release", "")]


def test_setup(web, monkeypatch):
    seen = []

    def over_ap(target, cfg, extra, ap_password, status):
        seen.append((target, cfg.wifi.ssid, cfg.wifi.password, extra, ap_password))
        if target == "p-000002":
            raise EspetError("no luck")
        return setup.Result(target, "1.2.3.4", None)

    monkeypatch.setattr(setup, "over_ap", over_ap)
    s = settings.Settings()
    s.wifi.ssid, s.wifi.password = "home", "secret"
    settings.save(s)
    j = job(web, web.post("api/setup", json={"targets": ["p-000001"], "ssid": "home", "password": "", "name": "Desk"}))
    assert j["state"] == "done" and seen == [("p-000001", "home", "secret", {"name": "Desk"}, "")]
    j = job(web, web.post("api/setup", json={"targets": ["p-000002", "p-000001"], "ssid": "other"}))
    assert j["state"] == "failed" and j["error"]["error"] == "1 of 2 failed"
    assert seen[1] == ("p-000002", "other", "", {}, "") and len(seen) == 3  # one failure does not end the others
    assert web.post("api/setup", json={}).status_code == 400


def test_saved_passwords_are_never_sent(web, monkeypatch):
    wifi, mqtt = {"ssid": "home", "password": "hush1"}, {"host": "b", "port": 0, "tls": False, "user": "u", "password": "hush2"}
    r = web.put("api/defaults", json={"wifi": wifi, "mqtt": mqtt})
    assert r.json()["wifi"] == {"ssid": "home", "password_set": True} and "hush" not in r.text + web.get("api/defaults").text
    # Left empty they stay, but not for another network or broker.
    web.put("api/defaults", json={"wifi": wifi | {"password": ""}, "mqtt": mqtt | {"host": "c", "password": ""}})
    s = settings.load()
    assert (s.wifi.password, s.mqtt.host, s.mqtt.password) == ("hush1", "c", "")
    # Environment-variable secrets must not be copied onto disk when saving with blank passwords.
    monkeypatch.setenv("ESPET_WIFI_SSID", "env-net")
    monkeypatch.setenv("ESPET_WIFI_PASSWORD", "env-wifi-secret")
    monkeypatch.setenv("MQTT_HOSTNAME", "env-broker")
    monkeypatch.setenv("MQTT_USERNAME", "env-user")
    monkeypatch.setenv("MQTT_PASSWORD", "env-mqtt-secret")
    web.put(
        "api/defaults",
        json={
            "wifi": {"ssid": "env-net", "password": ""},
            "mqtt": {"host": "env-broker", "port": 0, "tls": False, "user": "env-user", "password": ""},
        },
    )
    saved = settings.load(use_env=False)
    assert saved.wifi.password == "" and saved.mqtt.password == ""
    assert "env-wifi-secret" not in settings.path().read_text()
    assert "env-mqtt-secret" not in settings.path().read_text()


def test_the_defaults_form_shows_what_is_saved(web, monkeypatch):
    s = settings.Settings(settings.Wifi("home", "hush1"), settings.Mqtt("broker", user="u", password="hush2"))
    settings.save(s)
    monkeypatch.setenv("ESPET_WIFI_SSID", "guest")
    monkeypatch.setenv("MQTT_HOSTNAME", "elsewhere")
    used, form = web.get("api/defaults").json(), web.get("api/defaults", params={"saved": 1}).json()
    assert (used["wifi"]["ssid"], used["mqtt"]["host"]) == ("guest", "elsewhere")  # for the setup page
    # Saving the form with another port keeps the rest, the passwords too.
    body = {k: {f: v for f, v in form[k].items() if f != "password_set"} | {"password": ""} for k in ("wifi", "mqtt")}
    body["mqtt"]["port"] = 1884
    assert web.put("api/defaults", json=body).json()["wifi"] == {"ssid": "home", "password_set": True}
    s.mqtt.port = 1884
    assert settings.load(use_env=False) == s


def test_concurrent_log_polls_serialize_shared_decoder(web, dev):  # noqa: F811
    from concurrent.futures import ThreadPoolExecutor

    at = f"api/devices/{dev.host}"
    first = web.get(f"{at}/log").json()
    cursor = first["cursor"]
    for n in range(1, 10):
        dev.lines.append(f"I ({n}) a: line-{n}\n")

    def poll(_: int) -> str:
        with httpx.Client(base_url=web.base_url, headers={"X-Espet": "1"}, timeout=10) as c:
            return c.get(f"{at}/log", params={"after": cursor}).json()["text"]

    with ThreadPoolExecutor(6) as pool:
        combined = "".join(pool.map(poll, range(6)))
    assert combined == "".join(f"I ({n}) a: line-{n}\n" for n in range(1, 10))


def test_find_works_without_a_wifi_card(web, monkeypatch):
    monkeypatch.setattr(discover, "find", lambda cfg: ([], []))
    monkeypatch.setattr(softap, "available", lambda: False)
    assert "nmcli" in web.get("api/devices").json()["problems"][0]


def test_two_devices_do_not_share_a_name(web, monkeypatch):
    a, b = FakeDevice("proj-000001"), FakeDevice("proj-000002")
    monkeypatch.setattr(discover, "resolve", lambda n: Found(n, host={a.id: a.host, b.id: b.host}[n]))
    assert [web.get(f"api/devices/{d.id}/info").json()["id"] for d in (a, b)] == [a.id, b.id]
    a.close()
    b.close()
