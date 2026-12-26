"""Takes a new device from factory-fresh to online."""

from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass

from . import improv, softap
from .device import Device
from .discover import mdns
from .errors import EspetError, NotFound
from .settings import Settings

Status = Callable[[str], None]


@dataclass
class Result:
    id: str
    host: str
    mqtt: bool | None  # None: no broker configured


def _finish(host: str, cfg: Settings, extra: dict, status: Status) -> Result:
    with Device(host) as dev:
        info = dev.wait(lambda i: True, 30)
        if extra:
            status("Sending settings")
            dev.set_config(extra)
        mqtt = None
        if extra.get("mqtt_host"):
            status(f"Waiting for the device to reach the broker at {extra['mqtt_host']}")
            try:
                dev.wait(lambda i: i["mqtt"]["connected"], 40)
                mqtt = True
            except NotFound:
                mqtt = False
    return Result(info["id"], host, mqtt)


def _values(cfg: Settings, extra: dict) -> dict:
    return {**(cfg.mqtt.device_settings() if cfg.mqtt.host else {}), **extra}


def _need_wifi(cfg: Settings) -> None:
    if not cfg.wifi.ssid:
        raise EspetError("no WiFi network given: use --ssid, `espet init`, or ESPET_WIFI_SSID")


def over_usb(port: str, cfg: Settings, extra: dict, status: Status = lambda _: None) -> Result:
    _need_wifi(cfg)
    with improv.Improv(port) as dev:
        status(f"Looking for a device on {port}")
        info = dev.info(timeout=12)  # opening the port may have restarted it
        status(f"Found {info.id}. Connecting it to {cfg.wifi.ssid}")
        host = dev.send_wifi(cfg.wifi.ssid, cfg.wifi.password)
    if not host:
        host = _find(info.id)
    return _finish(host, cfg, _values(cfg, extra), status)


def over_ap(ssid: str, cfg: Settings, extra: dict, ap_password: str = "", status: Status = lambda _: None) -> Result:
    _need_wifi(cfg)
    values = _values(cfg, extra)
    status(f"Joining {ssid}")
    with softap.joined(ssid, ap_password) as address, Device(address) as dev:
        id = dev.wait(lambda i: True, 20)["id"]
        # Settings first: adding the network can end this connection.
        if values:
            dev.set_config(values)
        status(f"Connecting {id} to {cfg.wifi.ssid}")
        try:
            dev.cmd("wifi-add", {"ssid": cfg.wifi.ssid, "password": cfg.wifi.password})
        except NotFound:
            pass  # moved to the new network's channel before it could answer
    status(f"Waiting for {id} on the network")
    return _finish(_find(id), cfg, values, status)


def _find(id: str, seconds: float = 60) -> str:
    for f in mdns(seconds, want=id):
        if f.id == id:
            return f.host
    raise NotFound(f"{id} did not appear on this network. Check the WiFi password, and that this PC is on the same network.")
