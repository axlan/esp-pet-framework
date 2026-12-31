"""Talks to one device over HTTP."""

from __future__ import annotations

import socket
import time
from collections.abc import Callable, Iterator

import httpx

from . import builds
from .errors import EspetError, NoAnswer, NotFound, Rejected, RolledBack
from .image import CHIPS, Image


SECTOR = 4096


def changed_sectors(old: bytes, new: bytes) -> bytes:
    """An update for a slot that holds `old`: a bit for each sector of the new image, then those with a 1."""

    def sectors(data: bytes) -> list[bytes]:
        return [data[i : i + SECTOR].ljust(SECTOR, b"\xff") for i in range(0, len(data), SECTOR)]

    before, after = sectors(old), sectors(new)
    # The first one is always sent, as it says which build this is.
    send = [n for n, s in enumerate(after) if n == 0 or n >= len(before) or s != before[n]]
    bits = sum(1 << n for n in send)
    return bits.to_bytes(-(-len(after) // 8), "little") + b"".join(after[n] for n in send)


class BaseDevice:
    """Common polling and context-manager behavior for network and serial devices."""

    host: str

    def close(self) -> None:
        raise NotImplementedError

    def __enter__(self):
        return self

    def __exit__(self, *_) -> None:
        self.close()

    def info(self, timeout: float | None = None) -> dict:
        raise NotImplementedError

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


class Device(BaseDevice):
    def __init__(self, host: str, timeout: float = 10):
        self.host = host
        # A small send buffer, or the system would swallow a whole image at once
        # and upload progress would mean nothing.
        transport = httpx.HTTPTransport(socket_options=[(socket.SOL_SOCKET, socket.SO_SNDBUF, 16384)])
        self.http = httpx.Client(base_url=f"http://{host}", headers={"X-Pet": "1"}, timeout=timeout, transport=transport)

    def close(self) -> None:
        self.http.close()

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

    def log(self, cursor: str = "") -> bytes:
        """Log lines since `cursor`, for trace.Decoder."""
        return self._request("GET", "log", params={"after": cursor} if cursor else {}).content

    def trace(self, cursor: str = "") -> bytes:
        """Recorded events, for trace.Decoder."""
        return self._request("GET", "trace", params={"after": cursor} if cursor else {}).content

    def push(
        self,
        image: Image,
        force: bool = False,
        progress: Callable[[int, int], None] | None = None,
        status: Callable[[str], None] = lambda _: None,
        info: dict | None = None,
    ) -> int:
        """Sends an image. Only what is not in its slot yet, if this PC has the image of what is there.
        Returns the bytes sent.

        `info` is the device's, if it was just asked for."""
        headers = {"X-Pet-Sha256": image.sha256, "X-Pet-Force": "1" if force else "0"}
        whole = len(image.data)
        base = str((info or self.info()).get("ota", {}).get("other_elf_sha256", ""))
        if base and (old := builds.find_image(base)):
            data = changed_sectors(old.data, image.data)
            status(f"Sending {len(data) // 1024} of {whole // 1024} KB. The device has the rest.")
            try:
                self._upload(data, headers | {"X-Pet-Base": base, "X-Pet-Size": str(whole)}, progress)
                return len(data)
            except Rejected as e:
                if e.status == 409:
                    raise  # busy
                status(f"That did not work: {e}. Sending the whole image.")
        self._upload(image.data, headers, progress)
        return whole

    def _upload(self, data: bytes, headers: dict, progress: Callable[[int, int], None] | None) -> None:
        def body() -> Iterator[bytes]:
            for i in range(0, len(data), 4096):
                yield data[i : i + 4096]
                if progress:
                    progress(min(i + 4096, len(data)), len(data))

        # The device checks the whole image before it answers, which takes a second or so,
        # but over a minute in a busy emulator.
        timeout = httpx.Timeout(180, read=120)
        self._request("POST", "ota", content=body(), headers=headers | {"Content-Length": str(len(data))}, timeout=timeout)

    def ota(
        self,
        image: Image,
        force: bool = False,
        progress: Callable[[int, int], None] | None = None,
        status: Callable[[str], None] = lambda _: None,
        timeout: float = 420,
        confirm: bool = True,
    ) -> dict:
        """Installs an image and waits for the device to confirm or reject it.

        Without `confirm`, only until the new firmware runs. The device can still go back after that."""
        before = self.info()
        builds.seen(before)
        # Checked here as well, for a clear message before a long upload. The device
        # knows best about chips that are newer than this list.
        if image.chip in CHIPS.values() and image.chip != before["chip"]:
            raise EspetError(f"image is for {image.chip}, the device is {before['chip']}")
        # The device refuses this too, but its answer is only read after the upload.
        if not before["ota"].get("confirmed", True):
            raise Rejected(f"{before['version']} on the device is not confirmed yet, try again in a minute", 409)
        try:
            self.push(image, force, progress, status, before)
        except NoAnswer as err:
            # The device restarts ~1 s after answering, and bad WiFi can lose that answer.
            try:
                now = self.wait(lambda i: i.get("boot_id") != before.get("boot_id"), min(30, timeout))
            except NotFound:
                raise err from None
            if now["ota"]["slot"] == before["ota"]["slot"]:
                # Power loss during the upload, or new firmware that failed at once. It looks the same from here.
                raise NoAnswer(f"{self.host} restarted before it answered, and still runs {now['version']}. Try again.") from err
        status(f"Uploaded. Waiting for the device to restart{' and confirm the new firmware' if confirm else ''}.")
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
            return info["ota"]["confirmed"] or not confirm

        info = self.wait(settled, timeout)
        builds.seen(info)
        if info["ota"]["slot"] == before["ota"]["slot"]:
            raise RolledBack(f"the new firmware failed, and the device went back to {info['version']}")
        return info
