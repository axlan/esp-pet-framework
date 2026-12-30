"""Finishes log lines, which a device keeps as a format string's address and raw arguments."""

from __future__ import annotations

import re
import struct

from .elf import Elf

CUT, FLASH = 254, 255  # see log_args.h
SPEC = re.compile(r"%(?:%|([-+ #0]*)(\*|\d*)(?:\.(\*|\d*))?(hh|h|ll|l|j|z|t)?([cdiuxXopfFeEgGs]))")
BITS = {"hh": 8, "h": 16, "ll": 64, "j": 64}
COLOR = re.compile(r"\033\[[0-9;]*m")
MISSING = "…"


class _Args:
    def __init__(self, data: bytes, firmware: Elf):
        self.data, self.firmware = data, firmware

    def take(self, size: int) -> bytes:
        if len(self.data) < size:
            self.data = b""
            raise IndexError
        out, self.data = self.data[:size], self.data[size:]
        return out

    def number(self, layout: str) -> int | float:
        return struct.unpack("<" + layout, self.take(struct.calcsize("<" + layout)))[0]

    def text(self) -> tuple[bytes, bool]:
        """And whether it is whole."""
        size = self.take(1)[0]
        if size == FLASH:
            address = self.number("I")
            found = self.firmware.string(address)
            return (b"<%#x>" % address if found is None else found), True
        if size == CUT:
            return self.take(len(self.data)), False
        return self.take(size), True


def _one(m: re.Match, args: _Args) -> str:
    flags, width, precision, size, kind = m.groups()
    if kind is None:
        return "%"
    try:
        if width == "*":
            w = args.number("i")
            flags, width = flags + "-" * (w < 0), str(abs(w))
        if precision == "*":
            p = args.number("i")
            precision = str(p) if p >= 0 else None
        limit = "" if precision is None else f".{precision or 0}"
        if kind == "s":
            text, whole = args.text()
            if precision is not None:
                text = text[: int(precision or 0)]
            out = f"%{flags}{width}s" % text.decode(errors="replace")
            return out if whole else out + MISSING
        if kind in "fFeEgG":
            return f"%{flags}{width}{limit}{kind}" % args.number("d")
        bits = BITS.get(size, 32)
        value = int(args.number("Q" if bits == 64 else "I")) & (1 << bits) - 1
    except IndexError:
        return MISSING  # there was no room for it
    if kind == "c":
        return f"%{flags}{width}s" % chr(value & 0xFF)
    if kind == "p":
        return f"%{flags}{width}s" % f"{value:#x}"
    if kind in "di" and value >> bits - 1:
        value -= 1 << bits
    if not value:
        flags = flags.replace("#", "")  # C writes 0, and Python 0x0
    return f"%{flags}{width}{limit}{kind}" % value


def finish(payload: bytes, firmware: Elf | None) -> str:
    """The text of a line, or of a part of one, from the payload of its record. Without
    the ELF file, what there is of a line that needs it."""
    address = int.from_bytes(payload[:4], "little")
    if not address:
        return COLOR.sub("", payload[4:].decode(errors="replace"))
    if not firmware:
        return f"<{address:#x}> {payload[4:].hex(' ')}".rstrip() + "\n"
    form = firmware.string(address)
    if form is None:
        return f"<no text at {address:#x} in the ELF file>\n"
    args = _Args(payload[4:], firmware)
    return COLOR.sub("", SPEC.sub(lambda m: _one(m, args), form.decode(errors="replace")))
