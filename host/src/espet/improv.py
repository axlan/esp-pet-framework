"""Improv WiFi over serial: https://www.improv-wifi.com/serial/"""

from __future__ import annotations

import time
from dataclasses import dataclass

import serial
from serial.tools import list_ports

from .errors import EspetError, NotFound

HEADER = b"IMPROV"
VERSION = 1
STATE, ERROR, RPC, RESULT = 1, 2, 3, 4
CMD_WIFI, CMD_STATE, CMD_INFO = 1, 2, 3
ERRORS = {1: "malformed request", 2: "unknown request", 3: "could not connect to the network", 5: "bad host name", 255: "unknown error"}


def encode(kind: int, data: bytes) -> bytes:
    body = HEADER + bytes([VERSION, kind, len(data)]) + data
    return body + bytes([sum(body) & 0xFF]) + b"\n"


def encode_rpc(command: int, data: bytes = b"") -> bytes:
    return encode(RPC, bytes([command, len(data)]) + data)


def encode_strings(*items: str) -> bytes:
    return b"".join(bytes([len(b)]) + b for b in (i.encode() for i in items))


def decode_strings(data: bytes) -> list[str]:
    out, i = [], 0
    while i < len(data):
        n = data[i]
        out.append(data[i + 1 : i + 1 + n].decode(errors="replace"))
        i += 1 + n
    return out


class Parser:
    """Picks Improv packets out of a stream that also carries log text."""

    def __init__(self) -> None:
        self.buf = b""

    def feed(self, data: bytes) -> list[tuple[int, bytes]]:
        self.buf += data
        packets = []
        while True:
            start = self.buf.find(HEADER)
            if start < 0:
                self.buf = self.buf[-(len(HEADER) - 1) :]
                return packets
            self.buf = self.buf[start:]
            if len(self.buf) > 6 and self.buf[6] != VERSION:
                self.buf = self.buf[1:]  # the word in some log text
                continue
            if len(self.buf) < 9 or len(self.buf) < 10 + self.buf[8]:
                return packets
            end = 9 + self.buf[8]
            if sum(self.buf[:end]) & 0xFF == self.buf[end]:
                packets.append((self.buf[7], self.buf[9:end]))
                self.buf = self.buf[end + 1 :]
            else:
                self.buf = self.buf[1:]


@dataclass
class DeviceInfo:
    project: str
    version: str
    chip: str
    id: str


class Improv:
    def __init__(self, port: str, baud: int = 115200):
        self.port = port
        try:
            self.serial = serial.Serial(baudrate=baud, timeout=0.1, write_timeout=2)
            self.serial.port = port
            # On most boards these lines drive reset, so leave them released.
            self.serial.dtr = False
            self.serial.rts = False
            self.serial.open()
        except (serial.SerialException, OSError) as e:
            raise NotFound(f"cannot open {port}: {e}") from e
        self.parser = Parser()

    def close(self) -> None:
        self.serial.close()

    def __enter__(self) -> Improv:
        return self

    def __exit__(self, *_) -> None:
        self.close()

    def _call(self, command: int, data: bytes, timeout: float, resend: float | None) -> list[str]:
        """Sends a request and waits for its result. `resend` repeats it, for a
        device that is still booting."""
        deadline = time.monotonic() + timeout
        next_send = 0.0
        while (now := time.monotonic()) < deadline:
            try:
                if now >= next_send:
                    self.serial.write(encode_rpc(command, data))
                    next_send = now + resend if resend else deadline
                chunk = self.serial.read(256)
            except (serial.SerialException, OSError) as e:
                raise NotFound(f"lost {self.port}: {e}") from e
            for kind, payload in self.parser.feed(chunk):
                if kind == ERROR and payload and payload[0]:
                    raise EspetError(f"{self.port}: {ERRORS.get(payload[0], 'error')}")
                if kind == RESULT and len(payload) >= 2 and payload[0] == command:
                    return decode_strings(payload[2 : 2 + payload[1]])
        raise NotFound(f"no answer on {self.port}. The device may not be in setup mode.")

    def info(self, timeout: float = 6) -> DeviceInfo:
        items = self._call(CMD_INFO, b"", timeout, resend=1.0)
        return DeviceInfo(*(items + [""] * 4)[:4])

    def send_wifi(self, ssid: str, password: str, timeout: float = 60) -> str:
        """Returns the device's address, taken from the URL it reports."""
        items = self._call(CMD_WIFI, encode_strings(ssid, password), timeout, resend=None)
        url = items[0] if items else ""
        return url.split("//", 1)[-1].split("/", 1)[0]


def usb_ports() -> list[str]:
    return sorted(p.device for p in list_ports.comports() if p.vid is not None)
