"""MQTT link for the PC simulator.

One TLS connection carries:
  - device light status/commands (d/<device>/up, d/<device>/down)
  - sysmon PC/VPS frames (sysmon/<role>/<host>/frame)
  - sysmon online/LWT JSON (sysmon/<role>/<host>/online)
"""

from __future__ import annotations

import json
import os
import queue
import ssl
import time
from pathlib import Path
from typing import Any

import paho.mqtt.client as mqtt


class MqttLink:
    def __init__(self, cfg: dict[str, Any], events: queue.Queue):
        self.cfg = cfg
        self.events = events
        self.broker = cfg["broker"]
        self.app_user = cfg["app"]
        self.device = cfg.get("device", "s3-0001")
        self.connected = False
        self.last_error = ""
        ca = self._resolve(self.broker.get("ca", ""))
        self.client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"kharon-pc-sim-{os.getpid()}",
        )
        self.client.username_pw_set(self.app_user["username"], self.app_user["password"])
        if ca:
            self.client.tls_set(ca_certs=ca, tls_version=ssl.PROTOCOL_TLS_CLIENT)
            self.client.tls_insecure_set(False)
        self.client.reconnect_delay_set(1, 10)
        self.client.max_queued_messages_set(64)
        self.client.on_connect = self._on_connect
        self.client.on_disconnect = self._on_disconnect
        self.client.on_message = self._on_message

    def _resolve(self, value: str) -> str:
        if not value:
            return ""
        p = Path(value)
        if not p.is_absolute():
            p = Path(__file__).resolve().parent / p
        return str(p.resolve()) if p.exists() else ""

    def start(self) -> None:
        try:
            self.client.connect_async(
                self.broker["host"], int(self.broker.get("port", 8883)), keepalive=30
            )
            self.client.loop_start()
        except Exception as exc:  # noqa: BLE001
            self.last_error = str(exc)
            self.events.put(("mqtt_status", {"connected": False, "error": str(exc)}))

    def stop(self) -> None:
        try:
            self.client.loop_stop()
            self.client.disconnect()
        except Exception:
            pass

    def _on_connect(self, client, userdata, flags, reason_code, properties=None):
        ok = int(getattr(reason_code, "value", reason_code)) == 0
        self.connected = ok
        self.last_error = "" if ok else str(reason_code)
        self.events.put(("mqtt_status", {"connected": ok, "error": self.last_error}))
        if ok:
            client.subscribe([
                (f"d/{self.device}/up", 0),
                ("sysmon/+/+/frame", 0),
                ("sysmon/+/+/online", 0),
                ("sysmon/+/+/services", 0),
            ])

    def _on_disconnect(self, client, userdata, flags, reason_code, properties=None):
        self.connected = False
        self.events.put(("mqtt_status", {
            "connected": False,
            "error": f"disconnect {reason_code}",
        }))

    def _on_message(self, client, userdata, msg):
        topic = msg.topic
        payload = bytes(msg.payload)
        if topic == f"d/{self.device}/up":
            try:
                state = json.loads(payload.decode("utf-8"))
            except Exception:
                return
            self.events.put(("light_state", state))
            return
        parts = topic.split("/")
        if len(parts) == 4 and parts[0] == "sysmon":
            role, host, kind = parts[1], parts[2], parts[3]
            if kind == "frame" and len(payload) == 96:
                self.events.put(("sysmon", {"role": role, "host": host, "frame": payload}))
            elif kind == "online":
                try:
                    data = json.loads(payload.decode("utf-8"))
                except Exception:
                    data = {}
                data["role"] = role
                data["host"] = host
                data["received"] = time.time()
                self.events.put(("sysmon_online", data))
            elif kind == "services":
                try:
                    data = json.loads(payload.decode("utf-8"))
                except Exception:
                    data = {}
                data["role"] = role
                data["host"] = host
                self.events.put(("services", data))

    def publish_light(self, command: dict[str, Any]) -> bool:
        if not self.connected:
            return False
        payload = json.dumps(command, ensure_ascii=False, separators=(",", ":"))
        self.client.publish(f"d/{self.device}/down", payload, qos=0, retain=False)
        return True
