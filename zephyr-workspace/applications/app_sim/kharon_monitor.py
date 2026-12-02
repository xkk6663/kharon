"""Kharon Monitor — PC simulator for the three-page app.

Pages:
  1. 灯光：native color wheel + brightness/presets/pixels, MQTT d/<dev>/down
  2. PC：BLE + MQTT hybrid sysmon, 96 B frame from nice!nano / PC agent
  3. 云端：MQTT sysmon/vps frames (same 96 B format)

This is a test harness for the Android app design, not the final APK.
"""

from __future__ import annotations

import argparse
import colorsys
import json
import math
import os
import queue
import sys
import threading
import time
import tkinter as tk
from datetime import datetime
from pathlib import Path
from tkinter import ttk

from PIL import Image, ImageTk

APP_DIR = Path(__file__).resolve().parent
ROOT = APP_DIR.parents[1]
HOST_DIR = APP_DIR.parent / "nrf52" / "sysmon_bridge" / "host"
sys.path.insert(0, str(HOST_DIR))

import sysmon_proto as proto  # noqa: E402
from ble_link import BleLink  # noqa: E402
from mqtt_link import MqttLink  # noqa: E402

BG = "#0b0f14"
CARD = "#121820"
CARD2 = "#0d131a"
BORDER = "#232c38"
FG = "#e6edf3"
MUTED = "#8b949e"
BLUE = "#58a6ff"
GREEN = "#3fb950"
RED = "#f85149"
YELLOW = "#d29922"


def load_config(path: Path) -> dict:
    if not path.is_absolute():
        path = APP_DIR / path
    if not path.exists():
        return {}
    return json.loads(path.read_text(encoding="utf-8"))


def fmt_age(ts: float | None) -> str:
    if not ts:
        return "从未"
    age = max(0.0, time.time() - ts)
    if age < 1:
        return "刚刚"
    if age < 60:
        return f"{age:.1f}s 前"
    return f"{age/60:.1f} 分钟前"


def rgb_hex(rgb: tuple[int, int, int]) -> str:
    return "#%02X%02X%02X" % rgb


def hex_rgb(value: str) -> tuple[int, int, int]:
    value = value.strip().lstrip("#")
    if len(value) != 6:
        return (255, 0, 237)
    try:
        return int(value[0:2], 16), int(value[2:4], 16), int(value[4:6], 16)
    except ValueError:
        return (255, 0, 237)


def make_wheel(size: int) -> Image.Image:
    """Generate a smooth HSV wheel with white center (same visual as the web page)."""
    ss = size * 2
    img = Image.new("RGBA", (ss, ss), (0, 0, 0, 0))
    px = img.load()
    c = ss / 2.0
    radius = ss / 2.0 - 1.0
    for y in range(ss):
        for x in range(ss):
            dx, dy = x + 0.5 - c, y + 0.5 - c
            r = math.hypot(dx, dy)
            if r > radius:
                continue
            hue = (math.degrees(math.atan2(-dy, dx)) % 360.0) / 360.0
            sat = min(1.0, r / radius)
            rr, gg, bb = colorsys.hsv_to_rgb(hue, sat, 1.0)
            a = 255
            if r > radius - 1.5:
                a = int(255 * max(0.0, (radius - r) / 1.5))
            px[x, y] = (int(rr * 255), int(gg * 255), int(bb * 255), a)
    return img.resize((size, size), Image.LANCZOS)


