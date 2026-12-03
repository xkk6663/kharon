"""sysmon_agent — PC 侧采集与串口下发（1 Hz）

用法：
    python sysmon_agent.py --list                 # 列出串口设备（含 VID/PID）
    python sysmon_agent.py --port COM7            # 指定口
    python sysmon_agent.py                        # 自动按 VID/PID 找板子
    python sysmon_agent.py --dry-run --frames 5   # 只打印不写串口（无板子时可跑）

依赖：psutil、pyserial（pip install psutil pyserial）
"""

import argparse
import ctypes
import hashlib
import hmac
import json
import os
import socket
import ssl
import subprocess
import sys
import time
import threading
from pathlib import Path

import sysmon_proto as proto

VID = 0x2FE3   # 与固件 src/main.c 的 SYSMON_USBD_VID 一致
PID = 0x0001
PID_ALT = 0x0004  # Zephyr 4.x usbd CDC 在当前板上实际枚举的 PID
PID_HID = 0x0006  # CDC + 键盘/鼠标 HID 复合固件
PRODUCT_HINT = "nice!nano sysmon"
BAUD = 921600  # 固件侧 CDC 不看波特率，这里只是让驱动别报错


class _KEYBDINPUT(ctypes.Structure):
    _fields_ = [
        ("wVk", ctypes.c_ushort),
        ("wScan", ctypes.c_ushort),
        ("dwFlags", ctypes.c_ulong),
        ("time", ctypes.c_ulong),
        ("dwExtraInfo", ctypes.c_ulonglong),
    ]


class _MOUSEINPUT(ctypes.Structure):
    _fields_ = [
        ("dx", ctypes.c_long),
        ("dy", ctypes.c_long),
        ("mouseData", ctypes.c_ulong),
        ("dwFlags", ctypes.c_ulong),
        ("time", ctypes.c_ulong),
        ("dwExtraInfo", ctypes.c_ulonglong),
    ]


class _HARDWAREINPUT(ctypes.Structure):
    _fields_ = [
        ("uMsg", ctypes.c_ulong),
        ("wParamL", ctypes.c_ushort),
        ("wParamH", ctypes.c_ushort),
    ]


class _INPUTUNION(ctypes.Union):
    _fields_ = [("mi", _MOUSEINPUT), ("ki", _KEYBDINPUT), ("hi", _HARDWAREINPUT)]


class _INPUT(ctypes.Structure):
    _fields_ = [("type", ctypes.c_ulong), ("u", _INPUTUNION)]


