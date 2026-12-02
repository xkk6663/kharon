"""Optional real BLE source for the PC simulator (bleak).

The nRF side is unchanged: scan the NUS-family service, read SNAP, subscribe
TX notify, and reassemble the 96 B frames. If no board is present the UI simply
stays on the MQTT source.
"""

from __future__ import annotations

import asyncio
import queue
import sys
import threading
import time
from pathlib import Path

HOST_DIR = Path(__file__).resolve().parents[1] / "nrf52" / "sysmon_bridge" / "host"
sys.path.insert(0, str(HOST_DIR))
import sysmon_proto as proto  # noqa: E402

try:
    from bleak import BleakClient, BleakScanner
except Exception:  # noqa: BLE001
    BleakClient = None
    BleakScanner = None


class BleLink:
    def __init__(self, events: queue.Queue):
        self.events = events
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._loop: asyncio.AbstractEventLoop | None = None
        self._client = None
        self._asm = proto.Assembler(timeout_s=0.5)
        self._host = ""

    def start_scan(self) -> None:
        if BleakScanner is None:
            self.events.put(("ble_status", {"state": "unavailable",
                                            "error": "bleak 未安装"}))
            return
        if self._thread and self._thread.is_alive():
            return
        self._stop.clear()
        self._thread = threading.Thread(target=self._thread_main, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()

    def _put(self, state: str, **kwargs) -> None:
        data = {"state": state}
        data.update(kwargs)
        self.events.put(("ble_status", data))

    def _thread_main(self) -> None:
        self._loop = asyncio.new_event_loop()
        try:
            self._loop.run_until_complete(self._run())
        except Exception as exc:  # noqa: BLE001
            self._put("error", error=str(exc))
        finally:
            try:
                self._loop.close()
            except Exception:
                pass
            self._loop = None
            self._thread = None
            self._put("offline")

    async def _run(self) -> None:
        self._put("scanning")
        svc = proto.SVC_UUID.lower()
        device = await BleakScanner.find_device_by_filter(
            lambda _d, adv: any(u.lower() == svc for u in (adv.service_uuids or [])),
            timeout=8,
        )
        if device is None:
            self._put("no_device")
            return
        self._host = device.name or device.address
        self._put("connecting", host=self._host)
        client = BleakClient(device, disconnected_callback=self._on_disconnect)
        self._client = client
        try:
            await client.connect()
            mtu = getattr(client, "mtu_size", None)
            self._put("connected", host=self._host, mtu=mtu)
            # SNAP: 96 B 一次读。MTU 不够时 Android/Windows 可能截断，失败不影响 Notify。
            try:
                snap = await client.read_gatt_char(proto.SNAP_UUID)
                if len(snap) == proto.FRAME_LEN and proto.check(snap):
                    self.events.put(("sysmon_ble", {"host": self._host, "frame": bytes(snap)}))
            except Exception:
                pass
            await client.start_notify(proto.TX_UUID, self._on_notify)
            try:
                await client.write_gatt_char(proto.CMD_UUID, bytes([0x01, 0x01]), response=False)
            except Exception:
                pass
            while not self._stop.is_set():
                await asyncio.sleep(0.4)
        finally:
            try:
                await client.disconnect()
            except Exception:
                pass
            self._client = None

    def _on_notify(self, _sender, data: bytearray) -> None:
        frame = self._asm.feed(bytes(data), time.monotonic())
        if frame and proto.check(frame):
            self.events.put(("sysmon_ble", {"host": self._host, "frame": frame}))

    def _on_disconnect(self, _client) -> None:
        self._put("offline")

    def write_stride(self, stride: int) -> None:
        client = self._client
        loop = self._loop
        if client is None or loop is None or not loop.is_running():
            return
        value = max(1, min(10, int(stride)))
        try:
            asyncio.run_coroutine_threadsafe(
                client.write_gatt_char(proto.CMD_UUID, bytes([0x01, value]), response=False),
                loop,
            )
        except Exception:
            pass
