"""ELF files of installed firmware, kept so that a later crash can be explained."""

from __future__ import annotations

import hashlib
import os
import shutil
from pathlib import Path

from .image import Image

KEEP = 30  # per project. They are about 10 MB each
ID_LENGTH = 16  # hex digits, as devices report it


def folder() -> Path:
    if p := os.environ.get("ESPET_BUILDS"):
        return Path(p)
    base = os.environ.get("XDG_DATA_HOME") or Path.home() / ".local" / "share"
    return Path(base) / "espet" / "builds"


def digest(elf: Path) -> str:
    return hashlib.sha256(elf.read_bytes()).hexdigest()


def archive(image_path: Path, image: Image) -> Path | None:
    """Keeps the ELF file next to an image. None if there is none that belongs to it."""
    elf = image_path.with_suffix(".elf")
    if not elf.is_file() or digest(elf) != image.elf_sha256:
        return None
    return keep(elf, image.elf_sha256, image.project)


def keep(elf: Path, sha256: str, project: str) -> Path:
    group = folder() / project
    kept = group / f"{sha256[:ID_LENGTH]}.elf"
    group.mkdir(parents=True, exist_ok=True)
    if not kept.exists():
        tmp = kept.with_suffix(".tmp")
        shutil.copyfile(elf, tmp)
        tmp.replace(kept)
    os.utime(kept)  # so that the ones installed last survive
    for old in sorted(group.glob("*.elf"), key=lambda p: p.stat().st_mtime, reverse=True)[KEEP:]:
        old.unlink()
    return kept


def find(build_id: str) -> Path | None:
    """The ELF file of a build, by its ID or the start of it."""
    if len(build_id) < 8 or not all(c in "0123456789abcdef" for c in build_id):
        return None  # it came from a device, and goes into a pattern
    found = list(folder().glob(f"*/{build_id[:ID_LENGTH]}*.elf"))
    return found[0] if len({p.name for p in found}) == 1 else None


def matches(elf: Path, build_id: str) -> bool:
    return digest(elf).startswith(build_id)
