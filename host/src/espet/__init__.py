"""Set up, configure and update esp_pet devices.

    from espet import Device, resolve
    Device(resolve("pcb-map").host).cmd("set-brightness", {"value": 40})
"""

from .broker import Broker
from .cable import SerialDevice
from .device import Device
from .discover import Found, find, resolve
from .errors import EspetError, NotFound, Rejected, RolledBack
from .image import Image
from .settings import Mqtt, Settings, Wifi

__all__ = [
    "Broker", "Device", "EspetError", "Found", "Image", "Mqtt", "NotFound", "Rejected",
    "RolledBack", "SerialDevice", "Settings", "Wifi", "find", "resolve",
]  # fmt: skip