class LightPage(tk.Frame):
    PRESETS = [
        ("暖光", "warm"), ("日落", "sunset"), ("海洋", "ocean"), ("森林", "forest"),
        ("派对", "party"), ("阅读", "reading"), ("夜空", "night"), ("全关", "off"),
    ]

    def __init__(self, master, app):
        super().__init__(master, bg=BG)
        self.app = app
        self._syncing = False
        self._rgb = (255, 0, 237)
        self._pending: dict | None = None
        self._pending_job = None
        self._wheel_size = 340
        self._wheel_radius = self._wheel_size / 2 - 2
        self._build()
        self._draw_wheel()

    def _build(self):
        outer = tk.Frame(self, bg=BG)
        outer.pack(fill="both", expand=True, padx=18, pady=14)

        title_row = tk.Frame(outer, bg=BG)
        title_row.pack(fill="x")
        tk.Label(title_row, text="灯光 / 智能家居", bg=BG, fg=FG,
                 font=("Segoe UI", 18, "bold")).pack(side="left")
        self.device_label = tk.Label(title_row, text="等待设备状态", bg=BG, fg=MUTED,
                                     font=("Segoe UI", 10))
        self.device_label.pack(side="right")

        body = tk.Frame(outer, bg=BG)
        body.pack(fill="both", expand=True, pady=(12, 0))

        left = tk.Frame(body, bg=BG)
        left.pack(side="left", fill="y")
        self.canvas = tk.Canvas(left, width=self._wheel_size, height=self._wheel_size,
                                bg=BG, highlightthickness=0, cursor="crosshair")
        self.canvas.pack()
        self.canvas.bind("<Button-1>", self._pick)
        self.canvas.bind("<B1-Motion>", self._pick)

        right = tk.Frame(body, bg=BG)
        right.pack(side="left", fill="both", expand=True, padx=(24, 0))

        swatch_row = tk.Frame(right, bg=BG)
        swatch_row.pack(fill="x")
        self.swatch = tk.Label(swatch_row, text="", bg=rgb_hex(self._rgb),
                               width=7, height=3, relief="flat")
        self.swatch.pack(side="left")
        info = tk.Frame(swatch_row, bg=BG)
        info.pack(side="left", padx=14)
        self.hex_label = tk.Label(info, text=rgb_hex(self._rgb), bg=BG, fg=FG,
                                  font=("Consolas", 20, "bold"))
        self.hex_label.pack(anchor="w")
        tk.Label(info, text="拖动色轮；命令走 MQTT d/s3-0001/down", bg=BG, fg=MUTED,
                 font=("Segoe UI", 9)).pack(anchor="w")

        self.power_var = tk.IntVar(value=1)
        power_row = tk.Frame(right, bg=BG)
        power_row.pack(fill="x", pady=(16, 0))
        self.power = tk.Checkbutton(power_row, text="总开关", variable=self.power_var,
                                    command=self._on_power, bg=BG, fg=FG,
                                    selectcolor=BG, activebackground=BG,
                                    activeforeground=FG, font=("Segoe UI", 11))
        self.power.pack(side="left")

        bright_row = tk.Frame(right, bg=BG)
        bright_row.pack(fill="x", pady=(4, 0))
        tk.Label(bright_row, text="总亮度", bg=BG, fg=MUTED, width=7,
                 anchor="w").pack(side="left")
        self.bright = tk.Scale(bright_row, from_=0, to=100, orient="horizontal",
                               bg=BG, fg=FG, troughcolor=BORDER, highlightthickness=0,
                               showvalue=True, command=self._on_bright)
        self.bright.set(100)
        self.bright.pack(side="left", fill="x", expand=True)

        preset_row = tk.Frame(right, bg=BG)
        preset_row.pack(fill="x", pady=(10, 0))
        for label, name in self.PRESETS:
            tk.Button(preset_row, text=label, bg="#1f6feb", fg="white",
                      activebackground="#388bfd", activeforeground="white",
                      relief="flat", bd=0, padx=8, pady=4,
                      command=lambda n=name: self._preset(n)).pack(side="left", padx=(0, 6))

        pixel_title = tk.Frame(right, bg=BG)
        pixel_title.pack(fill="x", pady=(18, 4))
        tk.Label(pixel_title, text="8 路像素", bg=BG, fg=FG,
                 font=("Segoe UI", 11, "bold")).pack(side="left")
        tk.Label(pixel_title, text="点击把当前颜色写到对应灯珠", bg=BG, fg=MUTED,
                 font=("Segoe UI", 9)).pack(side="left", padx=8)

        pixel_grid = tk.Frame(right, bg=BG)
        pixel_grid.pack(fill="x")
        self.pixel_buttons = []
        for i in range(8):
            b = tk.Button(pixel_grid, text=f"P{i+1}", bg=CARD2, fg=MUTED,
                          activebackground=CARD2, activeforeground=FG,
                          relief="flat", bd=0, width=8, pady=6,
                          command=lambda idx=i: self._pixel(idx))
            b.grid(row=i // 4, column=i % 4, padx=(0, 6), pady=(0, 6), sticky="ew")
            self.pixel_buttons.append(b)

        self.led48_label = tk.Label(right, text="IO48 -", bg=BG, fg=MUTED,
                                    font=("Segoe UI", 9))
        self.led48_label.pack(anchor="w", pady=(10, 0))
        self.rc_label = tk.Label(right, text="", bg=BG, fg=MUTED,
                                 font=("Segoe UI", 9))
        self.rc_label.pack(anchor="w")

    def _draw_wheel(self):
        img = make_wheel(self._wheel_size)
        self._wheel_img = ImageTk.PhotoImage(img)
        c = self._wheel_size / 2
        self.canvas.create_image(c, c, image=self._wheel_img)
        self._marker = self.canvas.create_oval(c - 7, c - 7, c + 7, c + 7,
                                               outline="white", width=2)

    def _pick(self, event):
        c = self._wheel_size / 2
        dx, dy = event.x - c, event.y - c
        r = math.hypot(dx, dy)
        if r > self._wheel_radius:
            return
        hue = (math.degrees(math.atan2(-dy, dx)) % 360.0) / 360.0
        sat = min(1.0, r / self._wheel_radius)
        rgb = colorsys.hsv_to_rgb(hue, sat, 1.0)
        self._rgb = (int(rgb[0] * 255), int(rgb[1] * 255), int(rgb[2] * 255))
        self._set_color_view(self._rgb, marker=(event.x, event.y))
        self._queue({"hex": rgb_hex(self._rgb)})

    def _set_color_view(self, rgb, marker=None):
        self._rgb = rgb
        hexv = rgb_hex(rgb)
        self.swatch.configure(bg=hexv)
        self.hex_label.configure(text=hexv)
        c = self._wheel_size / 2
        if marker is None:
            h, s, _v = colorsys.rgb_to_hsv(rgb[0] / 255, rgb[1] / 255, rgb[2] / 255)
            ang = h * 2 * math.pi
            r = s * self._wheel_radius
            x, y = c + r * math.cos(ang), c - r * math.sin(ang)
            marker = (x, y)
        self.canvas.coords(self._marker, marker[0] - 7, marker[1] - 7,
                           marker[0] + 7, marker[1] + 7)

    def _queue(self, command: dict):
        self._pending = command
        if self._pending_job is None:
            self._pending_job = self.after(120, self._flush_pending)

    def _flush_pending(self):
        self._pending_job = None
        if self._pending:
            cmd = self._pending
            self._pending = None
            self.app.publish_light(cmd)

    def _on_power(self):
        if self._syncing:
            return
        self._queue({"power": bool(self.power_var.get())})

    def _on_bright(self, value):
        if self._syncing:
            return
        self._queue({"bright": int(float(value))})

    def _preset(self, name: str):
        self.app.publish_light({"preset": name})

    def _pixel(self, idx: int):
        r, g, b = self._rgb
        self.app.publish_light({
            "pixel": idx, "r": r, "g": g, "b": b,
            "level": int(self.bright.get()),
        })

    def on_state(self, state: dict):
        self._syncing = True
        try:
            online = state.get("online")
            ver = state.get("ver", "?")
            rssi = state.get("rssi", "?")
            text = f"设备 {state.get('dev', '')} · {'在线' if online else '离线'} · v{ver}"
            if rssi != "?":
                text += f" · RSSI {rssi}"
            self.device_label.configure(text=text, fg=GREEN if online else RED)
            led = state.get("led") or {}
            if "power" in led:
                self.power_var.set(1 if led["power"] else 0)
            if "bright" in led:
                self.bright.set(int(led["bright"]))
            if "color" in led and isinstance(led["color"], list) and len(led["color"]) >= 3:
                self._set_color_view(tuple(int(x) for x in led["color"][:3]))
            pixels = led.get("pixels") or []
            for i, button in enumerate(self.pixel_buttons):
                if i < len(pixels):
                    px = pixels[i]
                    if px.get("on"):
                        button.configure(
                            bg=rgb_hex((px.get("r", 0), px.get("g", 0), px.get("b", 0))),
                            fg="#ffffff",
                        )
                    else:
                        button.configure(bg=CARD2, fg=MUTED)
                else:
                    button.configure(bg=CARD2, fg=MUTED)
            led48 = led.get("led48") or {}
            if led48:
                self.led48_label.configure(
                    text=f"IO48 {led48.get('mode', '-')} · {led48.get('bright', 0)}%"
                )
            self.rc_label.configure(text=f"rc={led.get('rc', '-')}")
        finally:
            self._syncing = False


class SysmonPage(tk.Frame):
    def __init__(self, master, app, role: str, title: str, allow_ble: bool = False):
        super().__init__(master, bg=BG)
        self.app = app
        self.role = role
        self.title_text = title
        self.allow_ble = allow_ble
        self.sources: dict[str, tuple[float, dict, str]] = {}
        self.online: dict[str, dict] = {}
        self.history: list[int] = []
        self.selected: str | None = None
        self._history_key = None
        self._last_frame_ts = 0.0
        self._last_host = ""
        self._ble_state = "off"
        self._services: dict = {}
        self._build()
        self.after(250, self._tick)

    def _build(self):
        outer = tk.Frame(self, bg=BG)
        outer.pack(fill="both", expand=True, padx=18, pady=14)

        head = tk.Frame(outer, bg=BG)
        head.pack(fill="x")
        tk.Label(head, text=self.title_text, bg=BG, fg=FG,
                 font=("Segoe UI", 18, "bold")).pack(side="left")
        self.badge = tk.Label(head, text="离线", bg=CARD2, fg=MUTED, padx=10, pady=3,
                              font=("Segoe UI", 9, "bold"))
        self.badge.pack(side="left", padx=10)
        self.host_label = tk.Label(head, text="", bg=BG, fg=MUTED, font=("Segoe UI", 9))
        self.host_label.pack(side="left")
        self.last_label = tk.Label(head, text="最后 从未", bg=BG, fg=MUTED,
                                   font=("Segoe UI", 9))
        self.last_label.pack(side="right")

        if self.allow_ble:
            self.ble_btn = tk.Button(head, text="扫描 BLE", bg="#1f6feb", fg="white",
                                     activebackground="#388bfd", activeforeground="white",
                                     relief="flat", bd=0, padx=10, pady=4,
                                     command=self._scan_ble)
            self.ble_btn.pack(side="right", padx=(0, 10))
            self.ble_label = tk.Label(head, text="BLE 未连接", bg=BG, fg=MUTED,
                                      font=("Segoe UI", 9))
            self.ble_label.pack(side="right", padx=(0, 10))

        cpu_card = tk.Frame(outer, bg=CARD, highlightbackground=BORDER, highlightthickness=1)
        cpu_card.pack(fill="x", pady=(12, 8))
        cpu_top = tk.Frame(cpu_card, bg=CARD)
        cpu_top.pack(fill="x", padx=12, pady=(10, 4))
        tk.Label(cpu_top, text="CPU", bg=CARD, fg=MUTED, font=("Segoe UI", 10)).pack(side="left")
        self.cpu_label = tk.Label(cpu_top, text="--", bg=CARD, fg=BLUE,
                                  font=("Consolas", 26, "bold"))
        self.cpu_label.pack(side="left", padx=10)
        self.cpu_hint = tk.Label(cpu_top, text="等待数据", bg=CARD, fg=MUTED,
                                  font=("Segoe UI", 9))
        self.cpu_hint.pack(side="left")
        self.chart = tk.Canvas(cpu_card, height=110, bg=CARD2, highlightthickness=0)
        self.chart.pack(fill="x", padx=12, pady=(4, 12))

        core_card = tk.Frame(outer, bg=CARD, highlightbackground=BORDER, highlightthickness=1)
        core_card.pack(fill="x", pady=(0, 8))
        tk.Label(core_card, text="核心", bg=CARD, fg=MUTED,
                 font=("Segoe UI", 10)).pack(anchor="w", padx=12, pady=(10, 0))
        self.cores_canvas = tk.Canvas(core_card, height=72, bg=CARD, highlightthickness=0)
        self.cores_canvas.pack(fill="x", padx=12, pady=(0, 10))

        mem_card = tk.Frame(outer, bg=CARD, highlightbackground=BORDER, highlightthickness=1)
        mem_card.pack(fill="x", pady=(0, 8))
        mem_top = tk.Frame(mem_card, bg=CARD)
        mem_top.pack(fill="x", padx=12, pady=(10, 4))
        tk.Label(mem_top, text="内存", bg=CARD, fg=MUTED, font=("Segoe UI", 10)).pack(side="left")
        self.mem_label = tk.Label(mem_top, text="--", bg=CARD, fg=FG, font=("Segoe UI", 10))
        self.mem_label.pack(side="right")
        self.mem_bar = tk.Canvas(mem_card, height=24, bg=CARD, highlightthickness=0)
        self.mem_bar.pack(fill="x", padx=12, pady=(0, 10))

        self.disk_card = tk.Frame(outer, bg=CARD, highlightbackground=BORDER, highlightthickness=1)
        self.disk_card.pack(fill="x", pady=(0, 8))
        tk.Label(self.disk_card, text="磁盘", bg=CARD, fg=MUTED,
                 font=("Segoe UI", 10)).pack(anchor="w", padx=12, pady=(10, 0))
        self.disks_box = tk.Frame(self.disk_card, bg=CARD)
        self.disks_box.pack(fill="x", padx=12, pady=(4, 10))
        self.disk_labels = []

        self.top_label = tk.Label(outer, text="Top1 -", bg=BG, fg=MUTED,
                                  font=("Segoe UI", 10))
        self.top_label.pack(anchor="w", pady=(2, 0))
        self.service_label = tk.Label(outer, text="", bg=BG, fg=MUTED,
                                      font=("Segoe UI", 9))
        self.service_label.pack(anchor="w", pady=(4, 0))

    def _scan_ble(self):
        self.app.ble.start_scan()

    def _on_stride(self, value):
        if self.app.ble:
            self.app.ble.write_stride(int(float(value)))

    def on_ble_status(self, data: dict):
        state = data.get("state", "")
        self._ble_state = state
        colors = {"connected": GREEN, "scanning": YELLOW, "connecting": YELLOW,
                  "offline": RED, "no_device": YELLOW, "error": RED,
                  "unavailable": RED}
        self.ble_label.configure(
            text=f"BLE {state}" + (f" · {data.get('host')}" if data.get("host") else ""),
            fg=colors.get(state, MUTED),
        )

    def on_frame(self, frame: bytes, source: str, host: str) -> None:
        try:
            data = proto.decode(frame)
        except Exception:
            return
        if not data.get("crc_ok"):
            return
        self.sources[source] = (time.time(), data, host or "unknown")

    def on_online(self, data: dict) -> None:
        if data.get("role") != self.role:
            return
        self.online[data.get("host", "")] = data

    def on_services(self, data: dict) -> None:
        if data.get("role") == self.role:
            self._services = data
            parts = []
            for key in ("mqtt", "http", "ota", "disk"):
                if key in data:
                    ok = bool(data[key])
                    parts.append(f"{key}={'OK' if ok else 'FAIL'}")
            self.service_label.configure(text="服务 " + " · ".join(parts) if parts else "")

    def _fresh(self, ts: float, seconds: float) -> bool:
        return bool(ts) and (time.time() - ts) <= seconds

    def _choose_source(self) -> str | None:
        mqtt_ts = self.sources.get("mqtt", (0, None, ""))[0]
        ble_ts = self.sources.get("ble", (0, None, ""))[0]
        demo_ts = self.sources.get("demo", (0, None, ""))[0]
        if self.allow_ble and self._fresh(ble_ts, 3.0):
            return "ble"
        if self._fresh(mqtt_ts, 5.0):
            return "mqtt"
        if self._fresh(demo_ts, 3.0):
            return "demo"
        return self.selected

    def _tick(self):
        source = self._choose_source()
        if source and source != self.selected:
            self.selected = source
            self.history.clear()
            self._history_key = None
        entry = self.sources.get(source or "", None)
        now = time.time()
        if entry:
            ts, data, host = entry
            self._last_frame_ts = ts
            self._last_host = host
            key = (source, data.get("seq"), int(ts * 10))
            if key != self._history_key:
                self._history_key = key
                self.history.append(0 if data.get("cpu_total", 0) >= 100 else data.get("cpu_total", 0))
                if len(self.history) > 60:
                    self.history.pop(0)
            self._refresh(data, source, host, now)
        else:
            self._offline()
        self.after(250, self._tick)

    def _offline(self):
        self.badge.configure(text="离线", fg=RED, bg=CARD2)
        self.cpu_label.configure(text="--")
        self.cpu_hint.configure(text="无 MQTT 帧")
        self.last_label.configure(text="最后 从未")
        self.host_label.configure(text="")
        self.mem_label.configure(text="--")
        self.top_label.configure(text="Top1 -")
        self.chart.delete("all")
        self.cores_canvas.delete("all")
        self.mem_bar.delete("all")

    def _refresh(self, data: dict, source: str, host: str, now: float):
        fresh = self._fresh(self._last_frame_ts, 3.0 if source == "ble" else 6.0)
        online_json = self.online.get(host, {})
        online = fresh and bool(online_json.get("online", True)) if online_json else fresh
        if source == "demo":
            online = fresh
        if online:
            self.badge.configure(text={"ble": "BLE", "mqtt": "MQTT", "demo": "演示"}.get(source, source),
                                 fg=GREEN, bg="#12351d")
        else:
            self.badge.configure(text="离线", fg=RED, bg=CARD2)
        self.last_label.configure(text=f"最后 {fmt_age(self._last_frame_ts)}")
        self.host_label.configure(text=host)

        cpu = data.get("cpu_total", 0)
        stale = cpu >= 0xFF
        self.cpu_label.configure(text="--" if stale else f"{cpu}%",
                                 fg=YELLOW if stale else BLUE)
        self.cpu_hint.configure(
            text="PC agent 未运行" if stale else f"{len(data.get('cores', []))} 核 · seq {data.get('seq')}",
            fg=YELLOW if stale else MUTED,
        )
        self._draw_chart()
        self._draw_cores(data.get("cores", []))
        mem_used = data.get("mem_used_kb", 0) / (1024 * 1024)
        mem_total = data.get("mem_total_kb", 0) / (1024 * 1024)
        pct = int(mem_used / mem_total * 100) if mem_total else 0
        self.mem_label.configure(text=f"{mem_used:.1f} / {mem_total:.1f} GB · {pct}%")
        self._draw_mem(pct)
        self._draw_disks(data.get("disks", []))
        self.top_label.configure(
            text=f"Top1  {data.get('top1_name') or '-'}  {data.get('top1_pct', 0)}%"
        )

    def _draw_chart(self):
        w = max(10, self.chart.winfo_width())
        h = max(10, self.chart.winfo_height())
        self.chart.delete("all")
        for i in range(5):
            y = (h - 1) * i / 4
            self.chart.create_line(0, y, w, y, fill="#263241")
        if len(self.history) < 2:
            return
        n = 60
        dx = (w - 1) / (n - 1)
        pts = []
        for i, v in enumerate(self.history):
            x = i * dx
            y = (h - 1) - (min(100, max(0, v)) / 100) * (h - 1)
            pts.extend([x, y])
        self.chart.create_line(*pts, fill=BLUE, width=2, smooth=False)
        self.chart.create_text(w - 8, 8, text="60s", anchor="ne", fill=MUTED,
                               font=("Segoe UI", 8))

    def _draw_cores(self, cores: list):
        w = max(10, self.cores_canvas.winfo_width())
        h = max(10, self.cores_canvas.winfo_height())
        self.cores_canvas.delete("all")
        n = max(1, len(cores))
        gap = 8
        bw = max(8, (w - gap * (n - 1)) / n)
        for i, v in enumerate(cores):
            x0 = i * (bw + gap)
            self.cores_canvas.create_rectangle(x0, 12, x0 + bw, h - 16, outline=BORDER)
            fh = max(0, min(100, int(v)) / 100) * (h - 28)
            self.cores_canvas.create_rectangle(x0, h - 16 - fh, x0 + bw, h - 16,
                                               fill=GREEN, outline="")
            self.cores_canvas.create_text(x0 + bw / 2, 6, text=f"C{i} {int(v)}%",
                                          fill=MUTED, font=("Segoe UI", 8), anchor="n")

    def _draw_mem(self, pct: int):
        w = max(10, self.mem_bar.winfo_width())
        h = max(10, self.mem_bar.winfo_height())
        self.mem_bar.delete("all")
        self.mem_bar.create_rectangle(0, 8, w, h - 8, outline=BORDER)
        self.mem_bar.create_rectangle(0, 8, w * min(100, pct) / 100, h - 8, fill=BLUE, outline="")

    def _draw_disks(self, disks: list):
        for label in self.disk_labels:
            label.destroy()
        self.disk_labels = []
        if not disks:
            label = tk.Label(self.disks_box, text="无数据", bg=CARD, fg=MUTED)
            label.pack(anchor="w")
            self.disk_labels.append(label)
            return
        for i, d in enumerate(disks[:4]):
            total = d.get("total_mb", 0)
            free = d.get("free_mb", 0)
            pct = int((total - free) / total * 100) if total else 0
            label = tk.Label(self.disks_box, bg=CARD, fg=FG,
                             text=f"卷 {i + 1}  {free/1024:.1f} GB 可用 · 已用 {pct}%")
            label.pack(anchor="w")
            self.disk_labels.append(label)


class DemoFeed:
    def __init__(self, events: queue.Queue):
        self.events = events
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        self._thread.start()

    def stop(self):
        self._stop.set()

    def _run(self):
        seq = 0
        t0 = time.monotonic()
        while not self._stop.is_set():
            t = time.monotonic() - t0
            for role, host in (("pc", "demo-pc"), ("vps", "demo-vps")):
                base = 18 + 12 * math.sin(t / 3 + (0 if role == "pc" else 1))
                cores = [max(0, min(100, int(base + 9 * math.sin(t + i)))) for i in range(8)]
                frame = proto.encode(
                    seq=seq, uptime_s=int(t), cpu_total=int(base),
                    cores=cores,
                    mem_used_kb=int((5.2 + 1.5 * math.sin(t / 4)) * 1024 * 1024),
                    mem_total_kb=16 * 1024 * 1024, swap_used_kb=0,
                    disks=[(120000 + int(5000 * math.sin(t)), 512000), (40000, 256000)],
                    top1_pct=8, top1_name="python.exe" if role == "pc" else "nginx",
                )
                self.events.put(("sysmon", {
                    "role": role, "host": host, "frame": frame, "source": "demo",
                }))
                self.events.put(("sysmon_online", {
                    "role": role, "host": host, "online": True,
                    "ts": int(time.time()), "received": time.time(),
                }))
            seq += 1
            time.sleep(1)


class App:
    def __init__(self, root, cfg: dict, args):
        self.root = root
        self.cfg = cfg
        self.args = args
        self.events: queue.Queue = queue.Queue()
        self.mqtt: MqttLink | None = None
        self.ble = BleLink(self.events)
        self.demo = DemoFeed(self.events) if args.demo else None
        self._build()
        if cfg and not args.no_mqtt:
            try:
                self.mqtt = MqttLink(cfg, self.events)
                self.mqtt.start()
            except Exception as exc:  # noqa: BLE001
                self.set_status(f"MQTT 初始化失败：{exc}", RED)
        else:
            self.set_status("MQTT 未启用（演示模式）" if args.demo else "MQTT 未配置", YELLOW)
        if self.demo:
            self.demo.start()
        self.root.after(50, self._drain)
        self.root.protocol("WM_DELETE_WINDOW", self._close)
        if args.smoke_test:
            self.root.after(2600, self._finish_smoke)

    def _build(self):
        self.root.title("Kharon Monitor — PC 仿真")
        self.root.geometry("1120x780")
        self.root.configure(bg=BG)
        style = ttk.Style(self.root)
        try:
            style.theme_use("clam")
        except Exception:
            pass
        style.configure("Dark.TNotebook", background=BG, borderwidth=0)
        style.configure("Dark.TNotebook.Tab", background=CARD, foreground=MUTED,
                        padding=(20, 9), font=("Segoe UI", 10, "bold"))
        style.map("Dark.TNotebook.Tab", background=[("selected", CARD2)],
                  foreground=[("selected", FG)])

        header = tk.Frame(self.root, bg=CARD, height=58)
        header.pack(fill="x", side="top")
        tk.Label(header, text="KHARON MONITOR", bg=CARD, fg=FG,
                 font=("Segoe UI", 16, "bold")).pack(side="left", padx=18, pady=14)
        tk.Label(header, text="PC 仿真 · 三页远程监视器", bg=CARD, fg=MUTED,
                 font=("Segoe UI", 9)).pack(side="left", padx=(0, 16))
        self.status = tk.Label(header, text="就绪", bg=CARD, fg=MUTED,
                               anchor="w", font=("Segoe UI", 9))
        self.status.pack(side="left")
        self.mqtt_dot = tk.Label(header, text="● MQTT 未连接", bg=CARD, fg=RED,
                                 font=("Segoe UI", 9))
        self.mqtt_dot.pack(side="right", padx=18)

        self.notebook = ttk.Notebook(self.root, style="Dark.TNotebook")
        self.notebook.pack(fill="both", expand=True)
        self.light = LightPage(self.notebook, self)
        self.pc = SysmonPage(self.notebook, self, "pc", "PC 资源监视", allow_ble=True)
        self.cloud = SysmonPage(self.notebook, self, "vps", "云端资源监视")
        self.notebook.add(self.light, text="灯光")
        self.notebook.add(self.pc, text="PC")
        self.notebook.add(self.cloud, text="云端")
        if self.args.tab:
            self.notebook.select({"light": 0, "pc": 1, "cloud": 2}[self.args.tab])

    def publish_light(self, command: dict):
        if self.mqtt is None:
            self.set_status("MQTT 未连接，灯光命令未发送", YELLOW)
            return
        if not self.mqtt.publish_light(command):
            self.set_status("MQTT 未连接，灯光命令未发送", YELLOW)

    def set_status(self, text: str, color: str = MUTED):
        self.status.configure(text=text, fg=color)

    def _drain(self):
        try:
            while True:
                kind, payload = self.events.get_nowait()
                if kind == "mqtt_status":
                    ok = payload.get("connected")
                    self.mqtt_dot.configure(
                        text="● MQTT 在线" if ok else "● MQTT 断开",
                        fg=GREEN if ok else RED,
                    )
                    if not ok and payload.get("error"):
                        self.set_status("MQTT: " + payload["error"], RED)
                elif kind == "light_state":
                    self.light.on_state(payload)
                    self.set_status("灯光状态已同步", MUTED)
                elif kind == "sysmon":
                    role = payload.get("role")
                    host = payload.get("host", "")
                    frame = payload.get("frame")
                    page = self.pc if role == "pc" else (self.cloud if role == "vps" else None)
                    if page:
                        page.on_frame(frame, payload.get("source", "mqtt"), host)
                elif kind == "sysmon_ble":
                    self.pc.on_frame(payload["frame"], "ble", payload.get("host", ""))
                elif kind == "sysmon_online":
                    page = self.pc if payload.get("role") == "pc" else self.cloud
                    page.on_online(payload)
                elif kind == "services":
                    page = self.pc if payload.get("role") == "pc" else self.cloud
                    page.on_services(payload)
                elif kind == "ble_status":
                    self.pc.on_ble_status(payload)
                    state = payload.get("state")
                    if state == "connected":
                        self.set_status(f"BLE 已连接 {payload.get('host', '')}", GREEN)
                    elif state == "scanning":
                        self.set_status("BLE 扫描中…", YELLOW)
                    elif state in ("no_device", "offline", "error", "unavailable"):
                        self.set_status(f"BLE {state}: {payload.get('error', '')}", YELLOW)
        except queue.Empty:
            pass
        self.root.after(50, self._drain)

    def _finish_smoke(self):
        if self.args.screenshot:
            self.root.update_idletasks()
            self.root.attributes("-topmost", True)
            self.root.lift()
            self.root.focus_force()
            self.root.update()
            time.sleep(0.25)
            self.root.update()
            from PIL import ImageGrab
            screen = ImageGrab.grab()
            sx = screen.width / max(1, self.root.winfo_screenwidth())
            sy = screen.height / max(1, self.root.winfo_screenheight())
            x, y = self.root.winfo_rootx(), self.root.winfo_rooty()
            w, h = self.root.winfo_width(), self.root.winfo_height()
            path = Path(self.args.screenshot)
            if not path.is_absolute():
                path = APP_DIR / path
            path.parent.mkdir(parents=True, exist_ok=True)
            box = (int(x * sx), int(y * sy), int((x + w) * sx), int((y + h) * sy))
            screen.crop(box).save(path)
            print(f"screenshot: {path}")
        self._close()

    def _close(self):
        if self.demo:
            self.demo.stop()
        if self.mqtt:
            self.mqtt.stop()
        self.ble.stop()
        self.root.destroy()


def main() -> int:
    ap = argparse.ArgumentParser(description="Kharon Monitor PC simulator")
    ap.add_argument("--config", default="monitor_config.json")
    ap.add_argument("--demo", action="store_true", help="注入 PC/云端演示帧")
    ap.add_argument("--no-mqtt", action="store_true")
    ap.add_argument("--smoke-test", action="store_true", help="构建 UI 后自动退出")
    ap.add_argument("--screenshot", help="smoke-test 时保存窗口截图")
    ap.add_argument("--tab", choices=("light", "pc", "cloud"), default="light")
    args = ap.parse_args()
    cfg = load_config(Path(args.config))
    root = tk.Tk()
    App(root, cfg, args)
    root.mainloop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
