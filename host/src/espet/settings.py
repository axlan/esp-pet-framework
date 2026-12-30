"""WiFi and broker defaults: config file, overridden by the environment."""

from __future__ import annotations

import os
import tomllib
import uuid
from dataclasses import dataclass, field, fields
from pathlib import Path


@dataclass
class Wifi:
    ssid: str = ""
    password: str = field(default="", repr=False)


@dataclass
class Mqtt:
    host: str = ""
    port: int = 0
    tls: bool = False
    user: str = ""
    password: str = field(default="", repr=False)

    @property
    def real_port(self) -> int:
        return self.port or (8883 if self.tls else 1883)

    def device_settings(self) -> dict:
        """The same broker, as settings of a device."""
        return {
            "mqtt_host": self.host,
            "mqtt_port": self.port,
            "mqtt_tls": self.tls,
            "mqtt_user": self.user,
            "mqtt_pass": self.password,
        }


@dataclass
class Settings:
    wifi: Wifi = field(default_factory=Wifi)
    mqtt: Mqtt = field(default_factory=Mqtt)


ENV = {
    "ESPET_WIFI_SSID": ("wifi", "ssid"),
    "ESPET_WIFI_PASSWORD": ("wifi", "password"),
    "MQTT_HOSTNAME": ("mqtt", "host"),
    "MQTT_PORT": ("mqtt", "port"),
    "MQTT_USE_TLS": ("mqtt", "tls"),
    "MQTT_USERNAME": ("mqtt", "user"),
    "MQTT_PASSWORD": ("mqtt", "password"),
}


def path() -> Path:
    if p := os.environ.get("ESPET_CONFIG"):
        return Path(p)
    base = os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config"
    return Path(base) / "espet" / "config.toml"


def overridden() -> list[str]:
    """Environment variables that take the place of saved values."""
    return [var for var in ENV if var in os.environ]


def load(use_env: bool = True) -> Settings:
    s = Settings()
    if path().exists():
        data = tomllib.loads(path().read_text())
        for name in ("wifi", "mqtt"):
            section = getattr(s, name)
            for f in fields(section):
                if f.name in data.get(name, {}):
                    setattr(section, f.name, data[name][f.name])
    if use_env:
        for var, (name, key) in ENV.items():
            if (value := os.environ.get(var)) is not None:
                if key == "port":
                    value = int(value or 0)
                elif key == "tls":
                    value = value.lower() in ("1", "true", "yes", "on")
                setattr(getattr(s, name), key, value)
    return s


def _toml(v) -> str:
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    out = "".join(f"\\u{ord(c):04x}" if ord(c) < 32 or ord(c) == 127 else c for c in v.replace("\\", "\\\\").replace('"', '\\"'))
    return f'"{out}"'


def save(s: Settings) -> Path:
    lines = []
    for name in ("wifi", "mqtt"):
        section = getattr(s, name)
        lines.append(f"[{name}]")
        lines += [f"{f.name} = {_toml(getattr(section, f.name))}" for f in fields(section)]
        lines.append("")
    p = path()
    p.parent.mkdir(parents=True, exist_ok=True)
    # Holds passwords, so it is never readable by others, not even briefly.
    tmp = p.parent / f".{p.name}.{uuid.uuid4().hex}.tmp"
    try:
        with os.fdopen(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w") as f:
            f.write("\n".join(lines))
        tmp.replace(p)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise
    return p