class PcCommandHandler:
    """手机 MQTT 下行命令的白名单执行器。

    命令必须带 id/cmd/arg/ts/nonce/sig；sig = HMAC-SHA256(cmd_key,
    "id|cmd|arg|ts|nonce")。时间戳窗口 ±90 秒，nonce 只接受一次。
    """

    ALLOWED = {
        "ping",
        "lock",
        "mute",
        "vol_up",
        "vol_down",
        "shutdown",
        "restart",
        "cancel_shutdown",
        "open",
        "type",
    }
    TS_WINDOW = 90
    VK_VOLUME_MUTE = 0xAD
    VK_VOLUME_DOWN = 0xAE
    VK_VOLUME_UP = 0xAF

    def __init__(self, key_hex: str, allowed_apps: dict | None = None):
        self.key = bytes.fromhex(key_hex)
        self.allowed_apps = dict(allowed_apps or {})
        self._nonces: dict[str, float] = {}
        self._lock = threading.Lock()

    @staticmethod
    def _canonical(cmd_id: str, cmd: str, arg: str, ts: int, nonce: str) -> bytes:
        return f"{cmd_id}|{cmd}|{arg}|{ts}|{nonce}".encode("utf-8")

    def _reply(self, cmd_id: str, cmd: str, ok: bool, msg: str) -> dict:
        return {
            "v": 1,
            "type": "ack",
            "id": cmd_id,
            "cmd": cmd,
            "ok": bool(ok),
            "msg": msg,
            "ts": int(time.time()),
        }

    def handle(self, payload: bytes) -> dict:
        cmd_id = ""
        cmd = ""
        try:
            obj = json.loads(payload.decode("utf-8"))
        except Exception:
            return self._reply("", "", False, "bad json")

        try:
            cmd_id = str(obj.get("id") or "")
            cmd = str(obj.get("cmd") or "")
            arg = obj.get("arg")
            arg_text = "" if arg is None else str(arg)
            ts = int(obj.get("ts"))
            nonce = str(obj.get("nonce") or "")
            sig = str(obj.get("sig") or "").lower()
        except Exception:
            return self._reply(cmd_id, cmd, False, "bad fields")

        if not (0 < len(cmd_id) <= 64) or cmd not in self.ALLOWED:
            return self._reply(cmd_id, cmd, False, "command not allowed")
        if not (8 <= len(nonce) <= 64) or len(sig) != 64:
            return self._reply(cmd_id, cmd, False, "bad nonce/sig")
        if abs(time.time() - ts) > self.TS_WINDOW:
            return self._reply(cmd_id, cmd, False, "timestamp expired")

        expected = hmac.new(
            self.key, self._canonical(cmd_id, cmd, arg_text, ts, nonce),
            hashlib.sha256).hexdigest()
        if not hmac.compare_digest(expected, sig):
            return self._reply(cmd_id, cmd, False, "bad signature")

        now = time.time()
        with self._lock:
            self._nonces = {
                n: t for n, t in self._nonces.items()
                if now - t < self.TS_WINDOW * 2
            }
            if nonce in self._nonces:
                return self._reply(cmd_id, cmd, False, "replay rejected")
            self._nonces[nonce] = now

        try:
            msg = self._execute(cmd, arg_text)
            return self._reply(cmd_id, cmd, True, msg)
        except Exception as e:
            return self._reply(cmd_id, cmd, False, f"execute failed: {e}")

    def _execute(self, cmd: str, arg: str) -> str:
        if cmd == "ping":
            return "pong"
        if cmd == "lock":
            if not ctypes.windll.user32.LockWorkStation():
                raise RuntimeError("LockWorkStation failed")
            return "locked"
        if cmd in ("mute", "vol_up", "vol_down"):
            vk = {
                "mute": self.VK_VOLUME_MUTE,
                "vol_down": self.VK_VOLUME_DOWN,
                "vol_up": self.VK_VOLUME_UP,
            }[cmd]
            count = 1 if cmd == "mute" else 5
            for _ in range(count):
                ctypes.windll.user32.keybd_event(vk, 0, 0, 0)
                ctypes.windll.user32.keybd_event(vk, 0, 2, 0)
                time.sleep(0.03)
            return {"mute": "mute toggled", "vol_up": "volume +5",
                    "vol_down": "volume -5"}[cmd]
        if cmd == "cancel_shutdown":
            r = subprocess.run(["shutdown.exe", "/a"],
                               capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(r.stderr.strip() or r.stdout.strip())
            return "shutdown cancelled"
        if cmd in ("shutdown", "restart"):
            flag = "/s" if cmd == "shutdown" else "/r"
            subprocess.Popen(["shutdown.exe", flag, "/t", "30"],
                             close_fds=True)
            return "shutdown in 30s" if cmd == "shutdown" else "restart in 30s"
        if cmd == "open":
            exe = self.allowed_apps.get(arg)
            if not exe:
                raise RuntimeError("app not allowed")
            subprocess.Popen([exe], close_fds=True)
            return f"opened {arg}"
        if cmd == "type":
            return self._type_text(arg)
        raise RuntimeError("unhandled command")

    @staticmethod
    def _type_text(text: str) -> str:
        """把 UTF-8 文本按 Unicode 码点注入当前前台窗口，支持中文。"""
        if not text:
            return "nothing to type"
        if len(text) > 2000:
            raise RuntimeError("text too long (max 2000 chars)")

        user32 = ctypes.windll.user32
        key_up = 0x0002
        unicode_flag = 0x0004

        def send(events: list[_INPUT]) -> None:
            if not events:
                return
            batch = (_INPUT * len(events))(*events)
            sent = user32.SendInput(len(events), batch, ctypes.sizeof(_INPUT))
            if sent != len(events):
                raise RuntimeError(f"SendInput failed ({sent}/{len(events)})")

        def unicode_event(code: int, flags: int) -> _INPUT:
            ev = _INPUT()
            ev.type = 1  # INPUT_KEYBOARD
            ev.u.ki.wVk = 0
            ev.u.ki.wScan = code & 0xFFFF
            ev.u.ki.dwFlags = unicode_flag | flags
            ev.u.ki.time = 0
            ev.u.ki.dwExtraInfo = 0
            return ev

        def vk_event(vk: int, flags: int) -> _INPUT:
            ev = _INPUT()
            ev.type = 1
            ev.u.ki.wVk = vk
            ev.u.ki.wScan = 0
            ev.u.ki.dwFlags = flags
            ev.u.ki.time = 0
            ev.u.ki.dwExtraInfo = 0
            return ev

        for ch in text:
            if ch == "\n":
                send([vk_event(0x0D, 0), vk_event(0x0D, key_up)])
                continue
            if ch == "\r":
                continue
            if ch == "\t":
                send([vk_event(0x09, 0), vk_event(0x09, key_up)])
                continue
            raw = ch.encode("utf-16-le")
            for off in range(0, len(raw), 2):
                code = raw[off] | (raw[off + 1] << 8)
                if code == 0:
                    continue
                send([unicode_event(code, 0), unicode_event(code, key_up)])
            time.sleep(0.001)
        return f"typed {len(text)} chars"


class MqttUplink:
    """把同一份 96 B 帧同时发到 MQTT，供手机远程查看。

    topic:
      sysmon/<role>/<host_id>/frame   96 B raw（retained，最后一帧）
      sysmon/<role>/<host_id>/online  JSON（retained + LWT）
    """

    def __init__(self, cfg: dict, cmd_handler: PcCommandHandler | None = None):
        import paho.mqtt.client as mqtt

        self.mqtt = mqtt
        self.role = cfg["role"]
        self.host_id = cfg["host_id"]
        self.topic_frame = f"sysmon/{self.role}/{self.host_id}/frame"
        self.topic_online = f"sysmon/{self.role}/{self.host_id}/online"
        self.topic_cmd = f"sysmon/{self.role}/{self.host_id}/cmd"
        self.topic_ack = f"sysmon/{self.role}/{self.host_id}/ack"
        self.cmd_handler = cmd_handler
        self.ca = cfg.get("ca")
        self.connected = False
        self.client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"sysmon-{self.role}-{self.host_id}-{os.getpid()}",
        )
        self.client.username_pw_set(cfg["user"], cfg["password"])
        if self.ca:
            self.client.tls_set(
                ca_certs=str(Path(self.ca).resolve()),
                tls_version=ssl.PROTOCOL_TLS_CLIENT,
            )
        self.client.will_set(
            self.topic_online,
            json.dumps({"online": False, "ts": int(time.time()), "host": self.host_id}),
            qos=1,
            retain=True,
        )
        self.client.reconnect_delay_set(min_delay=1, max_delay=10)
        self.client.on_connect = self._on_connect
        self.client.on_disconnect = self._on_disconnect
        self.client.on_message = self._on_message
        self.host = cfg["host"]
        self.port = int(cfg.get("port", 8883))

    def start(self) -> None:
        print(f"[mqtt] {self.host}:{self.port} {self.role}/{self.host_id}")
        self.client.connect_async(self.host, self.port, keepalive=30)
        self.client.loop_start()

    def _online_payload(self, online: bool) -> bytes:
        return json.dumps({
            "online": online,
            "ts": int(time.time()),
            "host": self.host_id,
            "role": self.role,
            "pid": os.getpid(),
        }, ensure_ascii=False).encode("utf-8")

    def _on_connect(self, client, userdata, flags, reason_code, properties=None):
        self.connected = int(getattr(reason_code, "value", reason_code)) == 0
        if self.connected:
            client.publish(self.topic_online, self._online_payload(True), qos=1, retain=True)
            if self.cmd_handler is not None:
                client.subscribe(self.topic_cmd, qos=1)
                print(f"[mqtt] connected, frame -> {self.topic_frame}, cmd <- {self.topic_cmd}")
            else:
                print(f"[mqtt] connected, frame -> {self.topic_frame}")
        else:
            print(f"[mqtt] connect failed: {reason_code}", file=sys.stderr)

    def _on_disconnect(self, client, userdata, flags, reason_code, properties=None):
        self.connected = False
        if int(getattr(reason_code, "value", reason_code)) != 0:
            print(f"[mqtt] disconnected: {reason_code}", file=sys.stderr)

    def _on_message(self, client, userdata, msg):
        if msg.topic != self.topic_cmd or self.cmd_handler is None:
            return
        try:
            ack = self.cmd_handler.handle(msg.payload)
        except Exception as e:
            ack = {"v": 1, "type": "ack", "id": "", "cmd": "", "ok": False,
                   "msg": f"handler failed: {e}", "ts": int(time.time())}
        self.client.publish(
            self.topic_ack,
            json.dumps(ack, ensure_ascii=False).encode("utf-8"),
            qos=1, retain=False,
        )
        print(f"[cmd] {ack.get('cmd')} ok={ack.get('ok')} {ack.get('msg')}")

    def publish_frame(self, frame: bytes) -> None:
        if self.connected:
            self.client.publish(self.topic_frame, frame, qos=0, retain=True)

    def stop(self) -> None:
        if self.connected:
            self.client.publish(self.topic_online, self._online_payload(False), qos=1, retain=True)
            time.sleep(0.2)
        self.client.loop_stop()
        self.client.disconnect()



