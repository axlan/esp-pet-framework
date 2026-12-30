"""The `espet gui` web page: a small server around the same functions the command line uses.

It answers this PC only, unless given another address. Requests that take long run as jobs, which the page polls.
"""

from __future__ import annotations

import hashlib
import http.server
import ipaddress
import json
import re
import tempfile
import threading
import time
import traceback
import uuid
from collections import defaultdict
from collections.abc import Callable, Iterator
from contextlib import contextmanager
from dataclasses import asdict
from pathlib import Path
from typing import Any
from urllib.parse import parse_qsl, unquote, urlsplit

from espet import builds, crash as crashes, discover, ops, release as rel, settings, setup as prov, softap, trace as traces
from espet.broker import Broker
from espet.cable import SerialDevice, is_port
from espet.device import Device
from espet.elf import Elf
from espet.errors import EspetError, NoElf, NotFound, Rejected
from espet.image import Image
from serial.tools import list_ports

WEB = Path(__file__).parent / "web"
FILES = {"/": ("index.html", "text/html"), "/app.js": ("app.js", "text/javascript"), "/style.css": ("style.css", "text/css")}
MAX_BODY = 256 * 1024 * 1024  # ELF files with debug information are large
KEEP_JOBS = 20
KEEP_UPLOADS = 5
SHOWN_EVENTS = 2000


class Job:
    """Something that takes a while, on a thread of its own."""

    def __init__(self, title: str, work: Callable[[Job], Any], stoppable: bool = False):
        self.id = uuid.uuid4().hex[:12]
        self.title, self.stoppable = title, stoppable
        self.state = "running"  # then done or failed
        self.lines: list[str] = []
        self.progress: float | None = None
        self.result: Any = None
        self.error: dict | None = None
        self.file: tuple[str, bytes] | None = None  # to download
        self.stop = threading.Event()
        self._lock = threading.Lock()
        self._work = work
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self) -> None:
        try:
            self.result = self._work(self)
            self.state = "done"
        except Exception as e:
            self.error = describe(e)
            self.state = "failed"

    def note(self, text: str) -> None:
        with self._lock:
            self.lines.append(text)

    def sent(self, done: int, total: int) -> None:
        self.progress = done / total if done < total else None

    def as_dict(self) -> dict:
        with self._lock:
            lines = list(self.lines)
        return {
            "id": self.id,
            "title": self.title,
            "state": self.state,
            "lines": lines,
            "progress": self.progress,
            "error": self.error,
            "stoppable": self.stoppable,
            "file": self.file[0] if self.file else None,
            "stopping": self.stop.is_set(),
        }


def describe(e: Exception) -> dict:
    if isinstance(e, EspetError):
        out = {"error": str(e), "kind": type(e).__name__}
        return out | {"build": e.build} if isinstance(e, NoElf) else out
    traceback.print_exception(e)
    return {"error": f"{type(e).__name__}: {e}", "kind": "Bug"}


def plain(name: str) -> str:
    """A name that is safe in a path, a URL and a header."""
    return re.sub(r"[^\w.-]+", "_", name, flags=re.ASCII).strip(".") or "file"


# Checked parts of a request, whose absence or type is the page's mistake and not a bug here.


def text(body: dict, key: str, required: bool = False) -> str:
    value = body.get(key)
    if value is None and not required:
        return ""
    if not isinstance(value, str):
        raise EspetError(f"{key} must be text")
    return value


def number(body: dict, key: str, most: int) -> float:
    try:
        value = float(body.get(key) or 0)
    except (TypeError, ValueError):
        value = -1
    if not 0 <= value <= most:  # nor NaN
        raise EspetError(f"{key} must be a number from 0 to {most}")
    return value


def group(body: dict, key: str) -> dict:
    if not isinstance(body.get(key), dict):
        raise EspetError(f"{key} must be an object")
    return body[key]


def elf_of(build: str) -> Path:
    if not (elf := builds.find(build)):
        raise NoElf(build)
    return elf


def load_elf(build: str) -> Elf:
    return Elf(elf_of(build).read_bytes())


def check_port(name: str) -> None:
    """Refuses pyserial's other URLs, as spy:// writes to any file."""
    if not re.match(r"/dev/|COM\d+$|(socket|rfc2217)://", name):
        raise EspetError(f"{name} is not a serial port")


