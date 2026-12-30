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
        self._sections_cache: list[tuple] | None = None
        self._segments_cache: list[tuple[int, int, int]] | None = None
        self._section_data: dict[str, bytes | None] = {}

    def _table(self, offset_at: int, count_at: int, layout: str) -> list[tuple]:
        (offset,) = struct.unpack_from("<I", self.data, offset_at)
        size, count = struct.unpack_from("<HH", self.data, count_at)
        if not count or not size:
            return []
        return [struct.unpack_from(layout, self.data, offset + i * size) for i in range(count)]

    def _sections(self) -> list[tuple]:
        if self._sections_cache is None:
            self._sections_cache = self._table(32, 46, "<10I")
        return self._sections_cache

    def _segments(self) -> list[tuple[int, int, int]]:
        if self._segments_cache is None:
            self._segments_cache = [
                (offset, start, length)
                for kind, offset, start, _, length, *_ in self._table(28, 42, "<8I")
                if kind == 1  # PT_LOAD
            ]
        return self._segments_cache

    def symbol(self, name: str) -> tuple[int, int] | None:
        """Address and size of a variable."""
        sections = self._sections()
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
        if name in self._section_data:
            return self._section_data[name]
        sections = self._sections()
        shstrndx = struct.unpack_from("<H", self.data, 50)[0]
        result = None
        if shstrndx < len(sections):
            names = sections[shstrndx][4]
            wanted = name.encode() + b"\0"
            for text, _, _, _, offset, size, *_ in sections:
                if self.data.startswith(wanted, names + text):
                    result = self.data[offset : offset + size]
                    break
        self._section_data[name] = result
        return result

    def memory(self, address: int, size: int) -> bytes | None:
        """What was at an address, if the core dump has it."""
        for offset, start, length in self._segments():
            if start <= address and address + size <= start + length:
                at = offset + address - start
                return self.data[at : at + size]
        return None

    def string(self, address: int) -> bytes | None:
        """A constant of the firmware."""
        for offset, start, length in self._segments():
            if start <= address < start + length:
                end = self.data.find(b"\0", offset + address - start, offset + length)
                return self.data[offset + address - start : end] if end >= 0 else None
        return None


def variable(firmware: Elf, dump: Elf, name: str) -> bytes | None:
    """The value of a global variable at the moment of the crash."""
    where = firmware.symbol(name)
    return dump.memory(*where) if where else None
