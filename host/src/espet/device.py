"""Talks to one device over HTTP."""

from __future__ import annotations

import socket
import time
from collections.abc import Callable, Iterator

import httpx

from .errors import EspetError, NoAnswer, NotFound, Rejected, RolledBack
from .image import Image


class Device:
    def __init__(self, host: str, timeout: float = 10):
        self.host = host
        # A small send buffer, or the system would swallow a whole image at once
        # and upload progress would mean nothing.
        transport = httpx.HTTPTransport(socket_options=[(socket.SOL_SOCKET, socket.SO_SNDBUF, 16384)])
        self.http = httpx.Client(base_url=f"http://{host}", headers={"X-Pet": "1"}, timeout=timeout, transport=transport)

    def close(self) -> None:
        self.http.close()

    def __enter__(self) -> Device:
        return self

    def __exit__(self, *_) -> None:
        self.close()

    def _request(self, method: str, path: str, **kw) -> httpx.Response:
        try:
            r = self.http.request(method, f"/api/pet/{path}", **kw)
        except (httpx.ConnectError, httpx.ConnectTimeout) as e:
            raise NotFound(f"cannot reach {self.host}: {e or type(e).__name__}") from e
        except httpx.HTTPError as e:
            raise NoAnswer(f"no answer from {self.host}: {e or type(e).__name__}") from e
        if r.is_success:
            return r
        try:
            message = r.json()["error"]
        except (ValueError, KeyError, TypeError):
            message = f"HTTP {r.status_code}"
        raise Rejected(message, r.status_code)

    def info(self, timeout: float | None = None) -> dict:
        return self._request("GET", "info", **({"timeout": timeout} if timeout else {})).json()

    def schema(self) -> dict:
        return self._request("GET", "schema").json()

    def config(self) -> dict:
        return self._request("GET", "config").json()

    def set_config(self, values: dict) -> dict:
        """All or nothing. None resets a setting to its default."""
        return self._request("PATCH", "config", json=values).json()

    def cmd(self, name: str, args: dict | None = None) -> dict:
        return self._request("POST", f"cmd/{name}", json=args or {}).json()["result"]

    def coredump(self) -> bytes:
        return self._request("GET", "coredump", timeout=60).content

    def log(self, cursor: str = "") -> tuple[str, str, int]:
        """Log text since `cursor`, the new cursor, and how many bytes were missed in between."""
        r = self._request("GET", "log", params={"after": cursor} if cursor else {})
        return r.content.decode(errors="replace"), r.headers["X-Pet-Cursor"], int(r.headers["X-Pet-Lost"])

    def trace(self, cursor: str = "") -> bytes:
        """Recorded events, for trace.Decoder."""
        return self._request("GET", "trace", params={"after": cursor} if cursor else {}).content

    def wait(self, ready: Callable[[dict], bool], timeout: float, interval: float = 1.0) -> dict:
        """Polls info until `ready` accepts it. The device may be away meanwhile."""
        deadline = time.monotonic() + timeout
        last: Exception | None = None
        while time.monotonic() < deadline:
            try:
                info = self.info(timeout=4)
                if ready(info):
                    return info
                last = None
            except (NotFound, Rejected) as e:
                last = e
            time.sleep(interval)
        raise NotFound(f"{self.host} did not get ready in {timeout:.0f} s" + (f" ({last})" if last else ""))

    def push(self, image: Image, force: bool = False, progress: Callable[[int, int], None] | None = None) -> None:
        def body() -> Iterator[bytes]:
            for i in range(0, len(image.data), 4096):
                yield image.data[i : i + 4096]
                if progress:
                    progress(min(i + 4096, len(image.data)), len(image.data))

        headers = {"Content-Length": str(len(image.data)), "X-Pet-Sha256": image.sha256, "X-Pet-Force": "1" if force else "0"}
        self._request("POST", "ota", content=body(), headers=headers, timeout=60)

    def ota(
        self,
        image: Image,
        force: bool = False,
        progress: Callable[[int, int], None] | None = None,
        status: Callable[[str], None] = lambda _: None,
        timeout: float = 420,
    ) -> dict:
        """Installs an image and waits for the device to confirm or reject it."""
        before = self.info()
        # Checked here as well, for a clear message before a long upload.
        if image.chip != before["chip"]:
            raise EspetError(f"image is for {image.chip}, the device is {before['chip']}")
        self.push(image, force, progress)
        status("Uploaded. Waiting for the device to restart and confirm the new firmware.")
        seen_new = False

        def settled(info: dict) -> bool:
            nonlocal seen_new
            if info.get("boot_id") == before.get("boot_id"):
                return False  # has not restarted yet
            if info["ota"]["slot"] == before["ota"]["slot"]:
                return True
            if not seen_new:
                seen_new = True
                status(f"Running {info['version']}, not confirmed yet.")
            return info["ota"]["confirmed"]

        info = self.wait(settled, timeout)
        if info["ota"]["slot"] == before["ota"]["slot"]:
            raise RolledBack(f"the new firmware failed, and the device went back to {info['version']}")
        return info
