import struct

import pytest
from test_cli import clean, dev, run  # noqa: F401  (fixtures)

from espet import log
from espet.device import Device
from espet.elf import Elf
from espet.errors import EspetError


def make_elf(symbol: str = "", address: int = 0, size: int = 0, memory: bytes = b"") -> bytes:
    """An ELF file with one symbol, or with one piece of memory."""
    head, strings = 52, b"\0" + symbol.encode() + b"\0"
    symtab = bytes(16) + struct.pack("<IIIBBH", 1, address, size, 0, 0, 0)
    segment = struct.pack("<8I", 1, head + 32, address, 0, len(memory), len(memory), 0, 0)
    body = segment + memory + strings + symtab
    at = head + 32 + len(memory)
    sections = struct.pack("<10I", *[0] * 10)
    sections += struct.pack("<10I", 0, 2, 0, 0, at + len(strings), len(symtab), 2, 0, 4, 16)
    sections += struct.pack("<10I", 0, 3, 0, 0, at, len(strings), 0, 0, 1, 0)
    header = b"\x7fELF\x01\x01\x01" + bytes(9)
    header += struct.pack("<HHIIIIIHHHHHH", 4, 94, 1, 0, head, head + len(body), 0, head, 32, 1, 40, 3, 2)
    return header + body + sections


def ring(size: int, written: str, begun: int = 0) -> bytes:
    text = bytearray(size)
    for i, c in enumerate(written.encode()):
        text[i % size] = c
    return struct.pack("<II", len(written) + begun, len(written)) + text


@pytest.mark.parametrize(
    "written, begun, want",
    [
        ("", 0, ""),
        ("one\ntwo\n", 0, "one\ntwo\n"),
        ("one\ntwo\n", 8, "one\ntwo\n"),  # a third was on its way, into free room
        ("one\ntwo\n", 9, "two\n"),
        ("a\n" * 8, 0, "a\n" * 8),
        ("a\n" * 8, 3, "a\n" * 6),
        ("0123456\n" * 3, 0, "0123456\n"),
        ("0123456\n" * 3, 2, "0123456\n"),
    ],
)
def test_log_from_core_dump(written, begun, want):
    firmware = make_elf("pet_log_text", 0x3FFB0010, 24)
    dump = b"IDF header " + make_elf(address=0x3FFB0010, memory=ring(16, written, begun))
    assert log.from_dump(firmware, dump) == want


def test_missing_log_is_explained():
    dump = make_elf(address=0x3FFB0000, memory=bytes(8))
    with pytest.raises(EspetError, match="CONFIG_PET_LOG"):
        log.from_dump(make_elf("other", 0x3FFB0000, 8), dump)
    with pytest.raises(EspetError, match="CONFIG_PET_LOG"):
        log.from_dump(make_elf("pet_log_text", 0x3FFC0000, 8), dump)
    assert Elf(make_elf("other")).symbol("the") is None


def test_log(monkeypatch, capsys, dev):  # noqa: F811
    assert run(monkeypatch, capsys, "log", dev.host)[1] == "I (1) a: b\n"
    with Device(dev.host) as d:
        _, cursor, _ = d.log()
        dev.log += b"I (2) c: d\n"
        assert d.log(cursor)[0] == "I (2) c: d\n"
    assert run(monkeypatch, capsys, "log", dev.host, "--crash", "-f")[0] == 1
