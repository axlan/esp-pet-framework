"""Reads what matters from an ESP application image."""

from __future__ import annotations

import hashlib
from dataclasses import dataclass
from pathlib import Path

from .errors import EspetError

DESC = 32  # image header (24) + first segment header (8)
CHIPS = {0: "esp32", 2: "esp32s2", 5: "esp32c3", 9: "esp32s3", 12: "esp32c2", 13: "esp32c6", 16: "esp32h2", 18: "esp32p4",
         20: "esp32c61", 23: "esp32c5",
         25: "esp32h21", 28: "esp32h4", 32: "esp32s31"}  # fmt: skip


@dataclass
class Image:
    data: bytes
    project: str
    version: str
    chip: str
    elf_sha256: str
    sha256: str  # the hash appended to the image, which the device checks too

    @classmethod
    def load(cls, path: str | Path) -> Image:
        data = Path(path).read_bytes()
        if len(data) < DESC + 256 or data[0] != 0xE9 or data[DESC : DESC + 4] != b"\x32\x54\xcd\xab":
            raise EspetError(f"{path} is not an ESP application image")
        if data[23] != 1 or hashlib.sha256(data[:-32]).digest() != data[-32:]:
            raise EspetError(f"{path} is damaged: its hash does not match")

        def text(offset: int) -> str:
            return data[DESC + offset : DESC + offset + 32].split(b"\0")[0].decode(errors="replace")

        chip = int.from_bytes(data[12:14], "little")
        return cls(
            data=data,
            version=text(16),
            project=text(48),
            chip=CHIPS.get(chip, f"chip {chip}"),
            elf_sha256=data[DESC + 144 : DESC + 176].hex(),
            sha256=data[-32:].hex(),
        )
