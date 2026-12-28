"""Reads what is needed from 32-bit ELF files: symbols of firmware, and memory from core dumps."""

from __future__ import annotations

import struct

from .errors import EspetError


class Elf:
    def __init__(self, data: bytes):
        # A core dump starts with a small header of ESP-IDF's.
        start = data.find(b"\x7fELF\x01\x01", 0, 256)
        if start < 0:
            raise EspetError("not a 32-bit ELF file")
        self.data = data[start:]

    def _table(self, offset_at: int, count_at: int, layout: str) -> list[tuple]:
        (offset,) = struct.unpack_from("<I", self.data, offset_at)
        size, count = struct.unpack_from("<HH", self.data, count_at)
        return [struct.unpack_from(layout, self.data, offset + i * size) for i in range(count)]

    def symbol(self, name: str) -> tuple[int, int] | None:
        """Address and size of a variable."""
        sections = self._table(32, 46, "<10I")
        for _, kind, _, _, offset, size, link, _, _, _ in sections:
            if kind != 2:  # SHT_SYMTAB
                continue
            strings = sections[link][4]
            wanted = name.encode() + b"\0"
            for at in range(offset, offset + size, 16):
                text, address, length = struct.unpack_from("<III", self.data, at)
                if self.data.startswith(wanted, strings + text):
                    return address, length
        return None

    def section(self, name: str) -> bytes | None:
        sections = self._table(32, 46, "<10I")
        names = sections[struct.unpack_from("<H", self.data, 50)[0]][4]
        for text, _, _, _, offset, size, *_ in sections:
            if self.data.startswith(name.encode() + b"\0", names + text):
                return self.data[offset : offset + size]
        return None

    def memory(self, address: int, size: int) -> bytes | None:
        """What was at an address, if the core dump has it."""
        for kind, offset, start, _, length, *_ in self._table(28, 42, "<8I"):
            if kind == 1 and start <= address and address + size <= start + length:  # PT_LOAD
                at = offset + address - start
                return self.data[at : at + size]
        return None

    def string(self, address: int) -> bytes | None:
        """A constant of the firmware."""
        for kind, offset, start, _, length, *_ in self._table(28, 42, "<8I"):
            if kind == 1 and start <= address < start + length:
                end = self.data.find(b"\0", offset + address - start, offset + length)
                return self.data[offset + address - start : end] if end >= 0 else None
        return None


def variable(firmware: Elf, dump: Elf, name: str) -> bytes | None:
    """The value of a global variable at the moment of the crash."""
    where = firmware.symbol(name)
    return dump.memory(*where) if where else None
