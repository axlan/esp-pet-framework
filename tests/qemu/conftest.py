"""Runs the real firmware in QEMU and drives it with the real host library.

Build first:  scripts/idf.sh tests/qemu/app build
              scripts/idf.sh tests/qemu/app -B build/text -DSDKCONFIG=build/text/sdkconfig -DPET_VARIANT=text build
Then run:     uv run --project host pytest tests/qemu -n 3
"""

from __future__ import annotations

import hashlib
import json
import os
import random
import re
import socket
import subprocess
import threading
import time
import uuid
from pathlib import Path

import pytest

from espet import Broker, Device, Image, Mqtt, NotFound, builds

collect_ignore = ["app"]  # downloaded components bring tests of their own
HERE = Path(__file__).parent
BUILD = HERE / "app" / "build"
TEXT = BUILD / "text"  # the same app with the simple parts in place of the advanced ones
IDF = f"espressif/idf:{os.environ.get('IDF_VERSION', 'v5.5.7')}"
FLASH_SIZE = 4 * 1024 * 1024
HOST = "10.0.2.2"  # this PC, as seen from inside QEMU


def pytest_collection_modifyitems(items):
    for item in items:
        item.add_marker(pytest.mark.timeout(600))  # the emulator is slow, but not that slow


@pytest.fixture(autouse=True)
def builds_folder(tmp_path, monkeypatch):
    """Not among those of real devices. Empty, so updates are whole images unless a test archives what the device runs."""
    monkeypatch.setenv("ESPET_BUILDS", str(tmp_path / "builds"))
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path / "cache"))


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def make_image(version: str, project: str = "pet-test", chip: int = 0, fill: bool = False, moved: bool = False) -> bytes:
    """The built app with another version. It gets its own ELF hash too, as a
    separately compiled image would have. `fill` changes 128 KB more. `moved`
    has 32 KB of the framework once more, further back."""
    b = bytearray((BUILD / "pet-test.bin").read_bytes()[:-32])
    before = 0
    after = 0

    def put(offset: int, data: bytes) -> None:
        nonlocal before, after
        for x in b[offset : offset + len(data)]:
            before ^= x
        for x in data:
            after ^= x
        b[offset : offset + len(data)] = data

    put(32 + 16, version.encode().ljust(32, b"\0"))
    put(32 + 48, project.encode().ljust(32, b"\0"))
    put(32 + 144, hashlib.sha256(version.encode()).digest())
    if fill:
        put(b.index(b"ballast:"), random.Random(version).randbytes(128 * 1024))
    if moved:
        put((b.index(b"ballast:") // 4096 + 1) * 4096, bytes(b[4096 : 9 * 4096]))
    b[12:14] = chip.to_bytes(2, "little")
    b[-1] ^= before ^ after  # XOR checksum over all segments
    return bytes(b) + hashlib.sha256(b).digest()


class Board:
    def __init__(self, folder: Path, build: Path = BUILD):
        self.folder = folder
        self.flash = folder / "flash.bin"
        self.port = free_port()
        self.serial = ""
        self.name = f"espet-qemu-{uuid.uuid4().hex[:8]}"
        self.log_path = folder / "serial.log"
        self.proc: subprocess.Popen | None = None
        self.extra = os.environ.get("QEMU_EXTRA", "")  # for example " -gdb tcp:127.0.0.1:3333"
        self.dev = Device(f"127.0.0.1:{self.port}")
        flash = bytearray(b"\xff" * FLASH_SIZE)
        for offset, name in json.loads((build / "flasher_args.json").read_text())["flash_files"].items():
            data = (build / name).read_bytes()
            flash[int(offset, 16) : int(offset, 16) + len(data)] = data
        self.flash.write_bytes(flash)
        efuse = bytearray(124)
        efuse[13] = 0x80  # chip revision 3, as idf.py qemu sets it
        efuse[22] = 0x10
        (folder / "efuse.bin").write_bytes(efuse)

    def power_on(self) -> None:
        qemu = (
            "exec /opt/esp/tools/qemu-xtensa/*/qemu/bin/qemu-system-xtensa -M esp32 -m 4M -display none -monitor none -serial stdio"
            " -drive file=flash.bin,if=mtd,format=raw,cache=unsafe -drive file=efuse.bin,if=none,format=raw,id=efuse"
            " -global driver=nvram.esp32.efuse,property=drive,value=efuse"
            " -global driver=timer.esp32.timg,property=wdt_disable,value=true"
            f"{self.extra} -nic user,model=open_eth,hostfwd=tcp:127.0.0.1:{self.port}-:80"
        )
        self.proc = subprocess.Popen(
            ["docker", "run", "-i", "--rm", "--init", "--name", self.name, "--network", "host",
             "-u", f"{os.getuid()}:{os.getgid()}", "-v", f"{self.folder}:/w", "-w", "/w",
             "--entrypoint", "bash", IDF, "-c", qemu],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0,
        )  # fmt: skip
        self._share_serial(self.proc)

    def _share_serial(self, proc: subprocess.Popen) -> None:
        """Logs the serial port, and serves it to one client at a time."""
        server = socket.create_server(("127.0.0.1", 0))
        self.serial = f"socket://127.0.0.1:{server.getsockname()[1]}"
        client: list[socket.socket] = []

        def output() -> None:
            with self.log_path.open("ab", buffering=0) as log:
                while data := proc.stdout.read(4096):
                    log.write(data)
                    for c in client[-1:]:
                        try:
                            c.sendall(data)
                        except OSError:
                            pass
            server.close()

        def input() -> None:
            while True:
                try:
                    client[:] = [server.accept()[0]]
                    while data := client[0].recv(4096):
                        proc.stdin.write(data)
                except OSError:
                    if proc.poll() is not None:
                        return

        for f in (output, input):
            threading.Thread(target=f, daemon=True).start()

    def power_off(self) -> None:
        if self.proc:
            subprocess.run(["docker", "kill", self.name], capture_output=True)
            self.proc.wait(20)
            self.proc = None

    def wait(self, ready=lambda i: True, timeout: float = 90) -> dict:
        deadline = time.monotonic() + timeout
        while True:
            try:
                return self.dev.wait(ready, 3, 0.3)
            except NotFound:
                resets = self.log.count("rst:0x")
                assert resets < 15, f"boot loop: {resets} resets"
                if time.monotonic() > deadline:
                    raise

    def wait_boot(self, count: int, timeout: float = 90) -> None:
        """Waits until the framework has started `count` times in total."""
        deadline = time.monotonic() + timeout
        while self.boots() < count:
            assert time.monotonic() < deadline, f"only {self.boots()} boots"
            time.sleep(0.2)

    def boots(self) -> int:
        return len(re.findall(r"pet: .*last reset: ", self.log))

    @property
    def log(self) -> str:
        return self.log_path.read_text(errors="replace")

    def image(self, version: str, **kw) -> Image:
        p = self.folder / f"{version}.bin"
        p.write_bytes(make_image(version, **kw))
        return Image.load(p)

    def archive(self, version: str = "") -> bytes:
        """Keeps an image of image(), or the first one, so that an update of its slot has only what changed."""
        p = self.folder / f"{version}.bin" if version else BUILD / "pet-test.bin"
        image = Image.load(p)
        builds.archive(p, image)
        return image.data


@pytest.fixture
def board(tmp_path):
    yield from running(tmp_path, BUILD, "build")


@pytest.fixture
def text_board(tmp_path):
    yield from running(tmp_path, TEXT, "-B build/text -DSDKCONFIG=build/text/sdkconfig -DPET_VARIANT=text build")


def running(folder: Path, build: Path, how: str):
    if not (build / "pet-test.bin").exists():
        pytest.fail(f"build the app first: scripts/idf.sh tests/qemu/app {how}")
    b = Board(folder, build)
    b.power_on()
    try:
        b.wait()
        yield b
    finally:
        b.power_off()
        print(b.log[-6000:])


class Mosquitto:
    def __init__(self):
        self.port = free_port()
        self.name = f"espet-mqtt-{uuid.uuid4().hex[:8]}"
        self.cfg = Mqtt(host="127.0.0.1", port=self.port)
        self.start()

    def start(self) -> None:
        conf = f"listener {self.port} 127.0.0.1\\nallow_anonymous true\\n"
        subprocess.run(
            ["docker", "run", "--rm", "-d", "--name", self.name, "--network", "host", "eclipse-mosquitto:2",
             "sh", "-c", f"printf '{conf}' > /tmp/m.conf; exec mosquitto -c /tmp/m.conf"],
            check=True, capture_output=True,
        )  # fmt: skip
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", self.port), 0.2).close()
                return
            except OSError:
                time.sleep(0.1)
        raise RuntimeError("mosquitto did not start")

    def stop(self) -> None:
        subprocess.run(["docker", "rm", "-f", self.name], capture_output=True)

    def connect(self) -> Broker:
        return Broker(self.cfg)


@pytest.fixture
def mosquitto():
    m = Mosquitto()
    try:
        yield m
    finally:
        m.stop()
