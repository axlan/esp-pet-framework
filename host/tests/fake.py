"""A device's HTTP API, for testing without firmware."""

import http.server
import json
import threading

from zeroconf import ServiceInfo, Zeroconf


class FakeDevice:
    def __init__(self, id="proj-aabbcc", project="proj"):
        self.id, self.project = id, project
        self.config = {"framework": {"name": "", "mqtt_host": ""}, "app": {"level": 1}, "secrets": {"mqtt_pass": False}}
        self.requests = []
        self.delay_cmd = 0
        self.mqtt_works = True
        self.crash = None
        self.log = b"I (1) a: b\n"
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
            return 200, {
                "id": self.id, "project": self.project, "version": "1.0", "state": "online", "uptime_s": 99, "build_id": "0123456789abcdef",
                "mqtt": {"configured": configured, "connected": configured and self.mqtt_works},
            }  # fmt: skip
        if path.startswith("log"):
            at = int(path.partition("after=")[2] or 0)
            return 200, self.log[at:], {"X-Pet-Cursor": str(len(self.log)), "X-Pet-Lost": "0"}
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
