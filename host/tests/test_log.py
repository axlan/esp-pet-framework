import json
import struct

import pytest
from fake import part, record
from test_cli import build_id, clean, dev, run  # noqa: F401  (fixtures)

from espet import builds, cli, log, trace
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


FLASH = 0x3F400000


def firmware(*strings: bytes) -> tuple[Elf, list[int]]:
    """With these constants, and their addresses."""
    memory, at = b"", []
    for s in strings:
        at.append(FLASH + len(memory))
        memory += s + b"\0"
    return Elf(make_elf(address=FLASH, memory=memory)), at


def i(v: int) -> bytes:
    return struct.pack("<I", v % 2**32)


def q(v: int) -> bytes:
    return struct.pack("<Q", v % 2**64)


def f(v: float) -> bytes:
    return struct.pack("<d", v)


def s(text: bytes) -> bytes:
    return bytes([len(text)]) + text


@pytest.mark.parametrize(
    "form, args, want",
    [
        (b"100%%\n", b"", "100%\n"),
        (b"%d %u %5d|%-5d|%05d", i(-1) + i(-1) + i(42) * 3, "-1 4294967295    42|42   |00042"),
        (b"%x %#X %#x %o %i", i(255) * 2 + i(0) + i(8) + i(7), "ff 0XFF 0 10 7"),
        (b"%hhd %hhu %hd %hu", i(300) + i(-1) + i(40000) + i(70000), "44 255 -25536 4464"),
        (b"%lld %llu %jx %ld %zu", q(-5) + q(-1) + q(1 << 40) + i(-5) + i(6), "-5 18446744073709551615 10000000000 -5 6"),
        (b"%f %.2f %8.3f|%e %G", f(1.5) + f(2.25) + f(-3.14159) + f(12345.678) + f(0.5), "1.500000 2.25   -3.142|1.234568e+04 0.5"),
        (b"%c%c %p", i(65) + i(66) + i(0x3FFB0000), "AB 0x3ffb0000"),
        (b"%s|%6s|%-6s|%.2s|%.s", s(b"") + s(b"abc") * 4, "|   abc|abc   |ab|"),
        (b"%*d|%*d|%.*f|%.*s|%.*s", i(4) + i(1) + i(-4) + i(1) + i(1) + f(0.25) + i(2) + s(b"ab") + i(-1) + s(b"abc"), "   1|1   |0.2|ab|abc"),
        (b"\033[0;32mI (%lu) %s: x\033[0m\n", i(12) + s(b"tag"), "I (12) tag: x\n"),
        (b"%d %d %% %s\n", i(1), "1 … % …\n"),  # the rest did not fit
        (b"%s %d\n", b"\xfeabc", "abc… …\n"),
        ("%d °C\n".encode(), i(20), "20 °C\n"),
    ],
)
def test_formats_as_c_does(form, args, want):
    elf, (at,) = firmware(form)
    assert log.finish(i(at) + args, elf) == want


def test_without_the_elf_file():
    assert log.finish(i(FLASH) + i(1), None) == "<0x3f400000> 01 00 00 00\n" and log.finish(i(FLASH), None) == "<0x3f400000>\n"
    assert log.finish(i(0) + b"text\n", None) == "text\n"


def test_constants_come_from_the_elf_file(monkeypatch):
    elf, (form, tag) = firmware(b"%s: %.3s\n", b"wifi")
    calls = 0
    real_table = elf._table

    def counted(*a):
        nonlocal calls
        calls += 1
        return real_table(*a)

    monkeypatch.setattr(elf, "_table", counted)
    assert log.finish(i(form) + b"\xff" + i(tag) + b"\xff" + i(tag), elf) == "wifi: wif\n"
    assert log.finish(i(form) + b"\xff" + i(1) + s(b""), elf) == "<0x1>: \n"
    assert "no text at 0x5" in log.finish(i(5), elf)
    assert log.finish(i(0) + b"\033[0;31mfinished %d\033[0m\n", elf) == "finished %d\n"
    assert calls == 1  # program headers parsed once and cached
    assert elf.section(".missing") is None and elf.section(".missing") is None
    assert calls == 2  # section table parsed once and cached


