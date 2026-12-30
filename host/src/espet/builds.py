"""Installed firmware, kept on this PC: the ELF file, so that a later crash can be
explained, and the image, so that an update can keep what is the same in the new one."""

from __future__ import annotations

import hashlib
import os
import re
import uuid
from pathlib import Path

from .errors import EspetError
from .image import Image

KEEP = 30  # per project, besides those in use. They are about 11 MB each
ID_LENGTH = 16  # hex digits, as devices report it


def folder() -> Path:
    if p := os.environ.get("ESPET_BUILDS"):
        return Path(p)
    base = os.environ.get("XDG_DATA_HOME") or Path.home() / ".local" / "share"
    return Path(base) / "espet" / "builds"


def digest(elf: Path) -> str:
    return hashlib.sha256(elf.read_bytes()).hexdigest()


def archive(image_path: Path, image: Image) -> Path | None:
    """Keeps an image and the ELF file next to it. None if there is no ELF file that belongs to it."""
    elf = image_path.with_suffix(".elf")
    found = elf.is_file() and digest(elf) == image.elf_sha256
    kept = keep(elf, image.elf_sha256, image.project) if found else None
    _store(image.data, image.elf_sha256, image.project, ".bin")
    return kept


def keep(elf: Path, sha256: str, project: str) -> Path:
    return _store(elf.read_bytes(), sha256, project, ".elf")


def _store(data: bytes, sha256: str, project: str, suffix: str) -> Path:
    group = folder() / project
    kept = group / f"{sha256[:ID_LENGTH]}{suffix}"
    group.mkdir(parents=True, exist_ok=True)
    # The same code can be built into another image, so the last one replaces it.
    if not kept.exists() or (suffix == ".bin" and kept.read_bytes() != data):
        tmp = group / f".{kept.name}.{uuid.uuid4().hex}.tmp"
        try:
            tmp.write_bytes(data)
            tmp.replace(kept)
        except BaseException:
            tmp.unlink(missing_ok=True)
            raise
    os.utime(kept)  # so that the ones installed last survive
    used = in_use()
    ages: dict[str, float] = {}
    for p in [*group.glob("*.elf"), *group.glob("*.bin")]:
        if p.stem not in used:
            try:
                ages[p.stem] = max(ages.get(p.stem, 0), p.stat().st_mtime)
            except FileNotFoundError:
                pass  # removed concurrently by another thread
    for old in sorted(ages, key=ages.__getitem__, reverse=True)[KEEP:]:
        for s in (".elf", ".bin"):
            (group / f"{old}{s}").unlink(missing_ok=True)
    return kept


def seen(info: dict) -> None:
    """Notes which build a device runs, so that its files are kept. The one before
    that too, as the device may go back to it, or have a crash of it saved. Archives
    them if they are in the current folder's project."""
    id, build = str(info.get("id")), str(info.get("build_id"))
    if not re.fullmatch(r"[a-z0-9-]+", id) or not re.fullmatch(r"[0-9a-f]{%d}" % ID_LENGTH, build):
        return  # it came from a device, and goes into a path
    note = folder() / "devices" / id
    try:
        known = note.read_text(errors="replace").split() if note.exists() else []
        if known[:1] != [build]:
            note.parent.mkdir(parents=True, exist_ok=True)
            tmp = note.parent / f".{note.name}.{uuid.uuid4().hex}.tmp"
            try:
                tmp.write_text("\n".join([build, *known[:1]]) + "\n")
                tmp.replace(note)
            except BaseException:
                tmp.unlink(missing_ok=True)
                raise
        find(build)
    except OSError:
        pass  # not worth failing the request for


def in_use() -> set[str]:
    used: set[str] = set()
    for note in (folder() / "devices").glob("*"):
        if note.name.startswith("."):
            continue
        try:
            used.update(note.read_text(errors="replace").split())
        except OSError:
            pass
    return used


def find(build_id: str) -> Path | None:
    """The ELF file of a build, by its ID or the start of it."""
    return _find(build_id, ".elf")


def find_image(build_id: str) -> Image | None:
    path = _find(build_id, ".bin")
    try:
        image = Image.load(path) if path else None
    except (EspetError, OSError):
        return None  # damaged
    return image if image and image.elf_sha256.startswith(build_id) else None


def _find(build_id: str, suffix: str) -> Path | None:
    if len(build_id) < 8 or not all(c in "0123456789abcdef" for c in build_id):
        return None  # it came from a device, and goes into a pattern
    for _ in range(2):
        found = list(folder().glob(f"*/{build_id[:ID_LENGTH]}*{suffix}"))
        if len({p.name for p in found}) == 1:
            return found[0]
        if not _just_built(build_id):
            return None
    return None


def _just_built(build_id: str) -> bool:
    """Looks where ESP-IDF and PlatformIO put a build of the project in the current
    folder, for firmware that was flashed over a cable. Archives what it finds."""
    for path in [*Path().glob("build/*.bin"), *Path().glob(".pio/build/*/firmware.bin")]:
        try:
            image = Image.load(path)
            if image.elf_sha256.startswith(build_id):
                archive(path, image)
                return True
        except (EspetError, OSError):
            continue  # not an application, or being built right now
    return False


def matches(elf: Path, build_id: str) -> bool:
    return digest(elf).startswith(build_id)
