"""IDs of devices seen before, so that the shell can complete them without a search."""

from __future__ import annotations

import os
import re
import time
from collections.abc import Iterable
from pathlib import Path

ID = re.compile(r"[a-z0-9][a-z0-9-]*")
MAX_AGE = 90 * 86400  # seconds


def folder() -> Path:
    """Has an empty file per device, changed when it was last seen."""
    base = os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache"
    return Path(base) / "espet" / "devices"


def remember(ids: Iterable[str]) -> None:
    try:
        folder().mkdir(parents=True, exist_ok=True)
        for id in ids:
            if ID.fullmatch(id):  # it came from a device, and goes into a path and a shell
                (folder() / id).touch()
    except OSError:
        pass  # not worth failing the request for


def complete(incomplete: str) -> list[str]:
    try:
        oldest = time.time() - MAX_AGE
        return sorted(
            p.name
            for p in folder().iterdir()
            if ID.fullmatch(p.name) and p.name.startswith(incomplete) and p.stat().st_mtime > oldest
        )
    except OSError:
        return []