class Backend:
    """What the page can ask for. The method for `GET /api/x/y` is in ROUTES."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.jobs: dict[str, Job] = {}
        self._temp = tempfile.TemporaryDirectory(prefix="espet-gui-")
        self.folder = Path(self._temp.name)
        self._hosts: dict[str, tuple[str, float]] = {}  # ID: address ("" for none), and until when to believe it
        self._logs: dict[str, tuple[threading.Lock, traces.Decoder]] = {}
        self._ports: defaultdict[str, threading.Lock] = defaultdict(threading.Lock)

    def close(self) -> None:
        with self._lock:
            jobs = list(self.jobs.values())
        for j in jobs:
            j.stop.set()
        for j in jobs:
            if j.stoppable:
                j.thread.join(10)  # a release is withdrawn at its end
        self._temp.cleanup()

    # -------------------------------------------------------------- devices

    def _host(self, name: str) -> str:
        if discover.looks_like_host(name):
            return name
        host, until = self._hosts.get(name, ("", 0.0))
        if time.monotonic() > until:
            # Not for long, as the address may go to another device.
            try:
                host = discover.resolve(name).host
                self._hosts[name] = host, time.monotonic() + 60
            except NotFound:
                host = ""
                self._hosts[name] = host, time.monotonic() + 15
        if not host:
            raise NotFound(f"{name} is not on this network")
        return host

    @contextmanager
    def connect(self, name: str) -> Iterator[Device | SerialDevice]:
        if is_port(name):
            check_port(name)
            with self._ports[name], SerialDevice(name) as dev:  # one at a time
                yield dev
            return
        try:
            with Device(self._host(name)) as dev:
                yield dev
        except NotFound:
            if self._hosts.get(name, ("",))[0]:
                self._hosts.pop(name, None)
            raise

    def _ask(self, name: str, command: str, args: dict | None = None, direct: Callable[[Device | SerialDevice], Any] | None = None) -> Any:
        return ops.run_command(name, command, args or {}, connect=self.connect, direct=direct)

    def find(self, q: dict) -> dict:
        devices, problems = discover.find(settings.load())
        until = time.monotonic() + 60
        self._hosts.update({d.id: (d.host, until) for d in devices if d.host})
        if not softap.available():
            problems.append("nmcli is not installed, so devices in setup mode are not listed")
        return {"devices": [d.as_dict() for d in devices], "problems": problems}

    def ports(self, q: dict) -> list[dict]:
        return [{"port": p.device, "name": p.description} for p in list_ports.comports() if p.vid is not None]

    def info(self, q: dict, name: str) -> dict:
        i = self._ask(name, "info", direct=lambda d: d.info())
        builds.seen(i)
        return i

    def config(self, q: dict, name: str) -> dict:
        return self._ask(name, "config-get", direct=lambda d: d.config())

    def set_config(self, body: dict, name: str) -> dict:
        return self._ask(name, "config-set", body, lambda d: d.set_config(body))

    def schema(self, q: dict, name: str) -> dict:
        return self._ask(name, "schema", direct=lambda d: d.schema())

    def cmd(self, body: dict, name: str, command: str) -> dict:
        return self._ask(name, command, body)

    def tasks(self, q: dict, name: str) -> list[dict]:
        with self.connect(name) as dev:
            return ops.measure_tasks(dev, 3)

    def log(self, q: dict, name: str) -> dict:
        key = q.get("after") or uuid.uuid4().hex  # each open page reads on by itself
        with self._lock:
            entry = self._logs.get(key)
        if entry is None:
            entry = (threading.Lock(), traces.Decoder(load_elf))
        lock, decoder = entry
        with lock, self.connect(name) as dev:
            before = decoder.lost
            text = traces.text(traces.read_log(decoder, dev))
            lost = decoder.lost - before
        with self._lock:
            self._logs.pop(key, None)
            self._logs[key] = entry
            while len(self._logs) > 20:
                self._logs.pop(next(iter(self._logs)), None)  # of a page closed long ago
        return {"text": text, "cursor": key, "lost": lost}

    # -------------------------------------------------------------- crashes

    def crash(self, q: dict, name: str) -> dict | None:
        try:
            c = self._ask(name, "crash-info")
        except Rejected as e:
            if "no crash saved" not in str(e):
                raise
            return None
        elf, warning, lines = builds.find(c["build_id"]), "", c["backtrace"]
        if elf:
            try:
                lines = crashes.locate(elf, lines)
            except EspetError as e:
                warning = str(e)
        return {**c, "lines": lines, "warning": warning, "has_elf": bool(elf)}

    def crash_log(self, q: dict, name: str) -> dict:
        with self.connect(name) as dev:
            elf = elf_of(dev.cmd("crash-info")["build_id"])
            return {"text": traces.text(traces.log_from_dump(elf.read_bytes(), dev.coredump()))}

    def crash_report(self, body: dict, name: str) -> dict:
        def work(job: Job) -> dict:
            with self.connect(name) as dev:
                elf = elf_of(dev.cmd("crash-info")["build_id"])
                chip, data = dev.info()["chip"], dev.coredump()
            job.note("Reading the core dump")
            dump = self.folder / f"{job.id}.core"
            dump.write_bytes(data)
            try:
                return {"text": crashes.report(elf, dump, chip)}
            finally:
                dump.unlink()

        return self._start(f"Crash report of {name}", work)

    def coredump(self, q: dict, name: str) -> tuple[str, bytes]:
        with self.connect(name) as dev:
            return f"{plain(name)}-coredump.elf.bin", dev.coredump()

    def add_elf(self, data: bytes, q: dict) -> dict:
        """Archives the ELF file of `build`, which came to the device some other way."""
        Elf(data)  # or it is something else
        build = text(q, "build", required=True)
        path = self.folder / f"{uuid.uuid4().hex}.elf"
        path.write_bytes(data)
        try:
            if not build or not builds.matches(path, build):
                raise EspetError(f"this is not the ELF file of build {build}")
            builds.keep(path, builds.digest(path), "added")
        finally:
            path.unlink()
        return {}

    # --------------------------------------------------------------- traces

    def trace(self, body: dict, name: str) -> dict:
        seconds, crash = number(body, "seconds", 600), bool(body.get("crash"))

        def work(job: Job) -> dict:
            lost, problem = 0, ""
            with self.connect(name) as dev:
                if crash:
                    elf = elf_of(dev.cmd("crash-info")["build_id"])
                    events = traces.from_dump(elf.read_bytes(), dev.coredump())
                else:
                    events = []
                    try:
                        for new, lost in traces.follow(dev, load_elf, seconds, job.stop.is_set, job.note):
                            events += new
                    except EspetError as e:
                        if not events or isinstance(e, NoElf):
                            raise
                        problem = str(e)  # what there is so far is still worth having
            path = self.folder / f"{job.id}.json"
            traces.save(events, path)
            job.file = f"{plain(name)}-trace.json", path.read_bytes()
            path.unlink()
            shown = [e for e in events if e.kind != "switch"]
            return {
                "events": [asdict(e) for e in shown[-SHOWN_EVENTS:]],
                "total": len(shown),
                "switches": len(events) - len(shown),
                "seconds": events[-1].time - events[0].time if events else 0,
                "lost": lost,
                "problem": problem,
            }

        return self._start(f"Trace of {name}", work, stoppable=not crash)

    # ------------------------------------------------------------- firmware

    def upload(self, data: bytes, q: dict) -> dict:
        """An image, or its ELF file if `for` is the image's ID."""
        if image := q.get("for"):
            path = self._image({"upload": image}).with_suffix(".elf")
            if hashlib.sha256(data).hexdigest() != Image.load(path.with_suffix(".bin")).elf_sha256:
                raise EspetError("the ELF file belongs to another build than the image")
            path.write_bytes(data)
            return {}
        id = hashlib.sha256(data).hexdigest()[:32]  # so that choosing a file again does not store it again
        path = self.folder / f"{id}.bin"
        path.write_bytes(data)
        try:
            found = {"upload": id, **self.image({"upload": id})}
        except EspetError:
            path.unlink()
            raise
        for old in sorted(self.folder.glob("*.bin"), key=lambda p: p.stat().st_mtime, reverse=True)[KEEP_UPLOADS:]:
            for p in (old, old.with_suffix(".elf")):
                p.unlink(missing_ok=True)
        return found

    def _image(self, body: dict) -> Path:
        if id := text(body, "upload"):
            path = self.folder / f"{id}.bin"
            if not re.fullmatch(r"[0-9a-f]{32}", id) or not path.exists():
                raise EspetError("the uploaded image is gone. Choose the file again")
            return path
        try:
            path = Path(text(body, "path")).expanduser()
        except RuntimeError:
            path = Path()  # no such user
        if not path.is_absolute() or not path.is_file():
            raise EspetError("give the full path of a .bin file on this PC")
        return path

    def image(self, body: dict) -> dict:
        path = self._image(body)
        try:
            i = Image.load(path)
        except EspetError as e:
            raise EspetError(str(e).replace(str(path), "the file")) from None
        return {"project": i.project, "version": i.version, "chip": i.chip, "size": len(i.data)}

    def _load(self, body: dict, job: Job) -> Image:
        path = self._image(body)
        image = Image.load(path)
        if not builds.archive(path, image):
            job.note("No matching ELF file came with the image. Without it, crashes of this firmware cannot be explained.")
        return image

    def ota(self, body: dict, name: str) -> dict:
        def work(job: Job) -> dict:
            image = self._load(body, job)
            job.note(f"Installing {image.project} {image.version}")
            with self.connect(name) as dev:
                i = dev.ota(image, bool(body.get("force")), job.sent, job.note)
            job.note(f"{i['id']} confirmed {i['version']}")
            return {"version": i["version"]}

        return self._start(f"Update of {name}", work)

    def ota_all(self, body: dict) -> dict:
        def work(job: Job) -> list[dict]:
            results = ops.update_all(self._load(body, job), status=job.note)
            for r in results:
                job.note(f"{r['id']}: " + (f"confirmed {r['version']}" if r["ok"] else f"failed: {r['error']}"))
            return self._all_ok(results)

        return self._start(f"Update of every {self.image(body)['project']}", work)

    @staticmethod
    def _all_ok(results: list[dict]) -> list[dict]:
        if bad := sum(not r["ok"] for r in results):
            raise EspetError(f"{bad} of {len(results)} failed")
        return results

    def release(self, body: dict) -> dict:
        url, host, port = text(body, "url"), text(body, "host"), int(number(body, "port", 65535))

        def work(job: Job) -> None:
            image, cfg = self._load(body, job), settings.load()
            with Broker(cfg.mqtt) as b:
                if url:
                    rel.announce(b, image.project, image, url)
                    job.note(f"Announced {image.project} {image.version}")
                    return
                name = plain(f"{image.project}-{image.version}.bin")
                with rel.Server(image, name, port, job.note) as server:
                    address = f"http://{host or rel.local_address(cfg.mqtt.host)}:{server.port}{server.path}"
                    try:
                        rel.announce(b, image.project, image, address)
                        job.note(f"Announced {image.project} {image.version} at {address}")
                        job.stop.wait()
                    finally:
                        rel.withdraw(b, image.project)
                        job.note("Withdrew the release")

        i = self.image(body)
        return self._start(f"Release of {i['project']} {i['version']}", work, stoppable=not url)

    def withdraw(self, body: dict) -> dict:
        project = self.image(body)["project"]
        with Broker(settings.load().mqtt) as b:
            rel.withdraw(b, project)
        return {"project": project}

    # ------------------------------------------------------ setup and this PC

    def setup(self, body: dict) -> dict:
        cfg = settings.load()
        ssid, password = text(body, "ssid"), text(body, "password")
        if ssid and ssid != cfg.wifi.ssid:
            cfg.wifi.ssid, cfg.wifi.password = ssid, ""  # the saved one belongs to the other network
        if password:
            cfg.wifi.password = password
        extra = {"name": text(body, "name")} if body.get("name") else {}
        port, targets, ap_password = text(body, "port"), body.get("targets") or [], text(body, "ap_password")
        if not isinstance(targets, list) or not all(isinstance(t, str) for t in targets):
            raise EspetError("targets must be a list of names")
        if bool(port) == bool(targets):
            raise EspetError("choose a serial port, or at least one device in setup mode")
        if extra and len(targets) > 1:
            raise EspetError("this would give every device the same name")

        if port:
            check_port(port)

        def one(target: str, job: Job) -> prov.Result:
            if not port:
                return prov.over_ap(target, cfg, extra, ap_password, job.note)
            with self._ports[target]:
                return prov.over_cable(target, cfg, extra, job.note)

        def work(job: Job) -> list[dict]:
            results = []
            for target in [port] if port else targets:
                try:
                    r = one(target, job)
                    mqtt = {True: ", MQTT connected", False: ", but MQTT did not connect", None: ""}[r.mqtt]
                    job.note(f"{r.id} is online at {r.host}{mqtt}")
                    results.append({"ok": r.mqtt is not False, "id": r.id})
                except EspetError as e:
                    job.note(f"{target}: {e}")
                    results.append({"ok": False, "id": target})
            return self._all_ok(results)

        return self._start(f"Setup of {port or ', '.join(targets)}", work)

    def defaults(self, q: dict) -> dict:
        # The form edits what is saved. Setup uses the environment as well.
        s = settings.load(use_env="saved" not in q)
        out = {k: {f: v for f, v in d.items() if f != "password"} | {"password_set": bool(d["password"])} for k, d in asdict(s).items()}
        return {**out, "path": str(settings.path()), "overridden": settings.overridden()}

    def set_defaults(self, body: dict) -> dict:
        # Load only the saved file so environment-variable secrets are never copied to disk.
        s = settings.load(use_env=False)
        wifi, mqtt = group(body, "wifi"), group(body, "mqtt")
        ssid, host, user = text(wifi, "ssid", True), text(mqtt, "host", True), text(mqtt, "user", True)
        # An empty password keeps the saved one, unless it was for something else.
        if ssid != s.wifi.ssid:
            s.wifi.password = ""
        if (host, user) != (s.mqtt.host, s.mqtt.user):
            s.mqtt.password = ""
        s.wifi.ssid, s.wifi.password = ssid, text(wifi, "password") or s.wifi.password
        s.mqtt.host, s.mqtt.user, s.mqtt.password = host, user, text(mqtt, "password") or s.mqtt.password
        s.mqtt.port, s.mqtt.tls = int(number(mqtt, "port", 65535)), bool(mqtt.get("tls"))
        settings.save(s)
        return self.defaults({"saved": "1"})

    # ----------------------------------------------------------------- jobs

    def _start(self, title: str, work: Callable[[Job], Any], stoppable: bool = False) -> dict:
        job = Job(title, work, stoppable)
        with self._lock:
            self.jobs[job.id] = job
            for old in [j.id for j in self.jobs.values() if j.state != "running"][:-KEEP_JOBS]:
                self.jobs.pop(old, None)
        return {"job": job.id}

    def _job(self, id: str) -> Job:
        with self._lock:
            job = self.jobs.get(id)
        if not job:
            raise EspetError("no such job")
        return job

    def list_jobs(self, q: dict) -> list[dict]:
        with self._lock:
            jobs = list(self.jobs.values())
        return [j.as_dict() for j in jobs]

    def job_result(self, q: dict, id: str) -> Any:
        return self._job(id).result

    def job_file(self, q: dict, id: str) -> tuple[str, bytes]:
        if not (file := self._job(id).file):
            raise EspetError("this job has no file")
        return file

    def stop_job(self, body: dict, id: str) -> dict:
        self._job(id).stop.set()
        return {}

    def forget_job(self, q: dict, id: str) -> dict:
        with self._lock:
            job = self.jobs.get(id)
            if not job:
                raise EspetError("no such job")
            if job.state == "running":
                raise EspetError("the job is still running")
            self.jobs.pop(id, None)
        return {}