def test_lines_in_pieces():
    """As ESP-IDF's log version 2 sends them, here from two tasks at once."""
    elf, at = firmware(b"%c (%d) ", b"value %d", b"\n")
    pieces = [(0, i(at[0]) + i(73) + i(5)), (1, i(0) + b"other\n"), (0, i(at[1]) + i(7)), (0, i(at[2]))]
    d = trace.Decoder(lambda build: elf)
    events, _ = d.part(part(0, b"".join(record(trace.LINE, task, 1, p) for task, p in pieces)))
    assert [(e.task, e.value) for e in events] == [("IDLE0", "other"), ("app", "I (5) value 7")]


def test_log_from_core_dump():
    data = record(trace.LINE, 0, 5, i(0) + b"one\n") + record(trace.LINE, 1, 5, i(0) + b"two\n")
    names = b"app".ljust(16, b"\0") + b"main".ljust(30 * 16, b"\0")
    size, tail = 64, 50  # the records wrap
    ring = bytearray(size)
    for k, b in enumerate(data):
        ring[(tail + k) % size] = b
    memory = names + struct.pack("<IIQQ", tail + len(data), tail, 1_000_000, 1_000_010) + ring
    elf = make_elf("pet_log_records", 0x3FFB0010, len(memory))
    dump = b"IDF header " + make_elf(address=0x3FFB0010, memory=memory)
    events = trace.log_from_dump(elf, dump)
    assert [(e.time, e.task, e.value) for e in events] == [(1.000005, "app", "one"), (1.00001, "main", "two")]
    assert trace.from_dump(elf, dump) == events  # built without traces
    with pytest.raises(EspetError, match="neither"):
        trace.from_dump(make_elf("other", 0x3FFB0010, 8), dump)


def test_missing_log_is_explained(monkeypatch):
    dump = make_elf(address=0x3FFB0000, memory=bytes(8))
    with pytest.raises(EspetError, match="CONFIG_PET_LOG"):
        trace.log_from_dump(make_elf("other", 0x3FFB0000, 8), dump)
    assert Elf(make_elf("other")).symbol("the") is None


def test_log(monkeypatch, capsys, dev, tmp_path):  # noqa: F811
    # Finished text needs no ELF file.
    assert run(monkeypatch, capsys, "log", "-d", dev.host) == (0, "I (1) a: b\n", "")
    assert run(monkeypatch, capsys, "trace", "-d", dev.host)[1].endswith("I (1) a: b\n")
    elf = make_elf(address=FLASH, memory=b"I (1) a: %c\n\0")
    dev.lines = [i(FLASH) + i(ord("b"))]
    code, out, err = run(monkeypatch, capsys, "log", "-d", dev.host)
    assert code == 0 and out == "<0x3f400000> 62 00 00 00\n" and dev.build in err and "--elf" in err
    file = tmp_path / "fw.elf"
    file.write_bytes(elf)
    dev.build = build_id(elf)
    assert run(monkeypatch, capsys, "log", "-d", dev.host, "--elf", str(file))[1] == "I (1) a: b\n"
    builds.keep(file, builds.digest(file), "proj")
    dev.lines.append("I (2) c: d\n")
    assert run(monkeypatch, capsys, "log", "-d", dev.host)[1] == "I (1) a: b\nI (2) c: d\n"
    out = json.loads(run(monkeypatch, capsys, "--json", "log", "-d", dev.host)[1])
    assert out[1] == {"time": 0.002, "task": "app", "text": "I (2) c: d"}
    assert run(monkeypatch, capsys, "log", "-d", dev.host, "--crash", "-f")[0] == 1


def test_follow_goes_on_after_a_restart(monkeypatch, capsys, dev, tmp_path):  # noqa: F811
    file = tmp_path / "fw.elf"
    file.write_bytes(make_elf())
    dev.build = build_id(make_elf())
    steps = [lambda: dev.lines.append("I (2) c: d\n"), lambda: None, lambda: (setattr(dev, "boot", 2), setattr(dev, "lines", ["new\n"]))]

    def sleep(_):
        if not steps:
            raise KeyboardInterrupt
        steps.pop(0)()

    monkeypatch.setattr(cli.time, "sleep", sleep)
    assert run(monkeypatch, capsys, "log", "-d", dev.host, "-f", "--elf", str(file))[1] == "I (1) a: b\nI (2) c: d\nnew\n"
