"""Setup access points, through NetworkManager."""

from __future__ import annotations

import re
import shutil
import subprocess
from collections.abc import Iterator
from contextlib import contextmanager

from .errors import EspetError, NotFound

SSID = re.compile(r"^[a-z0-9][a-z0-9-]{0,23}-[0-9a-f]{6}$")
ADDRESS = "192.168.4.1"


def available() -> bool:
    return shutil.which("nmcli") is not None


def _nmcli(*args: str, timeout: float = 45) -> str:
    try:
        r = subprocess.run(["nmcli", *args], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired as e:
        raise EspetError("nmcli timed out") from e
    if r.returncode:
        raise EspetError(f"nmcli: {r.stderr.strip() or r.stdout.strip()}")
    return r.stdout


def _fields(line: str) -> list[str]:
    """Splits nmcli -t output, where : inside a value is escaped."""
    return [re.sub(r"\\(.)", r"\1", f) for f in re.split(r"(?<!\\):", line)]


def scan() -> list[str]:
    if not available():
        return []
    out = _nmcli("-t", "-f", "SSID", "dev", "wifi", "list", "--rescan", "yes")
    found = sorted({s for line in out.splitlines() if SSID.match(s := _fields(line)[0])})
    # Without permission to scan, nmcli lists old results and reports no error.
    if not found and not _may_scan():
        raise EspetError("NetworkManager does not let this session search for WiFi networks. Run this from the desktop, or as root.")
    return found


def _may_scan() -> bool:
    for line in _nmcli("-t", "-f", "PERMISSION,VALUE", "general", "permissions").splitlines():
        name, value = _fields(line)
        if name == "org.freedesktop.NetworkManager.wifi.scan":
            return value == "yes"
    return True


def _active_wifi() -> str | None:
    for line in _nmcli("-t", "-f", "TYPE,UUID", "con", "show", "--active").splitlines():
        kind, uuid = _fields(line)
        if kind == "802-11-wireless":
            return uuid
    return None


def _profiles(ssid: str) -> set[str]:
    """Saved connections that NetworkManager would name after this network. It adds a number if the name is taken."""
    found = (_fields(line) for line in _nmcli("-t", "-f", "UUID,NAME", "con", "show").splitlines())
    return {uuid for uuid, name in found if re.fullmatch(re.escape(ssid) + r"( \d+)?", name)}


@contextmanager
def joined(ssid: str, password: str = "") -> Iterator[str]:
    """Joins a setup access point, and returns to the previous network after."""
    if not available():
        raise NotFound("this needs nmcli (NetworkManager)")
    previous, there = _active_wifi(), _profiles(ssid)
    try:
        _nmcli("dev", "wifi", "connect", ssid, *(["password", password] if password else []))
        yield ADDRESS
    finally:
        for args in _undo(ssid, there, previous):
            try:
                _nmcli(*args)
            except EspetError:
                pass


def _undo(ssid: str, there: set[str], previous: str | None) -> list[list[str]]:
    try:
        new = _profiles(ssid) - there  # not one that the user had saved
    except EspetError:
        new = set()
    return [["con", "delete", "uuid", uuid] for uuid in new] + ([["con", "up", "uuid", previous]] if previous else [])
