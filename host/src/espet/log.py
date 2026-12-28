"""The device's last log lines, as kept by pet_log.c."""

from __future__ import annotations

import struct

from .elf import Elf, variable
from .errors import EspetError


def from_dump(firmware: bytes, dump: bytes) -> str:
    """What was logged before a crash."""
    data = variable(Elf(firmware), Elf(dump), "pet_log_text")
    if not data:
        raise EspetError("this firmware keeps no log. It needs CONFIG_PET_LOG=y")
    # See text_ring.h. Where the next line was already being written, the oldest is gone.
    begun, done = struct.unpack_from("<II", data)
    text = data[8:]
    size = len(text)
    old = (text[done % size :] + text[: done % size])[max(size - done, begun - done) :]
    if begun > size:
        old = old.partition(b"\n")[2]
    return old.decode(errors="replace")
