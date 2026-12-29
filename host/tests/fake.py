"""A device's HTTP API, for testing without firmware."""

import http.server
import json
import struct
import threading

from zeroconf import ServiceInfo, Zeroconf


def record(kind, task, dt, payload=b""):
    """As trace_ring.c writes it."""
    time = b""
    while dt > 0x7F:
        time += bytes([dt & 0x7F | 0x80])
        dt >>= 7
    body = bytes([kind << 5 | task]) + time + bytes([dt]) + payload
    return bytes([len(body) + 1]) + body


def part(start, records, head=None, tail_time=0, boot=1, tasks=("app", "IDLE0"), build="0123456789abcdef"):
    """A reply to GET log or trace."""
    names = b"".join(t.encode().ljust(16, b"\0") for t in tasks).ljust(31 * 16, b"\0")
    head = start + len(records) if head is None else head
    return struct.pack("<4sIIIQ8s", b"PTR2", boot, start, head, tail_time, bytes.fromhex(build)) + names + records


class FakeDevice:
    def __init__(self, id="proj-aabbcc", project="proj"):
        self.id, self.project = id, project
        self.config = {"framework": {"name": "", "mqtt_host": ""}, "app": {"level": 1}, "secrets": {"mqtt_pass": False}}
        self.requests = []
        self.delay_cmd = 0
        self.mqtt_works = True
        self.crash = None
        self.build = "0123456789abcdef"
        self.boot = 1
        self.lines = ["I (1) a: b\n"]  # or bytes, for a line that the ELF file has to finish
        self.has_mqtt = True
        fake = self

        class H(http.server.BaseHTTPRequestHandler):
            def _reply(self, status, body, headers={}):
                data = body if isinstance(body, bytes) else json.dumps(body).encode()
                self.send_response(status)
                for k, v in headers.items():
                    self.send_header(k, v)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def _handle(self):
                n = int(self.headers.get("Content-Length") or 0)
                body = json.loads(self.rfile.read(n) or b"{}")
                path = self.path.removeprefix("/api/pet/")
                fake.requests.append((self.command, path, body))
                if self.command != "GET" and not self.headers.get("X-Pet"):
                    return self._reply(403, {"ok": False, "error": "missing X-Pet header"})
                self._reply(*fake.answer(self.command, path, body))

            do_GET = do_POST = do_PATCH = _handle

            def log_message(self, *_):
                pass

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.port = self.httpd.server_address[1]
        self.host = f"127.0.0.1:{self.port}"
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def answer(self, method, path, body):
        if path == "info":
            configured = bool(self.config["framework"]["mqtt_host"])
            mqtt = {"mqtt": {"configured": configured, "connected": configured and self.mqtt_works}} if self.has_mqtt else {}
            return 200, {
                "id": self.id, "project": self.project, "version": "1.0", "state": "online", "uptime_s": 99, "build_id": self.build,
                **mqtt,
            }  # fmt: skip
        if path.startswith("log"):
            data = b"".join(record(3, 0, 1000, t if isinstance(t, bytes) else bytes(4) + t.encode()) for t in self.lines)
            boot, _, at = path.partition("after=")[2].partition("-")
            at = int(at) if boot == f"{self.boot:08x}" else 0
            return 200, part(at, data[at:], boot=self.boot, build=self.build)
        if path == "schema":
            args = [{"name": "value", "type": "int", "help": "", "required": True}]
            return 200, {
                "settings": [{"key": "level", "type": "int", "help": "Level", "group": "app"}],
                "commands": [{"name": "echo", "help": "Echo", "args": args}],
            }
        if path == "config":
            for k, v in body.items():
                if k == "bad":
                    return 400, {"ok": False, "error": "unknown setting 'bad'"}
                self.config["framework" if k in ("name", "mqtt_host") else "app"][k] = v
            return 200, self.config
        if path == "cmd/echo":
            import time

            time.sleep(self.delay_cmd)
            try:
                return 200, {"ok": True, "result": {"value": int(body["value"])}}  # converts text, as a device does
            except ValueError:
                return 400, {"ok": False, "error": "value: expected int"}
        if path == "cmd/crash-info":
            if self.crash:
                return 200, {"ok": True, "result": self.crash}
            return 404, {"ok": False, "error": "no crash saved"}
        if path == "cmd/clear-coredump":
            self.crash = None
            return 200, {"ok": True, "result": {}}
        return 404, {"ok": False, "error": "unknown command"}

    def advertise(self) -> Zeroconf:
        zc = Zeroconf(interfaces=["127.0.0.1"])
        kind = "_esp-pet._tcp.local."
        props = {"id": self.id, "project": self.project, "version": "1.0", "state": "online", "api": "1"}
        zc.register_service(ServiceInfo(kind, f"{self.id}.{kind}", 80, addresses=[b"\x7f\0\0\1"], properties=props))
        return zc

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()
