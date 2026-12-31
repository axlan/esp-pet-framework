"""Takes a new device from factory-fresh to online."""

from __future__ import annotations

from dataclasses import dataclass

from . import builds, known, ops, softap
from .cable import SerialDevice
from .device import Device
from .discover import mdns
from .errors import EspetError, NotFound
from .ops import Status
from .settings import Settings


@dataclass
class Result:
    id: str
    host: str
    mqtt: bool | None  # None: no broker configured


def _wait_mqtt(dev: Device | SerialDevice, extra: dict, status: Status) -> bool | None:
    if not extra.get("mqtt_host"):
        return None
    status(f"Waiting for the device to reach the broker at {extra['mqtt_host']}")
    try:
        dev.wait(lambda i: i["mqtt"]["connected"], 40)
        return True
    except NotFound:
        return False


def _values(cfg: Settings, extra: dict, info: dict) -> dict:
    if "mqtt" not in info:
        return extra  # built with CONFIG_PET_MQTT=n
    return {**(cfg.mqtt.device_settings() if cfg.mqtt.host else {}), **extra}


def _need_wifi(cfg: Settings) -> None:
    if not cfg.wifi.ssid:
        raise EspetError("no WiFi network given: use --ssid, `espet init`, or ESPET_WIFI_SSID")


def over_cable(port: str, cfg: Settings, extra: dict, status: Status = lambda _: None) -> Result:
    _need_wifi(cfg)
    status(f"Looking for a device on {port}")
    with SerialDevice(port) as dev:
        info = ops.info(dev)
        id, values = info["id"], _values(cfg, extra, info)
        if values:
            dev.set_config(values)
        status(f"Connecting {id} to {cfg.wifi.ssid}")
        dev.cmd("wifi-add", {"ssid": cfg.wifi.ssid, "password": cfg.wifi.password})
        try:
            info = dev.wait(lambda i: i["wifi"]["connected"], 60)
        except NotFound:
            raise EspetError(f"{id} could not connect to {cfg.wifi.ssid}. Check the name and password.") from None
        known.remember([id])
        return Result(id, info["wifi"]["ip"], _wait_mqtt(dev, values, status))


def over_ap(ssid: str, cfg: Settings, extra: dict, ap_password: str = "", status: Status = lambda _: None) -> Result:
    _need_wifi(cfg)
    status(f"Joining {ssid}")
    with softap.joined(ssid, ap_password) as address, Device(address) as dev:
        info = dev.wait(lambda i: True, 20)
        builds.seen(info)
        id, values = info["id"], _values(cfg, extra, info)
        # Settings first: adding the network can end this connection.
        if values:
            dev.set_config(values)
        status(f"Connecting {id} to {cfg.wifi.ssid}")
        try:
            dev.cmd("wifi-add", {"ssid": cfg.wifi.ssid, "password": cfg.wifi.password})
        except NotFound:
            pass  # moved to the new network's channel before it could answer
    status(f"Waiting for {id} on the network")
    host = _find(id)
    with Device(host) as dev:
        dev.wait(lambda i: True, 30)
        return Result(id, host, _wait_mqtt(dev, values, status))


def _find(id: str, seconds: float = 60) -> str:
    for f in mdns(seconds, want=id):
        if f.id == id:
            return f.host
    raise NotFound(f"{id} did not appear on this network. Check the WiFi password, and that this PC is on the same network.")
