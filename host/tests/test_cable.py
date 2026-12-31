import json
import socket
import threading

import pytest
from test_cli import clean, run  # noqa: F401

from espet import cable, known, settings
from espet.errors import EspetError, NoAnswer, NotFound, Rejected


class Board:
    """A device's console. Quiet at first, and with log text around its replies."""

    def __init__(self, ignore=1, broken=False):
        self.lines, self.ignore, self.broken = [], ignore, broken
        self.config, self.online = {}, False
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.url = f"socket://127.0.0.1:{self.listener.getsockname()[1]}"
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self):
        while True:
            try:
                s = self.listener.accept()[0]
            except OSError:
                return
            for raw in s.makefile("rb"):
                if not raw.strip():
                    continue
                if self.ignore:
                    self.ignore -= 1  # still starting
                    s.sendall(b"rst:0x1 \xff\xfe@pet {broken\n")
                    continue
                name, _, args = raw.decode().partition(" ")
                args = json.loads(args)
                id = args.pop("_id")
                self.lines.append((name, args))
                reply = {"_id": id, "cmd": name, **self.answer(name, args)}
                data = b"I (12) app: half a li" + b"@pet " + json.dumps(reply).encode() + b"\r\nI (13) x: y\n"
                s.sendall(b'@pet {"_id":1,"ok":true,"result":{"old":1}}\n' + data[:30])
                s.sendall(data[30:])

    def answer(self, name, args):
        if name == "info":
            wifi = {"connected": self.online, "ip": "10.0.0.9" if self.online else ""}
            return {"ok": True, "result": {"id": "p-000001", "wifi": wifi, "mqtt": {"connected": self.online}}}
        if name == "schema":
            return {"ok": True, "result": {"settings": [], "commands": []}}
        if name == "config-set":
            self.config.update(args)
        elif name == "wifi-add":
            self.online = not self.broken
        elif name != "config-get":
            return {"ok": False, "error": "unknown command"}
        return {"ok": True, "result": {"framework": self.config, "app": {}, "secrets": {}}}


@pytest.fixture
def board():
    b = Board()
    yield b
    b.listener.close()


def test_commands(board):
    from espet.device import Device

    with cable.SerialDevice(board.url) as d:
        assert not isinstance(d, Device)
        assert d.info()["id"] == "p-000001"
        assert d.set_config({"name": "caf\u00e9", "level": None})["framework"]["level"] is None
        with pytest.raises(Rejected, match="unknown command"):
            d.cmd("nope")
        assert d.schema() == {"settings": [], "commands": []}
        for refused in (d.coredump, d.log, d.trace, lambda: d.cmd("x", {"a": "x" * 2100})):
            with pytest.raises(EspetError):
                refused()


def test_a_command_is_never_sent_twice(board, monkeypatch):
    d = cable.SerialDevice(board.url, timeout=0.3)
    d.info()
    monkeypatch.setattr(board, "ignore", 1)
    with pytest.raises(NoAnswer):
        d.cmd("reboot")
    assert ("reboot", {}) not in board.lines and board.ignore == 0


def test_no_port(monkeypatch):
    with pytest.raises(NotFound, match="cannot open"):
        cable.SerialDevice("/dev/does-not-exist")
    assert cable.is_port("COM3") and cable.is_port("/dev/ttyACM0")
    assert not cable.is_port("192.168.1.2:80") and not cable.is_port("com-lamp") and not cable.is_port("COM3x")


def test_cli(board, monkeypatch, capsys):
    assert "p-000001" in run(monkeypatch, capsys, "info", "-d", board.url)[1]
    assert run(monkeypatch, capsys, "config", "set", "-d", board.url, "level=5")[0] == 0
    assert run(monkeypatch, capsys, "config", "get", "-d", board.url, "level")[1].strip() == "5"
    assert run(monkeypatch, capsys, "wifi", "add", "-d", board.url, "net", "--password", "pw")[0] == 0
    assert board.lines[-1] == ("wifi-add", {"ssid": "net", "password": "pw", "priority": "10"})


def test_setup(board, monkeypatch, capsys):
    monkeypatch.setenv("MQTT_HOSTNAME", "broker")
    args = ("--json", "setup", "--port", board.url, "--ssid", "net", "--password", "pw", "--name", "Desk")
    code, out, _ = run(monkeypatch, capsys, *args)
    assert code == 0 and json.loads(out) == [{"ok": True, "id": "p-000001", "host": "10.0.0.9", "mqtt": True}]
    assert board.config["mqtt_host"] == "broker" and board.config["name"] == "Desk"
    assert ("wifi-add", {"ssid": "net", "password": "pw"}) in board.lines
    assert known.complete("") == ["p-000001"]


def test_setup_with_a_wrong_password(monkeypatch):
    board = Board(ignore=0, broken=True)
    cfg = settings.Settings()
    cfg.wifi.ssid = "net"
    from espet import setup

    wait = cable.SerialDevice.wait
    monkeypatch.setattr(cable.SerialDevice, "wait", lambda self, ready, timeout: wait(self, ready, 0.5, 0.1))
    with pytest.raises(EspetError, match="could not connect to net"):
        setup.over_cable(board.url, cfg, {})
