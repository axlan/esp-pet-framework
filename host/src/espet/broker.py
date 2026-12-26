"""Talks to devices through the MQTT broker."""

from __future__ import annotations

import json
import queue
import time
import uuid

import paho.mqtt.client as mqtt

from .errors import EspetError, NotFound, Rejected
from .settings import Mqtt


class Broker:
    def __init__(self, cfg: Mqtt, timeout: float = 5):
        if not cfg.host:
            raise EspetError("no MQTT broker configured: run `espet init` or set MQTT_HOSTNAME")
        self.messages: queue.Queue[tuple[str, bytes]] = queue.Queue()
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"espet-{uuid.uuid4().hex[:8]}")
        if cfg.user:
            self.client.username_pw_set(cfg.user, cfg.password or None)
        if cfg.tls:
            self.client.tls_set()
        self.client.on_message = lambda _c, _u, m: self.messages.put((m.topic, m.payload))
        result: queue.Queue = queue.Queue()
        self.client.on_connect = lambda _c, _u, _f, reason, _p: result.put(reason)
        subscribed: queue.Queue = queue.Queue()
        self.client.on_subscribe = lambda *_: subscribed.put(True)
        self._subscribed = subscribed
        where = f"{cfg.host}:{cfg.real_port}"
        try:
            self.client.connect(cfg.host, cfg.real_port, keepalive=30)
            self.client.loop_start()
            reason = result.get(timeout=timeout)
        except (OSError, queue.Empty) as e:
            self.close()
            raise NotFound(f"cannot reach the MQTT broker at {where}: {e or 'timeout'}") from e
        if reason.is_failure:
            self.close()
            raise EspetError(f"the MQTT broker at {where} refused the connection: {reason}")

    def close(self) -> None:
        self.client.disconnect()
        self.client.loop_stop()

    def __enter__(self) -> Broker:
        return self

    def __exit__(self, *_) -> None:
        self.close()

    def subscribe(self, *topics: str) -> None:
        self.client.subscribe([(t, 1) for t in topics])
        try:
            self._subscribed.get(timeout=5)
        except queue.Empty:
            raise NotFound("the MQTT broker did not answer") from None

    def publish(self, topic: str, payload: str, retain: bool = False) -> None:
        self.client.publish(topic, payload, qos=1, retain=retain).wait_for_publish(5)

    def collect(self, seconds: float) -> dict[str, dict]:
        """{device id: {"info": {...}, "online": bool}} from retained messages."""
        self.subscribe("pet/+/info", "pet/+/status")
        found: dict[str, dict] = {}
        deadline = time.monotonic() + seconds
        while (left := deadline - time.monotonic()) > 0:
            try:
                topic, payload = self.messages.get(timeout=left)
            except queue.Empty:
                break
            _, device, kind = topic.split("/", 2)
            entry = found.setdefault(device, {"info": {}, "online": False})
            if kind == "status":
                entry["online"] = payload == b"online"
            else:
                try:
                    entry["info"] = json.loads(payload)
                except ValueError:
                    pass
        return {k: v for k, v in found.items() if v["info"]}

    def cmd(self, device: str, name: str, args: dict | None = None, timeout: float = 8) -> dict:
        request = uuid.uuid4().hex[:8]
        answers = f"pet/{device}/resp"
        self.subscribe(answers)
        self.publish(f"pet/{device}/cmd/{name}", json.dumps({**(args or {}), "_id": request}))
        deadline = time.monotonic() + timeout
        while (left := deadline - time.monotonic()) > 0:
            try:
                topic, payload = self.messages.get(timeout=left)
                reply = json.loads(payload) if topic == answers else {}  # collect() subscribes to more
            except (queue.Empty, ValueError):
                continue
            if reply.get("_id") != request:
                continue
            if not reply["ok"]:
                raise Rejected(reply.get("error", "failed"))
            return reply.get("result", {})
        raise NotFound(f"{device} did not answer over MQTT")