class SerialCommandBridge:
    """把 nRF 通过 CDC 发来的 `KCMD <json>` 交给 PcCommandHandler。

    这是 BLE 近场控制的 PC 侧落点：手机 → nRF CMD → USB CDC → 这里。
    回包写 `KACK <json>\n`，nRF 再 Notify 到手机的 ACK 特征值。
    """

    def __init__(self, port, handler: PcCommandHandler):
        self.port = port
        self.handler = handler
        self._stop = threading.Event()
        self._thread = None

    def start(self) -> None:
        self._thread = threading.Thread(target=self._loop, daemon=True,
                                        name="kharon-serial-cmd")
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()

    def _loop(self) -> None:
        buf = bytearray()
        while not self._stop.is_set():
            try:
                data = self.port.read(128)
            except Exception:
                break
            if not data:
                continue
            buf.extend(data)
            while b"\n" in buf:
                line, _, rest = buf.partition(b"\n")
                buf = bytearray(rest)
                line = line.rstrip(b"\r")
                if not line.startswith(b"KCMD "):
                    if line:
                        print(f"[serial] {line!r}", file=sys.stderr)
                    continue
                try:
                    ack = self.handler.handle(line[5:])
                    if not ack.get("ok") and ack.get("msg") == "bad json":
                        print(f"[ble-cmd] raw KCMD: {line[:180]!r}",
                              file=sys.stderr)
                except Exception as e:
                    ack = {"v": 1, "type": "ack", "id": "", "cmd": "",
                           "ok": False, "msg": f"handler failed: {e}",
                           "ts": int(time.time())}
                payload = (b"KACK " +
                           json.dumps(ack, ensure_ascii=False).encode("utf-8") +
                           b"\n")
                try:
                    self.port.write(payload)
                except Exception as e:
                    print(f"[ble-cmd] ack write failed: {e}", file=sys.stderr)
                print(f"[ble-cmd] {ack.get('cmd')} ok={ack.get('ok')} "
                      f"{ack.get('msg')}")
            if len(buf) > 2048:
                buf.clear()  # 垃圾流保护；正常 ACK 行远小于这个长度


