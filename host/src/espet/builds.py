"""ELF files of installed firmware, kept so that a later crash can be explained."""

from __future__ import annotations

import hashlib
import os
import re
import shutil
from pathlib import Path

from .errors import EspetError
from .image import Image

KEEP = 30  # per project, besides those in use. They are about 10 MB each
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
    used = in_use()
    rest = [p for p in group.glob("*.elf") if p.stem not in used]
    for old in sorted(rest, key=lambda p: p.stat().st_mtime, reverse=True)[KEEP:]:
        old.unlink()
    return kept


def seen(info: dict) -> None:
    """Notes which build a device runs, so that its ELF file is kept. The one before
    that too, as the device may go back to it, or have a crash of it saved. Archives
    the file if it is in the current folder's project."""
    id, build = str(info.get("id")), str(info.get("build_id"))
    if not re.fullmatch(r"[a-z0-9-]+", id) or not re.fullmatch(r"[0-9a-f]{%d}" % ID_LENGTH, build):
        return  # it came from a device, and goes into a path
    note = folder() / "devices" / id
    try:
        known = note.read_text(errors="replace").split() if note.exists() else []
        if known[:1] != [build]:
            note.parent.mkdir(parents=True, exist_ok=True)
            tmp = note.with_suffix(".tmp")
            tmp.write_text("\n".join([build, *known[:1]]) + "\n")
            tmp.replace(note)
        find(build)
    except OSError:
        pass  # not worth failing the request for


def in_use() -> set[str]:
    return {b for note in (folder() / "devices").glob("*") for b in note.read_text(errors="replace").split()}


def find(build_id: str) -> Path | None:
    """The ELF file of a build, by its ID or the start of it."""
    if len(build_id) < 8 or not all(c in "0123456789abcdef" for c in build_id):
        return None  # it came from a device, and goes into a pattern
    found = list(folder().glob(f"*/{build_id[:ID_LENGTH]}*.elf"))
    return found[0] if len({p.name for p in found}) == 1 else _just_built(build_id)


def _just_built(build_id: str) -> Path | None:
    """Looks where ESP-IDF and PlatformIO put a build of the project in the current
    folder, for firmware that was flashed over a cable. Archives what it finds."""
    for path in [*Path().glob("build/*.bin"), *Path().glob(".pio/build/*/firmware.bin")]:
        try:
            image = Image.load(path)
            if image.elf_sha256.startswith(build_id):
                return archive(path, image)
        except (EspetError, OSError):
            continue  # not an application, or being built right now
    return None


def matches(elf: Path, build_id: str) -> bool:
    return digest(elf).startswith(build_id)
