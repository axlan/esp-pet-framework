import os
import pty
import threading

import pytest

from espet import improv
from espet.errors import EspetError, NotFound


def result(command: int, *items: str) -> bytes:
    data = improv.encode_strings(*items)
    return improv.encode(improv.RESULT, bytes([command, len(data)]) + data)


class FakeSerial:
    """A device on a pty that logs text between its packets, like a real one."""

    def __init__(self, answers, ignore_first: int = 0):
        self.master, slave = pty.openpty()
        import tty

        tty.setraw(slave)
        self.port = os.ttyname(slave)
        self.slave = slave
        self.got = []
        self.ignore = ignore_first
        self.answers = answers
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        parser = improv.Parser()
        while True:
            try:
                data = os.read(self.master, 256)
            except OSError:
                return
            for kind, payload in parser.feed(data):
                self.got.append((kind, payload))
                if self.ignore:
                    self.ignore -= 1
                    continue
                reply = self.answers.get(payload[0])
                if reply:
                    os.write(self.master, b"I (123) wifi: IMPRO noise\r\n" + reply + b"I (124) more\r\n")


def test_parser_survives_noise_splits_and_corruption():
    good = improv.encode(improv.STATE, b"\x02")
    bad = bytearray(good)
    bad[9] ^= 1
    stream = b"log IMPROV" + bytes(bad) + b"text" + good + b"tail" + good
    p, out = improv.Parser(), []
    for i in range(len(stream)):
        out += p.feed(stream[i : i + 1])
    assert out == [(improv.STATE, b"\x02")] * 2


def test_encoding_matches_the_specification():
    packet = improv.encode_rpc(1, improv.encode_strings("ab", "c"))
    assert packet[:-2] == b"IMPROV\x01\x03\x07\x01\x05\x02ab\x01c"
    assert packet[-2] == sum(packet[:-2]) & 0xFF


def test_info_while_booting_then_wifi():
    dev = FakeSerial(
        {3: result(3, "proj", "1.2", "ESP32", "proj-aabbcc"), 1: result(1, "http://192.168.1.7/pet")}, ignore_first=1
    )
    with improv.Improv(dev.port) as i:
        info = i.info(timeout=5)
        assert (info.project, info.version, info.id) == ("proj", "1.2", "proj-aabbcc")
        assert i.send_wifi("Näme", "pass word", timeout=5) == "192.168.1.7"
    sent = [p for _, p in dev.got if p[0] == 1]
    assert len(sent) == 1  # credentials are not repeated
    assert improv.decode_strings(sent[0][2:]) == ["Näme", "pass word"]


def test_wrong_password_is_reported():
    dev = FakeSerial({1: improv.encode(improv.ERROR, b"\x03")})
    with improv.Improv(dev.port) as i, pytest.raises(EspetError, match="could not connect"):
        i.send_wifi("a", "b", timeout=5)


def test_silence_and_missing_port():
    dev = FakeSerial({})
    with improv.Improv(dev.port) as i, pytest.raises(NotFound):
        i.info(timeout=0.5)
    with pytest.raises(NotFound):
        improv.Improv("/dev/does-not-exist")
