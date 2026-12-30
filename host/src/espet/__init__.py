"""Set up, configure and update esp_pet devices.

    from espet import Device, resolve
    Device(resolve("pcb-map").host).cmd("set-brightness", {"value": 40})
"""

from importlib import import_module
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from .broker import Broker
    from .cable import SerialDevice
    from .device import Device
    from .discover import Found, find, resolve
    from .errors import EspetError, NotFound, Rejected, RolledBack
    from .image import Image
    from .settings import Mqtt, Settings, Wifi

# Loaded when they are first used, as a program that only reads an image needs no network libraries.
_WHERE = {
    "broker": ["Broker"], "cable": ["SerialDevice"], "device": ["Device"], "discover": ["Found", "find", "resolve"],
    "errors": ["EspetError", "NotFound", "Rejected", "RolledBack"], "image": ["Image"], "settings": ["Mqtt", "Settings", "Wifi"],
}  # fmt: skip


def __getattr__(name: str) -> Any:
    for module, names in _WHERE.items():
        if name in names:
            return getattr(import_module(f".{module}", __name__), name)
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


__all__ = [
    "Broker", "Device", "EspetError", "Found", "Image", "Mqtt", "NotFound", "Rejected",
    "RolledBack", "SerialDevice", "Settings", "Wifi", "find", "resolve",
]  # fmt: skip
