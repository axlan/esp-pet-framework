"""What the command line and the web page have in common."""

from __future__ import annotations

import time
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from contextlib import AbstractContextManager
from typing import Any

from . import builds, discover, settings
from .broker import Broker
from .cable import SerialDevice, is_port
from .device import Device
from .errors import EspetError, NoAnswer, NotFound
from .image import Image

Status = Callable[[str], None]


def connect(name: str) -> Device | SerialDevice:
    if is_port(name):
        return SerialDevice(name)
    return Device(discover.resolve(name).host)


def info(dev: Device | SerialDevice) -> dict:
    """The device's status. Also notes its build, so that the files of that are kept."""
    i = dev.info()
    builds.seen(i)
    return i


def run_command(
    name: str,
    command: str,
    args: dict,
    via: str = "auto",
    status: Status = lambda _: None,
    connect: Callable[[str], AbstractContextManager[Device | SerialDevice]] = connect,
    direct: Callable[[Device | SerialDevice], Any] | None = None,
) -> Any:
    """HTTP first, then MQTT for a device this PC cannot reach directly.

    `direct` is a request that does the same as the command, to use without MQTT."""
    if via != "mqtt":
        try:
            with connect(name) as dev:
                return direct(dev) if direct else dev.cmd(command, args)  # the device converts text to what it needs
        except NoAnswer:
            raise  # it may have run already, so do not send it a second time
        except NotFound:
            if via == "http" or not settings.load().mqtt.host or is_port(name) or discover.looks_like_host(name):
                raise
            status("Not reachable over HTTP, trying MQTT.")
    with Broker(settings.load().mqtt) as b:
        device = discover.pick(discover.on_broker(b), name)
        result = b.cmd(device.id, command, args)
    return result


def measure_tasks(dev: Device | SerialDevice, seconds: float) -> list[dict]:
    """Every task with its CPU use, the busiest first."""
    a = dev.cmd("tasks")
    if "total" not in a:
        raise EspetError("the firmware needs CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y")
    time.sleep(seconds)
    b = dev.cmd("tasks")
    span = (b["total"] - a["total"]) % 2**32 or 1  # 32-bit microseconds
    start = {t["name"]: t["runtime"] for t in a["tasks"]}
    out = [
        {**t, "cpu_percent": round(100 * ((t["runtime"] - start.get(t["name"], 0)) % 2**32) / span, 2)}
        for t in b["tasks"]
    ]
    return sorted(out, key=lambda t: -t["cpu_percent"])


def update_all(image: Image, force: bool = False, status: Status = lambda _: None, confirm: bool = True) -> list[dict]:
    """Installs an image on every device of its project."""
    targets = [d for d in discover.mdns(3) if d.project == image.project]
    if not targets:
        raise NotFound(f"no {image.project} devices found")

    def one(d: discover.Found) -> dict:
        try:
            with Device(d.host) as dev:
                i = dev.ota(image, force, status=lambda t: status(f"{d.id}: {t}"), confirm=confirm)
            return {"ok": True, "id": d.id, "version": i["version"], "confirmed": i["ota"]["confirmed"]}
        except EspetError as e:
            return {"ok": False, "id": d.id, "error": str(e), "code": e.exit_code}

    status(f"Installing {image.version} on {', '.join(d.id for d in targets)}")
    with ThreadPoolExecutor(4) as pool:
        return list(pool.map(one, targets))
