"""Finds devices by every available route and merges the results."""

from __future__ import annotations

import ipaddress
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass

from zeroconf import ServiceBrowser, Zeroconf

from . import improv, softap
from .broker import Broker
from .errors import EspetError, NotFound
from .settings import Settings

SERVICE = "_esp-pet._tcp.local."


@dataclass
class Found:
    id: str
    project: str = ""
    version: str = ""
    state: str = ""
    host: str = ""
    mqtt: bool | None = None  # None: never seen on the broker
    port: str = ""
    setup_ap: bool = False

    @property
    def needs_setup(self) -> bool:
        return not self.host and bool(self.port or self.setup_ap)

    def as_dict(self) -> dict:
        return asdict(self)


def mdns(seconds: float = 3, want: str | None = None) -> list[Found]:
    """Stops early once the device with ID `want` is found."""
    found: dict[str, Found] = {}

    class Listener:
        def add_service(self, zc: Zeroconf, kind: str, name: str) -> None:
            info = zc.get_service_info(kind, name, timeout=2000)
            if not info:
                return
            p = {k.decode(): (v or b"").decode(errors="replace") for k, v in info.properties.items()}
            hosts = [a for a in info.parsed_addresses() if ":" not in a]
            if "id" in p and hosts:
                found[p["id"]] = Found(p["id"], p.get("project", ""), p.get("version", ""), p.get("state", ""), hosts[0])

        update_service = add_service

        def remove_service(self, *_) -> None:
            pass

    zc = Zeroconf()
    try:
        ServiceBrowser(zc, SERVICE, Listener())
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline and want not in found:
            time.sleep(0.05)
    finally:
        zc.close()
    return list(found.values())


def _usb(port: str) -> Found | None:
    try:
        with improv.Improv(port) as dev:
            i = dev.info(timeout=3.5)  # enough for a device that this restarted
        return Found(i.id or port, i.project, i.version, "setup", port=port)
    except EspetError:
        return None


def usb(ports: list[str] | None = None) -> list[Found]:
    ports = improv.usb_ports() if ports is None else ports
    if not ports:
        return []
    with ThreadPoolExecutor(len(ports)) as pool:
        return [f for f in pool.map(_usb, ports) if f]


def access_points() -> list[Found]:
    return [Found(s, project=s[:-7], state="setup", setup_ap=True) for s in softap.scan()]


def over_mqtt(cfg: Settings, seconds: float = 1.5) -> list[Found]:
    if not cfg.mqtt.host:
        return []
    with Broker(cfg.mqtt) as b:
        seen = b.collect(seconds)
    return [
        Found(
            id,
            d["info"].get("project", ""),
            d["info"].get("version", ""),
            d["info"].get("state", "") if d["online"] else "offline",
            mqtt=d["online"],
        )
        for id, d in seen.items()
    ]


def merge(groups: list[list[Found]]) -> list[Found]:
    """Earlier groups are more trustworthy, and win where they have a value."""
    out: dict[str, Found] = {}
    for f in (f for g in groups for f in g):
        have = out.setdefault(f.id, f)
        if have is f:
            continue
        for key, value in f.as_dict().items():
            if getattr(have, key) in ("", None, False) and value not in ("", None):
                setattr(have, key, value)
    return sorted(out.values(), key=lambda f: f.id)


def find(cfg: Settings, seconds: float = 3, use_usb: bool = True) -> tuple[list[Found], list[str]]:
    """Returns the devices and the problems met on the way."""
    routes = {"mDNS": lambda: mdns(seconds), "MQTT": lambda: over_mqtt(cfg), "WiFi scan": access_points}
    if use_usb:
        routes["USB"] = usb
    groups, problems = [], []
    with ThreadPoolExecutor(len(routes)) as pool:
        jobs = {name: pool.submit(fn) for name, fn in routes.items()}
        for name, job in jobs.items():
            try:
                groups.append(job.result())
            except (EspetError, OSError) as e:
                problems.append(f"{name}: {e}")
    return merge(groups), problems


def looks_like_host(name: str) -> bool:
    try:
        ipaddress.ip_address(name)
        return True
    except ValueError:
        return "." in name or ":" in name


def pick(devices: list[Found], name: str) -> Found:
    """By full ID, or by any unique part of it."""
    exact = [d for d in devices if d.id == name]
    matches = exact or [d for d in devices if name in d.id]
    if not matches:
        raise NotFound(f"no device matches '{name}'")
    if len(matches) > 1:
        raise EspetError(f"'{name}' matches several devices: {', '.join(d.id for d in matches)}")
    return matches[0]


def resolve(name: str) -> Found:
    """Finds the network address of a device given as address, ID or part of it."""
    if looks_like_host(name):
        return Found(id="", host=name)
    return pick(mdns(3, want=name), name)