B = Backend
ROUTES: dict[tuple[str, str], Callable] = {
    ("GET", "devices"): B.find,
    ("GET", "ports"): B.ports,
    ("GET", "devices/*/info"): B.info,
    ("GET", "devices/*/schema"): B.schema,
    ("GET", "devices/*/config"): B.config,
    ("PATCH", "devices/*/config"): B.set_config,
    ("POST", "devices/*/cmd/*"): B.cmd,
    ("GET", "devices/*/tasks"): B.tasks,
    ("GET", "devices/*/log"): B.log,
    ("GET", "devices/*/crash"): B.crash,
    ("GET", "devices/*/crash/log"): B.crash_log,
    ("POST", "devices/*/crash/report"): B.crash_report,
    ("GET", "devices/*/coredump"): B.coredump,
    ("POST", "devices/*/trace"): B.trace,
    ("POST", "devices/*/ota"): B.ota,
    ("POST", "ota"): B.ota_all,
    ("POST", "image"): B.image,
    ("POST", "release"): B.release,
    ("POST", "release/withdraw"): B.withdraw,
    ("POST", "setup"): B.setup,
    ("GET", "defaults"): B.defaults,
    ("PUT", "defaults"): B.set_defaults,
    ("GET", "jobs"): B.list_jobs,
    ("GET", "jobs/*/result"): B.job_result,
    ("GET", "jobs/*/file"): B.job_file,
    ("POST", "jobs/*/stop"): B.stop_job,
    ("DELETE", "jobs/*"): B.forget_job,
}
UPLOADS: dict[str, Callable] = {"upload": B.upload, "elf": B.add_elf}  # POST, with a file as the body


