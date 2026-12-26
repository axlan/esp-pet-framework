"""Announces firmware, and optionally hosts it."""

from __future__ import annotations

import http.server
import json
import socket
import threading

from .broker import Broker
from .errors import EspetError
from .image import Image


def topic(project: str) -> str:
    return f"pet/{project}/release"


def announce(broker: Broker, project: str, image: Image, url: str) -> dict:
    message = {"version": image.version, "url": url, "sha256": image.sha256}
    broker.publish(topic(project), json.dumps(message), retain=True)
    return message


def withdraw(broker: Broker, project: str) -> None:
    broker.publish(topic(project), "", retain=True)


def _route(towards: str) -> str:
    """This PC's address on the way to `towards`. Sends nothing."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect((towards, 9))
        return s.getsockname()[0]


def local_address(broker: str) -> str:
    """This PC's address as devices see it: on the broker's network or, when the
    broker runs on this PC, on the default route's."""
    try:
        address = _route(broker)
        if address.startswith("127."):
            address = _route("192.0.2.1")  # reserved for documentation, so never local
    except OSError as e:
        raise EspetError(f"cannot tell this PC's address, use --host: {e}") from e
    return address


class Server:
    """Serves one image, and nothing else."""

    def __init__(self, image: Image, name: str, port: int = 0, log=lambda _: None):
        path = f"/{name}"

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                if self.path != path:
                    self.send_error(404)
                    return
                log(f"{self.client_address[0]} is downloading {name}")
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(image.data)))
                self.end_headers()
                self.wfile.write(image.data)

            def log_message(self, *_) -> None:
                pass

        self.httpd = http.server.ThreadingHTTPServer(("", port), Handler)
        self.port = self.httpd.server_address[1]
        self.path = path
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def __enter__(self) -> Server:
        self.thread.start()
        return self

    def __exit__(self, *_) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()
