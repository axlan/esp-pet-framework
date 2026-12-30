"""Talks to one device over its serial console, if built with CONFIG_PET_SERIAL."""

from __future__ import annotations

import itertools
import json
import re
import time
from typing import NoReturn

import serial

from .device import BaseDevice
from .errors import EspetError, NoAnswer, NotFound, Rejected

MARK = b"@pet "
MAX_LINE = 1023


def is_port(name: str) -> bool:
    """Whether a device is given as /dev/ttyUSB0, COM3 or a pyserial URL."""
    return bool(re.match(r"/dev/|COM\d+$|\w+://", name))


class SerialDevice(BaseDevice):
    """The same as Device, but for firmware, the core dump, the log and traces."""

    def __init__(self, port: str, timeout: float = 15, baud: int = 115200):
        self.host, self.timeout = port, timeout
        self._buf = b""
        self._ids = itertools.count(time.time_ns() % 1_000_000_000)
        self._ready = False
        try:
            # Leaves DTR and RTS both on, as the system sets them. Most boards
            # reset when the two differ, which turning them off does for a moment.
            self.serial = serial.serial_for_url(port, baud, timeout=0.05, write_timeout=2, do_not_open=True)
            if hasattr(self.serial, "fd"):
                self.serial.exclusive = True  # or a monitor would take part of the replies
            self.serial.open()
        except (serial.SerialException, OSError, ValueError) as e:
            raise NotFound(f"cannot open {port}: {e}") from e
        self._stay_on_after_close()

    def _stay_on_after_close(self) -> None:
        # Otherwise closing the port, and opening it the next time, resets most boards.
        try:
            import termios

            attrs = termios.tcgetattr(self.serial.fileno())
            attrs[2] &= ~termios.HUPCL
            termios.tcsetattr(self.serial.fileno(), termios.TCSANOW, attrs)
        except (ImportError, OSError, AttributeError, termios.error):
            pass  # Windows, or not a real port

    def close(self) -> None:
        self.serial.close()

    def _replies(self) -> list[dict]:
        self._buf += self.serial.read(4096)
        *lines, self._buf = self._buf.split(b"\n")
        out = []
        for line in lines:
            _, mark, text = line.partition(MARK)  # may follow an unfinished log line
            try:
                reply = json.loads(text) if mark else None
            except ValueError:
                continue
            if isinstance(reply, dict):
                out.append(reply)
        return out

    def _call(self, name: str, args: dict, timeout: float) -> dict:
        id = next(self._ids)
        line = f"{name} {json.dumps({**args, '_id': id}, ensure_ascii=False)}".encode()
        if len(line) > MAX_LINE:
            raise EspetError("too long for the serial connection. Send fewer settings at a time.")
        try:
            # The first line end finishes whatever was left on the device's line.
            self.serial.write(b"\n" + line + b"\n")
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                for r in self._replies():
                    if r.get("_id") != id:
                        continue
                    if r.get("ok"):
                        return r.get("result") or {}
                    raise Rejected(r.get("error", "refused"))
        except (serial.SerialException, OSError) as e:
            raise NoAnswer(f"lost {self.host}: {e}") from e
        raise NoAnswer(f"no answer on {self.host}")

    def _sync(self) -> None:
        """Opening the port may have restarted the device. Waits until it answers,
        with a request that does no harm if it arrives twice."""
        if self._ready:
            return
        for _ in range(12):
            try:
                self._call("info", {}, 1)
                self._ready = True
                return
            except NoAnswer as e:
                if e.__cause__:
                    raise
        raise NotFound(f"no answer on {self.host}. The firmware needs CONFIG_PET_SERIAL=y, and no other program may use the port.")

    def cmd(self, name: str, args: dict | None = None, timeout: float | None = None) -> dict:
        self._sync()
        return self._call(name, args or {}, timeout or self.timeout)

    def info(self, timeout: float | None = None) -> dict:
        return self.cmd("info", timeout=timeout)

    def schema(self) -> dict:
        return self.cmd("schema")

    def config(self) -> dict:
        return self.cmd("config-get")

    def set_config(self, values: dict) -> dict:
        return self.cmd("config-set", values)

    def _network_only(self, *_, **__) -> NoReturn:
        raise EspetError("this needs a network connection to the device, not a serial port")

    coredump = log = trace = push = ota = _network_only