class LockedSerial:
    """sample_loop 和命令线程共用一个 CDC，读写都串行化，避免字节交错。"""

    def __init__(self, port):
        self.port = port
        self.lock = threading.RLock()

    def write(self, data) -> None:
        with self.lock:
            self.port.write(data)

    def read(self, size: int = 1):
        with self.lock:
            return self.port.read(size)

    def close(self) -> None:
        with self.lock:
            self.port.close()


def find_port(explicit: str | None) -> str | None:
    if explicit:
        return explicit
    try:
        from serial.tools import list_ports
    except ImportError:
        print("缺少 pyserial：pip install pyserial", file=sys.stderr)
        return None

    ports = list(list_ports.comports())
    for p in ports:
        if p.vid == VID and p.pid in (PID, PID_ALT, PID_HID):
            return p.device
    for p in ports:
        if PRODUCT_HINT in (p.description or "") or PRODUCT_HINT in (p.product or ""):
            return p.device
    return None


def list_ports() -> None:
    from serial.tools import list_ports as lp
    for p in lp.comports():
        print(f"{p.device:12s} vid={p.vid} pid={p.pid} {p.description}")


def sample_loop(port, hz: float, max_frames: int | None, save=None,
                uplink: MqttUplink | None = None, quiet: bool = False) -> None:
    import psutil

    period = 1.0 / hz
    t0 = time.monotonic()
    seq = 0

    # 首次调用恒为 0，先空采一次丢掉（进程 CPU% 也要先"热"一次）
    psutil.cpu_percent(interval=None, percpu=True)
    time.sleep(0.2)
    logical_cores = psutil.cpu_count(logical=True) or proto.CORE_MAX
    physical_cores = psutil.cpu_count(logical=False) or logical_cores

    def bucket_cores(values, n: int):
        """把 16 个逻辑核压成 8 根柱子；16/8 时正好是每个物理核的两条线程取平均。"""
        if not values:
            return []
        if len(values) <= n:
            return [int(round(v)) for v in values]
        out = []
        for i in range(n):
            a = int(i * len(values) / n)
            b = int((i + 1) * len(values) / n)
            chunk = values[a:b]
            out.append(int(round(sum(chunk) / len(chunk))))
        return out

    # swap / 进程枚举 / 磁盘查询在 Windows 上偶尔会卡 5–15 秒，全部放后台线程刷新，
    # 主循环只读缓存，避免一个慢调用把 1 Hz 采样拖成十几秒一帧。
    import threading
    swap_cache = [0]
    top_cache = [(0, "(idle)")]
    disk_cache = [[]]

    def swap_worker():
        while True:
            try:
                swap_cache[0] = psutil.swap_memory().used // 1024
            except Exception:
                pass
            time.sleep(20)

    def top_worker():
        while True:
            try:
                procs = []
                for p in psutil.process_iter(["name", "cpu_percent"]):
                    try:
                        name = p.info["name"] or "?"
                        if name in ("System Idle Process", "Idle", "System"):
                            continue  # 空转进程永远 100%，报它没有意义
                        procs.append((p.info["cpu_percent"] or 0.0, name))
                    except (psutil.NoSuchProcess, psutil.AccessDenied):
                        continue
                if procs:
                    top_cache[0] = max(procs)
            except Exception:
                pass
            time.sleep(3)

    def disk_worker():
        while True:
            try:
                out = []
                for part in psutil.disk_partitions(all=False):
                    try:
                        u = psutil.disk_usage(part.mountpoint)
                    except OSError:
                        continue
                    # 7 MB 的 DXNICEBOOT 之类的小卷不进手机列表，避免显示“0 GB、100%”
                    if u.total < (1 << 30):
                        continue
                    # 帧里是 (free_mb, total_mb)，顺序不能反
                    out.append((u.free // (1 << 20), u.total // (1 << 20)))
                disk_cache[0] = out[: proto.DISK_MAX]
            except Exception:
                pass
            time.sleep(5)

    threading.Thread(target=swap_worker, daemon=True).start()
    threading.Thread(target=top_worker, daemon=True).start()
    threading.Thread(target=disk_worker, daemon=True).start()

    while True:
        tick = time.monotonic()

        raw_cores = psutil.cpu_percent(interval=None, percpu=True)
        if raw_cores:
            total = int(round(sum(raw_cores) / len(raw_cores)))
        else:
            total = 0
        cores = bucket_cores(raw_cores, proto.CORE_MAX)
        vm = psutil.virtual_memory()
        top1_pct, top1_name = top_cache[0]

        frame = proto.encode(
            seq=seq,
            uptime_s=int(tick - t0),
            cpu_total=min(100, max(0, total)),
            cores=cores,
            mem_used_kb=vm.used // 1024,
            mem_total_kb=vm.total // 1024,
            swap_used_kb=swap_cache[0],
            disks=disk_cache[0],
            top1_pct=min(100, int(round(top1_pct))),
            top1_name=top1_name,
            logical_cores=logical_cores,
            physical_cores=physical_cores,
        )

        if uplink is not None:
            uplink.publish_frame(frame)

        if port is not None:
            port.write(frame)
        elif not quiet:
            d = proto.decode(frame)
            print(f"[{seq:5d}] cpu={d['cpu_total']:3d}% cores={d['cores']} "
                  f"mem={d['mem_used_kb']}/{d['mem_total_kb']} MB "
                  f"disk={d['disks']} top1={d['top1_name']} {d['top1_pct']}%")

        if save is not None:
            save.write(frame)  # 录一份，上板首刷可用 replay.py 回放

        seq += 1
        if max_frames is not None and seq >= max_frames:
            return

        delay = period - (time.monotonic() - tick)
        if delay > 0:
            time.sleep(delay)


def load_mqtt_cfg(path: str, args) -> dict:
    p = Path(path)
    if not p.is_absolute():
        p = Path(__file__).with_name(path)
    if not p.exists():
        raise FileNotFoundError(f"MQTT 配置不存在：{p}")
    cfg = json.loads(p.read_text(encoding="utf-8"))
    for key, val in (
        ("host", args.mqtt_host),
        ("port", args.mqtt_port),
        ("user", args.mqtt_user),
        ("password", args.mqtt_pass),
        ("ca", args.mqtt_ca),
        ("role", args.role),
        ("host_id", args.host_id),
    ):
        if val not in (None, ""):
            cfg[key] = val
    cfg.setdefault("port", 8883)
    cfg.setdefault("role", "pc")
    cfg.setdefault("host_id", socket.gethostname().split(".")[0])
    if cfg.get("ca"):
        ca = Path(cfg["ca"])
        if not ca.is_absolute():
            ca = p.parent / ca
        cfg["ca"] = str(ca)
    if not cfg.get("user") or not cfg.get("password"):
        raise ValueError("MQTT 配置缺少 user/password")
    return cfg


def main() -> int:
    ap = argparse.ArgumentParser(description="PC/VPS 系统资源 → MQTT / nice!nano BLE 桥 agent")
    ap.add_argument("--port", help="串口名，如 COM7")
    ap.add_argument("--list", action="store_true", help="列出串口后退出")
    ap.add_argument("--hz", type=float, default=1.0, help="采样频率（默认 1 Hz）")
    ap.add_argument("--frames", type=int, default=None, help="采多少帧后退出（调试用）")
    ap.add_argument("--dry-run", action="store_true", help="不写串口，只打印解码结果")
    ap.add_argument("--save", help="把发出的帧存成 cap.bin（可用 replay.py 回放）")
    ap.add_argument("--mqtt", action="store_true", help="同时把 96 B 帧发布到 MQTT")
    ap.add_argument("--config", default="sysmon_mqtt_pc.json", help="MQTT 配置 JSON")
    ap.add_argument("--mqtt-host")
    ap.add_argument("--mqtt-port", type=int)
    ap.add_argument("--mqtt-user")
    ap.add_argument("--mqtt-pass")
    ap.add_argument("--mqtt-ca")
    ap.add_argument("--role", choices=("pc", "vps"))
    ap.add_argument("--host-id")
    ap.add_argument("--no-serial", action="store_true", help="不打开串口，只走 MQTT")
    ap.add_argument("--quiet", action="store_true", help="不逐帧打印解码结果")
    args = ap.parse_args()

    if args.list:
        list_ports()
        return 0

    uplink = None
    cmd_handler = None
    if args.mqtt:
        mqtt_cfg = load_mqtt_cfg(args.config, args)
        if mqtt_cfg.get("cmd_key"):
            cmd_handler = PcCommandHandler(
                mqtt_cfg["cmd_key"], mqtt_cfg.get("allowed_apps"))
        uplink = MqttUplink(mqtt_cfg, cmd_handler)
    elif not args.no_serial:
        # BLE-only / 串口控制也需要命令白名单；MQTT 关闭时照样读配置里的 cmd_key。
        cfg_path = Path(args.config)
        if not cfg_path.is_absolute():
            cfg_path = Path(__file__).with_name(args.config)
        if cfg_path.exists():
            try:
                mqtt_cfg = load_mqtt_cfg(args.config, args)
                if mqtt_cfg.get("cmd_key"):
                    cmd_handler = PcCommandHandler(
                        mqtt_cfg["cmd_key"], mqtt_cfg.get("allowed_apps"))
            except Exception as e:
                print(f"[ble-cmd] 命令配置加载失败，BLE 控制禁用: {e}",
                      file=sys.stderr)

    port = None
    cmd_bridge = None
    if not args.dry_run and not args.no_serial:
        dev = find_port(args.port)
        if dev is None:
            msg = ("没找到板子串口（VID 0x2FE3:0x0001/0x0004/0x0006 / 名称 %r）。"
                   % PRODUCT_HINT)
            if uplink is None:
                print(msg + "\n先 --list 看设备，或用 --dry-run 验证采样链路。", file=sys.stderr)
                return 2
            print(msg + "\n继续只走 MQTT。", file=sys.stderr)
        else:
            import serial
            port = LockedSerial(serial.Serial(
                dev, BAUD, dsrdtr=False, rtscts=False, timeout=0.05,
                write_timeout=0.3))
            print(f"串口已打开：{dev}")
            if cmd_handler is not None:
                cmd_bridge = SerialCommandBridge(port, cmd_handler)
                cmd_bridge.start()
                print("[ble-cmd] 近场命令通道已启动")
            else:
                print("[ble-cmd] 缺少 cmd_key，近场命令通道未启动",
                      file=sys.stderr)

    save = open(args.save, "wb") if args.save else None
    try:
        if uplink is not None:
            uplink.start()
            time.sleep(0.5)
        quiet = args.quiet or (uplink is not None and port is None and not args.dry_run)
        sample_loop(port, args.hz, args.frames, save, uplink, quiet)
    except KeyboardInterrupt:
        print("\n已停止。")
    finally:
        if save is not None:
            save.close()
        if cmd_bridge is not None:
            cmd_bridge.stop()
        if port is not None:
            port.close()
        if uplink is not None:
            uplink.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