def route(method: str, path: str) -> tuple[Callable, list[str]] | None:
    parts = path.split("/")
    for (m, pattern), handler in ROUTES.items():
        wanted = pattern.split("/")
        if m == method and len(wanted) == len(parts) and all(w in ("*", p) for w, p in zip(wanted, parts)):
            return handler, [unquote(p) for w, p in zip(wanted, parts) if w == "*"]
    return None


def is_own_name(host: str) -> bool:
    """Whether a browser was sent here by address. Another site can make a name of its own lead here, but not an address."""
    name = urlsplit(f"//{host}").hostname or ""
    try:
        ipaddress.ip_address(name)
        return True
    except ValueError:
        return name == "localhost"


class Handler(http.server.BaseHTTPRequestHandler):
    backend: Backend
    timeout = 60

    def _reply(self, status: int, data: bytes, kind: str, name: str = "") -> None:
        self.send_response(status)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy", "default-src 'self'; img-src data:; frame-ancestors 'none'; form-action 'none'; base-uri 'none'")
        if name:
            self.send_header("Content-Disposition", f'attachment; filename="{name}"')
        self.end_headers()
        self.wfile.write(data)

    def _json(self, status: int, value: Any) -> None:
        self._reply(status, json.dumps(value).encode(), "application/json")

    def _handle(self) -> None:
        try:
            self._answer()
        except (ConnectionError, TimeoutError):
            pass  # the page was closed

    def _answer(self) -> None:
        # Another site's page can reach this server through the user's browser,
        # even under a name of its own. It can neither fake this name nor send the header.
        if not is_own_name(self.headers.get("Host", "")):
            return self._json(403, {"error": "open this page by its IP address"})
        url = urlsplit(self.path)
        if self.command == "GET" and (file := FILES.get(url.path)):
            return self._reply(200, (WEB / file[0]).read_bytes(), f"{file[1]}; charset=utf-8")
        if not url.path.startswith("/api/"):
            return self._json(404, {"error": "not found"})
        if self.headers.get("X-Espet") != "1":
            return self._json(403, {"error": "missing X-Espet header"})
        length = self.headers.get("Content-Length") or "0"
        if not length.isascii() or not length.isdigit():
            self.close_connection = True  # there is no telling where the next request starts
            return self._json(400, {"error": "bad Content-Length"})
        size = int(length[:20])
        if not 0 <= size <= MAX_BODY:
            return self._json(413, {"error": "too large"})
        body = self.rfile.read(size)
        query, path = dict(parse_qsl(url.query)), url.path.removeprefix("/api/")
        try:
            if self.command == "POST" and path in UPLOADS:
                return self._json(200, UPLOADS[path](self.backend, body, query))
            if not (found := route(self.command, path)):
                return self._json(404, {"error": "not found"})
            handler, names = found
            if self.command != "GET":
                try:
                    query = json.loads(body or b"{}")
                except ValueError:
                    query = None
                if not isinstance(query, dict):
                    return self._json(400, {"error": "expected a JSON object"})
            result = handler(self.backend, query, *names)
        except Exception as e:
            problem = describe(e)
            return self._json(500 if problem["kind"] == "Bug" else 502 if isinstance(e, NotFound) else 400, problem)
        if isinstance(result, tuple):
            return self._reply(200, result[1], "application/octet-stream", result[0])
        self._json(200, result)

    do_GET = do_POST = do_PATCH = do_PUT = do_DELETE = _handle

    def log_message(self, *_) -> None:
        pass


class Server:
    def __init__(self, port: int = 0, host: str = "127.0.0.1"):
        self.backend = Backend()
        handler = type("Handler", (Handler,), {"backend": self.backend})
        try:
            self.httpd = http.server.ThreadingHTTPServer((host, port), handler)
        except OSError as e:
            self.backend.close()
            raise EspetError(f"cannot use port {port} on {host}: {e.strerror}. Choose another with --port or --host") from e
        # 0.0.0.0 is every address of this PC. Name the one that other devices reach.
        shown = rel.local_address("127.0.0.1") if host == "0.0.0.0" else host
        self.url = f"http://{shown}:{self.httpd.server_address[1]}/"
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def __enter__(self) -> Server:
        self.thread.start()
        return self

    def __exit__(self, *_) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()
        self.backend.close()
