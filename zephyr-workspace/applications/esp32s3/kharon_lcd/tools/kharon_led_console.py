#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Kharon 灯光远程控制台（公网 MQTT / TLS）。

设备端：s3-0001，订阅 d/s3-0001/down，发布 retained 状态到 d/s3-0001/up。
本工具使用独立的 dashboard 账号（默认 kharon-web），只读所有 up、只写所有 down，
因此不依赖设备所在的局域网，也不需要知道设备的 IP。

用法：
  python kharon_led_console.py --serve                 # 打开 http://127.0.0.1:8765
  python kharon_led_console.py --watch                 # 终端打印设备状态
  python kharon_led_console.py --cmd '{"mode":"rainbow"}'
  python kharon_led_console.py --cmd '{"pixel":2,"pr":255,"pg":80,"pb":0,"plevel":60}'
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import hmac
import json
import os
import secrets
import ssl
import sys
import threading
import time
import webbrowser
from http.cookies import SimpleCookie
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

import paho.mqtt.client as mqtt

HOST = "120.76.230.17"
PORT = 8883
DEV = "s3-0001"
TOPIC_UP = f"d/{DEV}/up"
TOPIC_DOWN = f"d/{DEV}/down"
TOPIC_OPS = f"d/{DEV}/ops"
TOPIC_OPS_RESP = f"d/{DEV}/opsresp"
USER = os.environ.get("KHARON_MQTT_USER", "kharon-web")
PASSWORD = os.environ.get("KHARON_MQTT_PASSWORD", "")
CA_FILE = Path(__file__).with_name("hub_ca.pem")
HTTP_PORT = 8765

_auth_user = ""
_auth_pass = ""
_auth_file: Path | None = None
_auth_record: dict | None = None
_sessions: dict[str, float] = {}
_sessions_lock = threading.Lock()
_login_fail: dict[str, list] = {}
_login_fail_lock = threading.Lock()
_use_tls = False

COOKIE_NAME = "kharon_sid"
SESSION_TTL = 7 * 86400
PBKDF2_ITER = 200000


def _hash_password(password: str, salt: bytes, iterations: int) -> bytes:
    return hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, iterations)


def _write_auth_file(user: str, password: str) -> None:
    """把用户/盐/哈希原子写入 auth.json，权限 600。"""
    global _auth_record
    if _auth_file is None:
        raise RuntimeError("auth file 未配置")
    salt = secrets.token_bytes(16)
    digest = _hash_password(password, salt, PBKDF2_ITER)
    record = {
        "user": user,
        "salt": salt.hex(),
        "hash": digest.hex(),
        "iter": PBKDF2_ITER,
    }
    tmp = _auth_file.with_suffix(".tmp")
    tmp.write_text(json.dumps(record), encoding="utf-8")
    os.chmod(tmp, 0o600)
    os.replace(tmp, _auth_file)
    _auth_record = record


def _load_auth_file() -> dict | None:
    global _auth_record
    if _auth_file is None or not _auth_file.exists():
        return None
    try:
        record = json.loads(_auth_file.read_text(encoding="utf-8"))
        if not record.get("user") or not record.get("salt") or not record.get("hash"):
            return None
        _auth_record = record
        return record
    except Exception as exc:
        print(f"[auth] 读取 {_auth_file} 失败：{exc}", file=sys.stderr)
        return None


def _verify_password(user: str, password: str) -> bool:
    record = _auth_record
    if not record:
        return False
    if not hmac.compare_digest(user, str(record["user"])):
        return False
    try:
        salt = bytes.fromhex(record["salt"])
        digest = bytes.fromhex(record["hash"])
        iterations = int(record.get("iter", PBKDF2_ITER))
    except Exception:
        return False
    return hmac.compare_digest(_hash_password(password, salt, iterations), digest)


def _new_session() -> str:
    sid = secrets.token_urlsafe(32)
    with _sessions_lock:
        now = time.time()
        for key, expiry in list(_sessions.items()):
            if expiry <= now:
                _sessions.pop(key, None)
        _sessions[sid] = now + SESSION_TTL
    return sid


def _session_ok(sid: str) -> bool:
    if not sid:
        return False
    with _sessions_lock:
        expiry = _sessions.get(sid)
        if expiry is None or expiry <= time.time():
            _sessions.pop(sid, None)
            return False
        return True


def _login_rate_ok(ip: str) -> bool:
    now = time.time()
    with _login_fail_lock:
        entry = _login_fail.get(ip)
        if not entry or now - entry[0] > 60:
            _login_fail[ip] = [now, 0]
            entry = _login_fail[ip]
        entry[1] += 1
        return entry[1] <= 10

_state_lock = threading.Lock()
_state: dict = {}
_state_at = 0.0
_connected = False
_client: mqtt.Client | None = None

_pending_lock = threading.Lock()
_pending: dict[str, dict] = {}
_ops_ready = threading.Event()
_ops_sub_mid: int | None = None
_ops_token = ""
_audit_file: Path | None = None
_audit_lock = threading.Lock()
_ops_unlock: dict[str, float] = {}
_ops_unlock_lock = threading.Lock()

DANGEROUS_OPS = {
    "wifi.connect", "wifi.forget", "wifi.disconnect",
    "ota.revert", "sys.reboot", "shell", "ota.upload",
    "cloud.creds",
}


def _on_connect(client, userdata, flags, reason_code, properties=None):
    global _connected, _ops_sub_mid
    _connected = reason_code == 0
    print(f"[mqtt] {'已连接' if _connected else '连接失败'} rc={reason_code}")
    if _connected:
        client.subscribe(TOPIC_UP, qos=1)
        _ops_sub_mid = client.subscribe(TOPIC_OPS_RESP, qos=1)[1]


def _on_subscribe(client, userdata, mid, reason_codes, properties=None):
    if _ops_sub_mid is not None and mid == _ops_sub_mid:
        _ops_ready.set()


def _on_disconnect(client, userdata, flags, reason_code, properties=None):
    global _connected
    _connected = False
    _ops_ready.clear()
    print(f"[mqtt] 断开 rc={reason_code}")


def _on_message(client, userdata, msg):
    global _state, _state_at
    try:
        payload = json.loads(msg.payload.decode("utf-8"))
    except Exception:
        payload = {"raw": msg.payload.decode("utf-8", "replace")}

    if msg.topic == TOPIC_OPS_RESP and isinstance(payload, dict):
        rid = str(payload.get("rid", ""))
        with _pending_lock:
            slot = _pending.get(rid)
        if slot is not None:
            slot["data"] = payload
            slot["event"].set()
            return

    with _state_lock:
        _state = payload
        _state_at = time.time()


def make_client() -> mqtt.Client:
    global _client
    client = mqtt.Client(
        callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
        client_id=f"kharon-led-console-{os.getpid()}",
        clean_session=True,
    )
    client.username_pw_set(USER, PASSWORD)
    client.tls_set(ca_certs=str(CA_FILE), tls_version=ssl.PROTOCOL_TLSv1_2)
    client.on_connect = _on_connect
    client.on_disconnect = _on_disconnect
    client.on_subscribe = _on_subscribe
    client.on_message = _on_message
    client.reconnect_delay_set(2, 30)
    client.connect_timeout = 20
    _client = client
    client.connect(HOST, PORT, keepalive=60)
    client.loop_start()
    return client


def publish(cmd: dict, topic: str = TOPIC_DOWN) -> None:
    assert _client is not None
    info = _client.publish(topic, json.dumps(cmd, ensure_ascii=False), qos=1)
    info.wait_for_publish(timeout=5)


def rpc_call(op: str, args: dict | None = None, timeout: float = 8.0) -> dict:
    """向设备发一条 ops RPC，并等 opsresp；超时抛 TimeoutError。"""
    rid = secrets.token_hex(8)
    slot = {"event": threading.Event(), "data": None}
    with _pending_lock:
        _pending[rid] = slot
    req = {"rid": rid, "op": op}
    if args:
        req.update(args)
    try:
        if not _ops_ready.wait(4):
            raise TimeoutError(f"opsresp 订阅未就绪，{op} 未发送")
        publish(req, TOPIC_OPS)
        if not slot["event"].wait(timeout):
            raise TimeoutError(f"设备未在 {timeout:.0f}s 内响应 {op}")
        resp = slot["data"]
        if not isinstance(resp, dict):
            raise RuntimeError("opsresp 格式错误")
        return resp
    finally:
        with _pending_lock:
            _pending.pop(rid, None)


def _mask_secrets(obj):
    if isinstance(obj, dict):
        return {k: ("***" if k in ("psk", "token", "password", "old", "new")
                    else _mask_secrets(v))
                for k, v in obj.items()}
    if isinstance(obj, list):
        return [_mask_secrets(v) for v in obj]
    return obj


def audit(event: dict) -> None:
    if _audit_file is None:
        return
    event = _mask_secrets(dict(event))
    event["ts"] = int(time.time())
    line = json.dumps(event, ensure_ascii=False)
    with _audit_lock:
        try:
            with _audit_file.open("a", encoding="utf-8") as fh:
                fh.write(line + "\n")
        except Exception as exc:
            print(f"[audit] 写入失败: {exc}", file=sys.stderr)


def _ops_unlocked(sid: str) -> bool:
    if not sid:
        return False
    with _ops_unlock_lock:
        exp = _ops_unlock.get(sid)
        if exp is None or exp <= time.time():
            _ops_unlock.pop(sid, None)
            return False
        return True


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _cookie_sid(self) -> str:
        raw = self.headers.get("Cookie", "")
        try:
            cookie = SimpleCookie(raw)
            morsel = cookie.get(COOKIE_NAME)
            return morsel.value if morsel else ""
        except Exception:
            return ""

    def _auth_ok(self) -> bool:
        if not _auth_record:
            return True
        if _session_ok(self._cookie_sid()):
            return True
        header = self.headers.get("Authorization", "")
        if header.startswith("Basic "):
            try:
                raw = base64.b64decode(header[6:]).decode("utf-8")
                user, password = raw.split(":", 1)
            except Exception:
                return False
            return _verify_password(user, password)
        return False

    def _redirect(self, location: str) -> None:
        self.send_response(302)
        self.send_header("Location", location)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def _need_auth(self) -> None:
        self._redirect("/login")

    def _send_cookie(self, sid: str, clear: bool = False) -> None:
        max_age = 0 if clear else SESSION_TTL
        parts = [f"{COOKIE_NAME}={'' if clear else sid}", "Path=/",
                 f"Max-Age={max_age}", "HttpOnly", "SameSite=Strict"]
        if _use_tls:
            parts.append("Secure")
        self.send_header("Set-Cookie", "; ".join(parts))

    def _same_origin(self) -> bool:
        origin = self.headers.get("Origin", "")
        if not origin:
            return True
        return urlsplit(origin).netloc == self.headers.get("Host", "")

    def _send(self, code: int, body: bytes, ctype="application/json; charset=utf-8"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _json_in(self) -> dict:
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length > 0 else b"{}"
        value = json.loads(raw.decode("utf-8"))
        if not isinstance(value, dict):
            raise ValueError("body must be a JSON object")
        return value

    def do_GET(self):
        path = urlsplit(self.path).path

        if path == "/login":
            if self._auth_ok():
                self._redirect("/")
            else:
                ok = "密码已修改，请用新密码登录" if "changed=1" in self.path else ""
                self._send(200, login_html(ok=ok).encode("utf-8"), "text/html; charset=utf-8")
            return
        if path == "/password":
            if not _auth_record:
                self._redirect("/login")
            else:
                self._send(200, password_html().encode("utf-8"), "text/html; charset=utf-8")
            return
        if path == "/logout":
            sid = self._cookie_sid()
            with _sessions_lock:
                _sessions.pop(sid, None)
            self.send_response(302)
            self._send_cookie("", clear=True)
            self.send_header("Location", "/login")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        if not self._auth_ok():
            if path.startswith("/api/"):
                self._send(401, b'{"ok":false,"error":"unauthorized"}')
            else:
                self._redirect("/login")
            return

        if path == "/" or path.startswith("/index"):
            self._send(200, DASHBOARD.encode("utf-8"), "text/html; charset=utf-8")
            return
        if path.startswith("/api/state"):
            now = time.time()
            with _state_lock:
                body = dict(_state)
                age = (now - _state_at) if _state_at else 9999
            body["_console_connected"] = _connected
            body["_ts_console"] = int(now)
            body["_state_age"] = round(age, 1)
            # retained 只能证明"曾经在线"；超过 45 s 没新报文一律按离线显示，
            # 避免页面把旧状态当成当前状态。
            if age > 45:
                body["online"] = False
                body["_stale"] = True
            self._send(200, json.dumps(body, ensure_ascii=False).encode("utf-8"))
            return
        if path == "/api/ops/caps":
            sid = self._cookie_sid()
            caps = {
                "ok": True,
                "dangerous": sorted(DANGEROUS_OPS),
                "unlocked": _ops_unlocked(sid),
                "token_configured": bool(_ops_token),
            }
            self._send(200, json.dumps(caps).encode("utf-8"))
            return
        if path == "/api/audit":
            if not _ops_unlocked(self._cookie_sid()):
                self._send(403, b'{"ok":false,"error":"ops locked"}')
                return
            lines = []
            if _audit_file is not None and _audit_file.exists():
                try:
                    for raw in _audit_file.read_text(encoding="utf-8").splitlines()[-200:]:
                        lines.append(json.loads(raw))
                except Exception:
                    pass
            self._send(200, json.dumps({"ok": True, "lines": lines},
                                       ensure_ascii=False).encode("utf-8"))
            return
        self._send(404, b'{"ok":false,"error":"not found"}')

    def do_POST(self):
        path = urlsplit(self.path).path

        if path == "/login":
            self._handle_login()
            return
        if path == "/password":
            self._handle_public_passwd()
            return

        if not self._auth_ok():
            self._send(401, b'{"ok":false,"error":"unauthorized"}')
            return
        if not self._same_origin():
            self._send(403, b'{"ok":false,"error":"bad origin"}')
            return

        if path == "/api/passwd":
            self._handle_passwd()
            return
        if path == "/api/ops/unlock":
            self._handle_ops_unlock()
            return
        if path == "/api/ops":
            self._handle_ops()
            return
        if path != "/api/set":
            self._send(404, b'{"ok":false,"error":"not found"}')
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            cmd = json.loads(self.rfile.read(length).decode("utf-8"))
            publish(cmd)
            self._send(200, b'{"ok":true}')
        except Exception as exc:
            self._send(500, json.dumps({"ok": False, "error": str(exc)}).encode("utf-8"))

    def _handle_ops_unlock(self) -> None:
        sid = self._cookie_sid()
        if not _ops_token:
            self._send(503, b'{"ok":false,"error":"ops token not configured"}')
            return
        try:
            body = self._json_in()
            token = str(body.get("token", ""))
        except Exception:
            self._send(400, b'{"ok":false,"error":"bad json"}')
            return
        ok = bool(sid) and hmac.compare_digest(token.encode("utf-8"),
                                               _ops_token.encode("utf-8"))
        if ok:
            with _ops_unlock_lock:
                _ops_unlock[sid] = time.time() + 3600
        audit({"ip": self.client_address[0], "user": _auth_user,
               "op": "ops.unlock", "ok": ok})
        self._send(200 if ok else 403,
                   json.dumps({"ok": ok,
                               "ttl": 3600 if ok else 0}).encode("utf-8"))

    def _handle_ops(self) -> None:
        sid = self._cookie_sid()
        try:
            body = self._json_in()
            op = str(body.get("op", ""))
            args = body.get("args") or {}
            if not isinstance(args, dict):
                raise ValueError("args must be an object")
        except Exception as exc:
            self._send(400, json.dumps({"ok": False, "error": str(exc)}).encode("utf-8"))
            return
        if not op:
            self._send(400, b'{"ok":false,"error":"missing op"}')
            return
        if op in DANGEROUS_OPS and not _ops_unlocked(sid):
            audit({"ip": self.client_address[0], "user": _auth_user,
                   "op": op, "ok": False, "error": "ops locked", "args": args})
            self._send(403, b'{"ok":false,"error":"ops locked: unlock with ops token"}')
            return
        started = time.time()
        try:
            resp = rpc_call(op, args)
            rc = 0 if resp.get("ok") else 1
            err = None if rc == 0 else str(resp.get("err", ""))
            audit({"ip": self.client_address[0], "user": _auth_user,
                   "op": op, "ok": rc == 0, "error": err,
                   "ms": int((time.time() - started) * 1000), "args": args})
            self._send(200, json.dumps(resp, ensure_ascii=False).encode("utf-8"))
        except TimeoutError as exc:
            audit({"ip": self.client_address[0], "user": _auth_user, "op": op,
                   "ok": False, "error": "timeout", "args": args})
            self._send(504, json.dumps({"ok": False, "error": str(exc)}).encode("utf-8"))
        except Exception as exc:
            audit({"ip": self.client_address[0], "user": _auth_user, "op": op,
                   "ok": False, "error": str(exc), "args": args})
            self._send(500, json.dumps({"ok": False, "error": str(exc)}).encode("utf-8"))

    def _form_body(self) -> dict:
        length = int(self.headers.get("Content-Length", "0"))
        return parse_qs(self.rfile.read(length).decode("utf-8", "replace"))

    def _handle_login(self) -> None:
        ip = self.client_address[0]
        if not _login_rate_ok(ip):
            self._send(429, login_html("尝试次数过多，请一分钟后再试").encode("utf-8"),
                       "text/html; charset=utf-8")
            return

        form = self._form_body()
        user = (form.get("user") or [""])[0]
        password = (form.get("password") or [""])[0]
        if not _verify_password(user, password):
            self._send(401, login_html("用户名或密码错误").encode("utf-8"),
                       "text/html; charset=utf-8")
            return

        with _login_fail_lock:
            _login_fail.pop(ip, None)
        sid = _new_session()
        self.send_response(302)
        self._send_cookie(sid)
        self.send_header("Location", "/")
        self.send_header("Content-Length", "0")
        self.end_headers()

    def _handle_public_passwd(self) -> None:
        if not _auth_record:
            self._redirect("/login")
            return

        ip = self.client_address[0]
        if not _login_rate_ok(ip):
            self._send(429, password_html("尝试次数过多，请一分钟后再试").encode("utf-8"),
                       "text/html; charset=utf-8")
            return

        form = self._form_body()
        old = (form.get("old") or [""])[0]
        new = (form.get("new") or [""])[0]
        confirm = (form.get("confirm") or [""])[0]

        if not _verify_password(_auth_record["user"], old):
            self._send(401, password_html("当前密码不正确").encode("utf-8"),
                       "text/html; charset=utf-8")
            return
        if len(new) < 8:
            self._send(400, password_html("新密码至少 8 位").encode("utf-8"),
                       "text/html; charset=utf-8")
            return
        if not any(c.isalpha() for c in new) or not any(c.isdigit() for c in new):
            self._send(400, password_html("新密码需要同时包含字母和数字").encode("utf-8"),
                       "text/html; charset=utf-8")
            return
        if new != confirm:
            self._send(400, password_html("两次输入的新密码不一致").encode("utf-8"),
                       "text/html; charset=utf-8")
            return

        _write_auth_file(_auth_record["user"], new)
        with _login_fail_lock:
            _login_fail.pop(ip, None)
        with _sessions_lock:
            _sessions.clear()
        self._redirect("/login?changed=1")

    def _handle_passwd(self) -> None:
        try:
            length = int(self.headers.get("Content-Length", "0"))
            body = json.loads(self.rfile.read(length).decode("utf-8"))
            old = str(body.get("old", ""))
            new = str(body.get("new", ""))
        except Exception:
            self._send(400, b'{"ok":false,"error":"bad json"}')
            return

        if not _verify_password(_auth_record["user"], old):
            self._send(403, b'{"ok":false,"error":"current password wrong"}')
            return
        if len(new) < 8:
            self._send(400, b'{"ok":false,"error":"new password too short"}')
            return
        if not any(c.isalpha() for c in new) or not any(c.isdigit() for c in new):
            self._send(400, b'{"ok":false,"error":"new password needs letters and digits"}')
            return

        _write_auth_file(_auth_record["user"], new)

        # 只保留当前会话，其他设备全部踢下线
        sid = self._cookie_sid()
        with _sessions_lock:
            keep = _sessions.get(sid)
            _sessions.clear()
            if keep:
                _sessions[sid] = keep
        self._send(200, b'{"ok":true}')


DASHBOARD = r"""<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Kharon 远程灯光</title>
<style>
:root{color-scheme:dark}
body{margin:0;background:#0b0f14;color:#e6edf3;font:14px/1.5 ui-sans-serif,system-ui,"Segoe UI",sans-serif}
.wrap{max-width:860px;margin:0 auto;padding:18px}
h1{font-size:20px;margin:0 0 4px}
.sub{color:#8b949e;font-size:12px;margin-bottom:14px}
.card{background:#121820;border:1px solid #232c38;border-radius:12px;padding:14px;margin-bottom:12px}
.row{display:flex;align-items:center;gap:10px;flex-wrap:wrap;margin:8px 0}
.row label{color:#9aa7b5;min-width:64px}
input[type=range]{flex:1;min-width:120px;accent-color:#3fb950}
input[type=color]{width:44px;height:30px;border:1px solid #30363d;background:#0b0f14;border-radius:6px}
select{background:#0b0f14;color:#e6edf3;border:1px solid #30363d;border-radius:6px;padding:6px 8px}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:10px}
.cell{background:#0d131a;border:1px solid #212a35;border-radius:10px;padding:10px}
.cell b{display:block;margin-bottom:6px}
.mini{display:flex;gap:8px;align-items:center;flex-wrap:wrap}
.badge{display:inline-block;padding:2px 8px;border-radius:999px;font-size:12px;border:1px solid #30363d}
.ok{color:#3fb950;border-color:#238636}.bad{color:#f85149;border-color:#da3633}
.val{color:#58a6ff;min-width:34px;text-align:right}
button{background:#238636;border:0;color:#fff;padding:8px 16px;border-radius:8px;cursor:pointer}
button.ghost{background:#21262d}
.presets{display:flex;gap:6px;flex-wrap:wrap;margin-top:8px}
.presets button{background:#1f6feb;padding:6px 10px;font-size:12px}
.presets button:hover{background:#388bfd}
.colorwrap{display:flex;gap:20px;align-items:center;flex-wrap:wrap}
.wheel{position:relative;width:min(360px,80vw);aspect-ratio:1;border-radius:50%;
overflow:hidden;touch-action:none;cursor:crosshair;flex:0 0 auto;
box-shadow:0 0 0 1px #30363d,0 14px 40px rgba(0,0,0,.55)}
.wheel .hue{position:absolute;inset:0;
background:conic-gradient(#f00,#ff0,#0f0,#0ff,#00f,#f0f,#f00)}
.wheel .white{position:absolute;inset:0;
background:radial-gradient(circle at 50% 50%,#fff 0%,rgba(255,255,255,.96) 7%,
rgba(255,255,255,.55) 40%,rgba(255,255,255,0) 78%)}
.wheel .marker{position:absolute;width:20px;height:20px;margin:-10px 0 0 -10px;border-radius:50%;
border:2px solid #fff;box-shadow:0 0 0 2px #000,0 0 12px rgba(0,0,0,.8);pointer-events:none;
left:50%;top:50%}
.colormeta{display:flex;flex-direction:column;gap:10px;min-width:220px;flex:1}
.swatchrow{display:flex;align-items:center;gap:14px}
.swatch{width:76px;height:76px;border-radius:18px;background:#fff;flex:0 0 auto;
border:1px solid #30363d;box-shadow:0 8px 26px rgba(0,0,0,.45),inset 0 0 0 1px rgba(255,255,255,.12);
transition:background .08s linear,box-shadow .08s linear}
.hexbig{font:600 26px/1.2 ui-monospace,monospace;letter-spacing:.06em}
.targets{display:flex;gap:6px;flex-wrap:wrap}
.targets button{background:#21262d;padding:6px 10px;font-size:12px}
.targets button.on{background:#1f6feb}
.pv{display:flex;gap:7px;flex-wrap:wrap;margin-top:2px}
.pv i{width:28px;height:28px;border-radius:50%;background:#000;border:1px solid #30363d;
display:block;transition:background .05s linear}
.pvcap{color:#6e7681;font-size:11px}
@media(max-width:560px){.wheel{width:min(86vw,340px)}.colormeta{min-width:0}}
.rawbox{margin-top:4px}
.rawbox summary{color:#6e7681;cursor:pointer;font-size:12px;padding:4px 0}
.opsbadge{font-size:11px;padding:2px 8px;border-radius:999px;background:#3d1418;color:#ffb3b8}
.opsbadge.ok{background:#12351f;color:#7ee787}
.opsbar{display:flex;gap:6px;flex-wrap:wrap;margin-top:8px}
.opsbar button{background:#21262d;padding:6px 10px;font-size:12px}
.opsbar button:hover{background:#30363d}
.opsunlock{display:flex;gap:8px;flex-wrap:wrap;margin-top:8px}
.opsunlock input{flex:1;min-width:180px;background:#0b0f14;border:1px solid #30363d;
border-radius:8px;padding:7px 10px;color:#e6edf3}
.opsform{display:flex;gap:8px;flex-wrap:wrap;margin-top:8px}
.opsform input{background:#0b0f14;border:1px solid #30363d;border-radius:8px;
padding:7px 10px;color:#e6edf3}
.opsmsg{font-size:12px;margin-top:8px;color:#8b949e;white-space:pre-wrap}
.opsout{margin-top:8px;max-height:360px;overflow:auto;border:1px solid #21262d;
border-radius:8px;padding:8px;background:#0b0f14}
.opsout table{width:100%;border-collapse:collapse;font-size:12px}
.opsout td{padding:5px 6px;border-bottom:1px solid #1b222b}
.opsout tr:hover td{background:#161d26;cursor:pointer}
.pwrow{display:grid;grid-template-columns:1fr 1fr auto;gap:8px;align-items:center}
.pwrow input{width:100%;box-sizing:border-box;background:#0b0f14;border:1px solid #30363d;
border-radius:8px;padding:8px 10px;color:#e6edf3}
@media(max-width:560px){.pwrow{grid-template-columns:1fr}}
pre{white-space:pre-wrap;word-break:break-all;color:#8b949e;font-size:12px}
</style></head><body><div class="wrap">
<h1>Kharon 远程灯光</h1>
<div class="sub">公网 MQTT over TLS · <span id="conn" class="badge bad">连接中</span>
<span id="meta"></span></div>

<div class="card">
<div class="row" style="margin-top:0"><span style="font-weight:600">大色轮调色</span>
<span class="sub" style="margin:0">按住拖动，颜色实时跟手</span></div>
<div class="colorwrap">
<div class="wheel" id="wheel"><div class="hue"></div><div class="white"></div><div class="marker" id="marker"></div></div>
<div class="colormeta">
<div class="swatchrow"><div class="swatch" id="swatch"></div>
<div><div class="hexbig" id="hexbig">#FFFFFF</div>
<div class="pvcap">拖动圆盘时，色块与 HEX 实时跟手</div></div></div>
<div class="targets" id="targets"></div>
<div class="pv" id="pv"></div>
<div class="pvcap">本地 60fps 预览 · 呼吸/追逐/烛光会按当前速度平滑演算</div>
</div>
</div>
</div>

<div class="card">
<div class="row"><label>总开关</label><input id="power" type="checkbox"><span class="val" id="vpower"></span></div>
<div class="row"><label>总亮度</label><input id="bright" type="range" min="0" max="100"><span class="val" id="vbright"></span></div>
<div class="row"><label>模式</label><select id="mode">
<option value="static">静态</option><option value="rainbow">彩虹</option><option value="breathe">呼吸</option>
<option value="chase">追逐</option><option value="sparkle">星光</option><option value="wave">波浪</option>
<option value="candle">烛光</option><option value="gradient">渐变</option>
</select><label>速度</label><input id="speed" type="range" min="20" max="5000" step="20"><span class="val" id="vspeed"></span></div>
<div class="presets" id="presets">
<button data-p="warm">暖光</button><button data-p="sunset">日落</button>
<button data-p="ocean">海洋</button><button data-p="forest">森林</button>
<button data-p="party">派对</button><button data-p="reading">阅读</button>
<button data-p="night">夜灯</button><button data-p="off">全关</button>
</div>
<div class="row"><label>整串颜色</label><input id="color" type="color"></div>
</div>

<div class="card"><div class="grid" id="pixels"></div></div>

<div class="card">
<div class="row"><label>IO48</label><select id="led48">
<option value="auto">跟随链路状态</option><option value="on">手动常亮</option><option value="off">关闭</option>
</select><input id="c48" type="color"><input id="b48" type="range" min="0" max="100"><span class="val" id="v48"></span></div>
</div>
<div class="card">
<div class="row" style="margin-top:0"><span>设备运维（公网 MQTT RPC）</span>
<span id="opsbadge" class="opsbadge" style="margin-left:auto">只读</span></div>
<div class="opsunlock">
<input id="opstoken" type="password" placeholder="运维解锁令牌（KHARON_OPS_TOKEN）" autocomplete="off">
<button id="opsunlockbtn" class="ghost">解锁 1 小时</button>
</div>
<div class="opsbar">
<button data-op="sys.status">网络状态</button>
<button data-op="wifi.scan.start">发起扫描</button>
<button data-op="wifi.scan.list">扫描结果</button>
<button data-op="wifi.saved">已保存网络</button>
<button data-op="wifi.disconnect">断开 STA</button>
<button data-op="ap.clients">AP 客户端</button>
<button data-op="sys.rssi_hist">RSSI 趋势</button>
<button data-op="sys.wlog">WiFi 事件</button>
<button data-op="sys.drops">掉线汇总</button>
<button data-op="sys.boot">启动/栈水位</button>
<button data-op="ota.slots">OTA 槽位</button>
<button data-op="ota.revert">回退到备用槽</button>
<button id="opsaudit">审计日志</button>
</div>
<div class="opsform">
<input id="opssid" placeholder="SSID（点扫描结果可直接填入）">
<input id="opspsk" type="password" placeholder="密码（留空用已保存凭据）" autocomplete="off">
<button id="opsconnect">连接 WiFi</button>
<button id="opsforget" class="ghost">忘记网络</button>
</div>
<div id="opsmsg" class="opsmsg"></div>
<div id="opsout" class="opsout"><span class="pvcap">选择上面的能力，结果显示在这里。</span></div>
</div>

<div class="card">
<div class="row" style="margin-top:0"><span>访问密码</span><a href="/logout" class="sub" style="margin-left:auto">退出登录</a></div>
<div class="pwrow">
<input id="pwold" type="password" placeholder="当前密码" autocomplete="current-password">
<input id="pwnew" type="password" placeholder="新密码（字母+数字，≥8位）" autocomplete="new-password">
<button id="pwbtn" class="ghost">修改</button>
</div>
<span id="pwmsg" class="sub" style="display:block;margin-top:6px"></span>
</div>
<details class="rawbox"><summary>原始状态 JSON</summary><pre id="raw"></pre></details>
</div>
<script>
const $=s=>document.querySelector(s);
let lastTouch=0;
function post(o){lastTouch=Date.now();fetch('/api/set',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(o)}).catch(e=>console.warn(e));}
/* 关键：连续输入用节流而不是防抖。防抖会等手停下来才发，表现出来就是
   “调一下、动一下”；这里按固定间隔连续下发，拖动过程中设备也能跟上。 */
const netQ=new Map();
function debounce(o,ms=80){
  const key=Object.keys(o).map(k=>k+':'+(o.pixel??'')).join('|');
  const now=performance.now();
  let e=netQ.get(key);
  if(!e){e={last:0,obj:o,timer:null};netQ.set(key,e);}
  e.obj=o;
  if(e.timer){clearTimeout(e.timer);e.timer=null;}
  const wait=ms-(now-e.last);
  if(wait<=0){post(o);e.last=now;}
  else{e.timer=setTimeout(()=>{post(e.obj);e.last=performance.now();e.timer=null;},wait);}
}
function hex(rgb){return '#'+rgb.map(v=>Math.max(0,Math.min(255,Math.round(v))).toString(16).padStart(2,'0')).join('')}
function unhex(h){return [parseInt(h.slice(1,3),16),parseInt(h.slice(3,5),16),parseInt(h.slice(5,7),16)]}
function hsv2rgb(h,s,v){
  h=((h%1)+1)%1;
  const i=Math.floor(h*6),f=h*6-i,p=v*(1-s),q=v*(1-f*s),t=v*(1-(1-f)*s);
  let r,g,b;
  switch(i%6){case 0:r=v;g=t;b=p;break;case 1:r=q;g=v;b=p;break;case 2:r=p;g=v;b=t;break;
    case 3:r=p;g=q;b=v;break;case 4:r=t;g=p;b=v;break;default:r=v;g=p;b=q;}
  return [r*255,g*255,b*255];
}
function rgb2hsv(rgb){
  const r=rgb[0]/255,g=rgb[1]/255,b=rgb[2]/255,max=Math.max(r,g,b),min=Math.min(r,g,b),d=max-min;
  let h=0,s=max===0?0:d/max,v=max;
  if(d>0){
    if(max===r)h=((g-b)/d+(g<b?6:0))/6;
    else if(max===g)h=((b-r)/d+2)/6;
    else h=((r-g)/d+4)/6;
  }
  return [h,s,v];
}

const model={power:true,bright:100,mode:'static',speed:1200,color:[255,255,255],
  color2:[0,128,255],pixels:Array.from({length:8},()=>({on:true,r:255,g:255,b:255,level:100}))};
let target=-1, dragging=false, lastHue=0, lastWheelCmd=null, localUntil=0;
const wheelEl=$('#wheel'),marker=$('#marker'),hexBig=$('#hexbig'),swatch=$('#swatch');
function activeRGB(){return target<0?model.color:[model.pixels[target].r,model.pixels[target].g,model.pixels[target].b];}
function setWheel(rgb){
  const [h,s]=rgb2hsv(rgb);
  if(s>0.02)lastHue=h;
  /* 圆盘 conic-gradient 从正上方 0° 开始顺时针转，marker 必须用同一套角度，
     否则“鼠标在红区、HEX 却是蓝色”。 */
  marker.style.left=(50+Math.sin(lastHue*Math.PI*2)*s*48)+'%';
  marker.style.top=(50-Math.cos(lastHue*Math.PI*2)*s*48)+'%';
  const hx=hex(rgb).toUpperCase();
  hexBig.textContent=hx;
  const c=hex(rgb);
  swatch.style.background=c;
  swatch.style.boxShadow=`0 0 22px ${c}55,0 8px 26px rgba(0,0,0,.45),inset 0 0 0 1px rgba(255,255,255,.12)`;
}
function syncPixels(){
  model.pixels.forEach((p,i)=>{
    const c=document.querySelector(`.c[data-i="${i}"]`);
    if(c)c.value=hex([p.r,p.g,p.b]);
  });
}
function applyRGB(rgb,force=false){
  const out=rgb.map(v=>Math.round(v));
  if(target<0){
    model.color=out;
    /* 整串调色时设备会把这套颜色铺到 8 颗灯上；本地预览必须同步铺开，
       否则右边 8 个点还停在旧颜色，看起来就是“右边不跟手”。 */
    model.pixels.forEach(p=>{p.r=out[0];p.g=out[1];p.b=out[2];});
    lastWheelCmd={r:out[0],g:out[1],b:out[2]};
  }else{const p=model.pixels[target];p.r=out[0];p.g=out[1];p.b=out[2];
    lastWheelCmd={pixel:target,pr:out[0],pg:out[1],pb:out[2]};
  }
  lastTouch=Date.now();
  localUntil=Date.now()+7000;
  syncPixels();
  $('#color').value=hex(model.color);
  setWheel(out);
  if(lastWheelCmd){if(force)post(lastWheelCmd);else debounce(lastWheelCmd,50);}
}
function pickColor(ev){
  const r=wheelEl.getBoundingClientRect();
  const dx=(ev.clientX-r.left)/r.width*2-1,dy=(ev.clientY-r.top)/r.height*2-1;
  const sat=Math.min(1,Math.hypot(dx,dy));
  /* 0° 在正上方，顺时针增色相，和 CSS conic-gradient 完全对齐。 */
  let hue=Math.atan2(dx,-dy)/(Math.PI*2);hue=((hue%1)+1)%1;
  applyRGB(hsv2rgb(hue,sat,1));
}
function beginPick(e){
  if(e.button!==undefined&&e.button!==0)return;
  e.preventDefault();
  dragging=true;
  try{wheelEl.setPointerCapture(e.pointerId);}catch(err){}
  pickColor(e);
}
wheelEl.addEventListener('pointerdown',beginPick);
/* 监听 window 而不是只监听圆盘：快速拖动、拖出圆盘、指针捕获失败时都不会丢事件。 */
window.addEventListener('pointermove',e=>{if(dragging)pickColor(e);},{passive:false});
const wheelUp=e=>{if(!dragging)return;dragging=false;if(lastWheelCmd)post(lastWheelCmd);localUntil=Date.now()+7000;};
window.addEventListener('pointerup',wheelUp);
window.addEventListener('pointercancel',wheelUp);
window.addEventListener('blur',wheelUp);

const targetsEl=$('#targets');
function selectTarget(t){
  target=t;
  [...targetsEl.children].forEach(b=>b.classList.toggle('on',+b.dataset.t===t));
  setWheel(activeRGB());
}
[{t:-1,label:'整串'}].concat([...Array(8)].map((_,i)=>({t:i,label:'P'+(i+1)}))).forEach(o=>{
  const b=document.createElement('button');b.textContent=o.label;b.dataset.t=o.t;
  b.onclick=()=>selectTarget(o.t);targetsEl.appendChild(b);
});
selectTarget(-1);

const pvEl=$('#pv');
for(let i=0;i<8;i++){const d=document.createElement('i');pvEl.appendChild(d);}
function animatePreview(now){
  const period=Math.max(120,model.speed||1200);
  const globalB=model.power?model.bright/100:0;
  const kids=pvEl.children;
  for(let i=0;i<8;i++){
    const p=model.pixels[i],mode=model.mode;
    let rgb=[p.r,p.g,p.b],k=p.on?p.level/100:0;
    if(mode==='rainbow'){rgb=hsv2rgb((now/period+i/8)%1,1,1);k=1;}
    else if(mode==='breathe'){k*=0.18+0.82*(0.5-0.5*Math.cos(now/period*Math.PI*2));}
    else if(mode==='candle'){k*=0.78+0.22*(0.5-0.5*Math.cos(now/(period*1.7)*Math.PI*2+i));}
    else if(mode==='chase'){
      const head=(now/period*8)%8,d=(i-head+8)%8;
      k*=d<3?[1,0.55,0.28][Math.floor(d)]:0.04;
    }else if(mode==='wave'){k*=0.45+0.55*(0.5-0.5*Math.cos(now/period*Math.PI*2-i/8*Math.PI*2));}
    else if(mode==='sparkle'){
      const n=Math.sin(i*97+Math.floor(now/140)*13)*43758.5453;
      k*=(n-Math.floor(n))>0.72?1:0.12;
    }else if(mode==='gradient'){
      const f=(i/7+now/period)%1;rgb=[0,1,2].map(j=>model.color[j]*(1-f)+model.color2[j]*f);
    }else if(mode==='off'){k=0;}
    const c=rgb.map(v=>Math.max(0,Math.min(255,Math.round(v*globalB*k))));
    kids[i].style.background=`rgb(${c[0]},${c[1]},${c[2]})`;
    kids[i].style.opacity=(k>0.01?1:0.25);
  }
  requestAnimationFrame(animatePreview);
}
requestAnimationFrame(animatePreview);

const grid=$('#pixels');
for(let i=0;i<8;i++){
  const d=document.createElement('div');d.className='cell';d.dataset.i=i;
  d.innerHTML=`<b>P${i+1}</b><div class="mini"><input class="c" type="color" data-i="${i}">
  <input class="l" type="range" min="0" max="100" data-i="${i}"><span class="val lv" data-i="${i}"></span>
  <label style="min-width:auto"><input class="o" type="checkbox" data-i="${i}">亮</label></div>`;
  d.addEventListener('pointerdown',e=>{if(!['INPUT','LABEL'].includes(e.target.tagName))selectTarget(i);});
  grid.appendChild(d);
}
grid.addEventListener('input',e=>{
  const t=e.target,i=+t.dataset.i,p=model.pixels[i];
  if(t.classList.contains('c')){
    const c=unhex(t.value);p.r=c[0];p.g=c[1];p.b=c[2];lastTouch=Date.now();
    if(target===i)setWheel(c);
    debounce({pixel:i,pr:c[0],pg:c[1],pb:c[2]},60);
  }
  if(t.classList.contains('l')){
    p.level=+t.value;lastTouch=Date.now();
    document.querySelector(`.lv[data-i="${i}"]`).textContent=t.value+'%';
    debounce({pixel:i,plevel:+t.value},60);
  }
});
grid.addEventListener('change',e=>{
  const t=e.target;if(t.classList.contains('o')){model.pixels[+t.dataset.i].on=t.checked;post({pixel:+t.dataset.i,pon:t.checked});}
});

$('#power').onchange=e=>{model.power=e.target.checked;post({power:e.target.checked});};
$('#bright').oninput=e=>{model.bright=+e.target.value;$('#vbright').textContent=e.target.value+'%';lastTouch=Date.now();debounce({bright:+e.target.value},60)};
$('#mode').onchange=e=>{model.mode=e.target.value;post({mode:e.target.value});};
$('#speed').oninput=e=>{model.speed=+e.target.value;$('#vspeed').textContent=e.target.value+'ms';lastTouch=Date.now();debounce({speed:+e.target.value},60)};
$('#color').oninput=e=>{const c=unhex(e.target.value);target=-1;selectTarget(-1);applyRGB(c)};
$('#presets').addEventListener('click',e=>{
  const p=e.target.dataset.p;if(!p)return;
  lastTouch=Date.now();
  /* “全关”不再是一种模式，直接关总开关；模式保持用户当前选择。 */
  if(p==='off'){model.power=false;$('#power').checked=false;post({power:false});return;}
  post({preset:p});
});
$('#led48').onchange=e=>post({led48:e.target.value});
$('#c48').onchange=e=>{const c=unhex(e.target.value);post({r48:c[0],g48:c[1],b48:c[2]})};
$('#b48').oninput=e=>{$('#v48').textContent=e.target.value+'%';lastTouch=Date.now();debounce({bright48:+e.target.value},60)};
$('#pwbtn').onclick=async()=>{
  const msg=$('#pwmsg');msg.textContent='修改中…';msg.style.color='#8b949e';
  try{
    const r=await fetch('/api/passwd',{method:'POST',headers:{'Content-Type':'application/json'},
      body:JSON.stringify({old:$('#pwold').value,new:$('#pwnew').value})});
    const j=await r.json();
    if(r.ok&&j.ok){msg.textContent='已修改，其他设备已下线';msg.style.color='#3fb950';$('#pwold').value='';$('#pwnew').value='';}
    else{msg.textContent='失败：'+(j.error||r.status);msg.style.color='#f85149';}
  }catch(e){msg.textContent='请求失败';msg.style.color='#f85149';}
};

function render(s){
  $('#conn').textContent=s._console_connected?'控制台在线':'控制台离线';
  $('#conn').className='badge '+(s._console_connected?'ok':'bad');
  $('#meta').textContent=s.dev?` · ${s.dev} · v${s.ver||'?'} · RSSI ${s.rssi??'?'} · ${s.online?'设备在线':'设备离线'}`:'';
  const L=s.led||{};
  if((!document.activeElement||Date.now()-lastTouch>4000)&&Date.now()>localUntil&&!dragging){
    if(typeof L.power==='boolean')model.power=L.power;
    if(typeof L.bright==='number')model.bright=L.bright;
    if(L.mode)model.mode=L.mode;
    const sp=L.speed??L.speed_ms;
    if(typeof sp==='number')model.speed=sp;
    if(Array.isArray(L.color))model.color=L.color;
    if(Array.isArray(L.color2))model.color2=L.color2;
    (L.pixels||[]).forEach((p,i)=>{if(model.pixels[i])Object.assign(model.pixels[i],p);});
    if(!dragging)setWheel(activeRGB());
    if(typeof L.power==='boolean')$('#power').checked=L.power;
    if(typeof L.bright==='number'){$('#bright').value=L.bright;$('#vbright').textContent=L.bright+'%';}
    if(L.mode)$('#mode').value=L.mode;
    const speed=L.speed??L.speed_ms;
    if(typeof speed==='number'){$('#speed').value=speed;$('#vspeed').textContent=speed+'ms';}
    if(Array.isArray(L.color))$('#color').value=hex(L.color);
    const d48=L.led48||{};
    if(d48.mode)$('#led48').value=d48.mode;
    if(typeof d48.r==='number')$('#c48').value=hex([d48.r,d48.g,d48.b]);
    if(typeof d48.bright==='number'){$('#b48').value=d48.bright;$('#v48').textContent=d48.bright+'%';}
    (L.pixels||[]).forEach((p,i)=>{
      const c=document.querySelector(`.c[data-i="${i}"]`);if(c&&!c.matches(':focus'))c.value=hex([p.r,p.g,p.b]);
      const l=document.querySelector(`.l[data-i="${i}"]`);if(l&&!l.matches(':active'))l.value=p.level;
      document.querySelector(`.lv[data-i="${i}"]`).textContent=p.level+'%';
      const o=document.querySelector(`.o[data-i="${i}"]`);if(o)o.checked=!!p.on;
    });
  }
  $('#raw').textContent=JSON.stringify(s,null,2);
}
async function tick(){try{const r=await fetch('/api/state');render(await r.json())}catch(e){}}
setInterval(tick,2000);tick();

/* ------------------------------ 公网运维 RPC ------------------------------ */
const opsOut=$('#opsout'),opsMsg=$('#opsmsg'),opsBadge=$('#opsbadge');
let opsUnlocked=false;
function opsStatus(text,bad=false){opsMsg.textContent=text;opsMsg.style.color=bad?'#f85149':'#8b949e';}
function opsTable(heads,rows,pick){
  opsOut.innerHTML='';
  if(!rows||!rows.length){opsOut.innerHTML='<span class="pvcap">没有数据</span>';return;}
  const t=document.createElement('table');
  const th=document.createElement('tr');
  heads.forEach(h=>{const c=document.createElement('td');c.innerHTML='<b>'+h+'</b>';th.appendChild(c);});
  t.appendChild(th);
  rows.forEach(r=>{
    const tr=document.createElement('tr');
    r.forEach((v,i)=>{const c=document.createElement('td');c.textContent=v==null?'-':String(v);tr.appendChild(c);});
    if(pick)tr.onclick=()=>pick(r);
    t.appendChild(tr);
  });
  opsOut.appendChild(t);
}
function opsShow(j){
  const d=j&&j.data;
  if(d&&Array.isArray(d.aps)){opsTable(['SSID','RSSI','信道','加密'],[],null);
    opsTable(['SSID','RSSI','信道','加密'],d.aps.map(a=>[a.ssid,a.rssi,a.ch,a.sec]),r=>{$('#opssid').value=r[0];opsStatus('已填入 '+r[0]);});return;}
  if(d&&Array.isArray(d.saved)){opsTable(['SSID','有密码','当前'],d.saved.map(s=>[s.ssid,s.sec?'是':'否',s.current?'是':'']),r=>{$('#opssid').value=r[0];opsStatus('已填入 '+r[0]);});return;}
  if(d&&Array.isArray(d.clients)){opsTable(['MAC','在线秒数'],d.clients.map(c=>[c.mac,c.sec]));return;}
  opsOut.innerHTML='';const pre=document.createElement('pre');pre.textContent=JSON.stringify(d||j,null,2);opsOut.appendChild(pre);
}
async function opsCall(op,args){
  opsStatus('执行中… '+op);
  try{
    const r=await fetch('/api/ops',{method:'POST',headers:{'Content-Type':'application/json'},
      body:JSON.stringify({op:op,args:args||{}})});
    const j=await r.json();
    if(!r.ok||j.ok===false){opsStatus((j.error||j.err||('HTTP '+r.status)),true);opsShow(j);return;}
    opsStatus('完成 · '+(j.ts!=null?('设备 uptime '+j.ts+'s'):''));opsShow(j);
  }catch(e){opsStatus('请求失败：'+e,true);}
}
document.querySelectorAll('[data-op]').forEach(b=>b.onclick=()=>{
  const op=b.dataset.op;
  if(op==='ota.revert'&&!confirm('确定让设备下次启动切到备用槽？'))return;
  opsCall(op,{});
});
$('#opsconnect').onclick=()=>{
  const ssid=$('#opssid').value.trim();if(!ssid){opsStatus('先填 SSID',true);return;}
  const args={ssid:ssid};if($('#opspsk').value)args.psk=$('#opspsk').value;
  opsCall('wifi.connect',args);
};
$('#opsforget').onclick=()=>{
  const ssid=$('#opssid').value.trim();if(!ssid){opsStatus('先填 SSID',true);return;}
  if(confirm('从设备里删除 '+ssid+' 的凭据？'))opsCall('wifi.forget',{ssid:ssid});
};
$('#opsaudit').onclick=async()=>{
  try{
    const r=await fetch('/api/audit');const j=await r.json();
    if(!r.ok){opsStatus(j.error||'需要运维解锁',true);return;}
    const pre=document.createElement('pre');
    pre.textContent=(j.lines||[]).map(x=>JSON.stringify(x)).join('\n')||'（暂无审计记录）';
    opsOut.innerHTML='';opsOut.appendChild(pre);opsStatus('审计日志 '+((j.lines||[]).length)+' 条');
  }catch(e){opsStatus('读取失败：'+e,true);}
};
async function opsCaps(){
  try{
    const r=await fetch('/api/ops/caps');const j=await r.json();
    opsUnlocked=!!j.unlocked;
    opsBadge.textContent=opsUnlocked?'运维已解锁':'只读';
    opsBadge.className='opsbadge '+(opsUnlocked?'ok':'');
    opsBadge.title=j.token_configured?'':'服务器未配置 KHARON_OPS_TOKEN';
  }catch(e){}
}
$('#opsunlockbtn').onclick=async()=>{
  const token=$('#opstoken').value;if(!token){opsStatus('先填运维令牌',true);return;}
  try{
    const r=await fetch('/api/ops/unlock',{method:'POST',headers:{'Content-Type':'application/json'},
      body:JSON.stringify({token:token})});
    const j=await r.json();
    if(!r.ok){opsStatus(j.error||'解锁失败',true);return;}
    $('#opstoken').value='';opsStatus('已解锁，危险操作 1 小时内可用');
    await opsCaps();
  }catch(e){opsStatus('解锁失败：'+e,true);}
};
opsCaps();
</script></body></html>
"""


def login_html(error: str = "", ok: str = "") -> str:
    err = f"<div class='err'>{error}</div>" if error else ""
    good = f"<div class='ok'>{ok}</div>" if ok else ""
    return f"""<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Kharon 灯光 · 登录</title>
<style>
:root{{color-scheme:dark}}
body{{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;
background:radial-gradient(1200px 600px at 50% -10%,#12351f 0%,#0b0f14 60%);color:#e6edf3;
font:14px/1.5 ui-sans-serif,system-ui,"Segoe UI",sans-serif}}
.box{{width:min(360px,88vw);background:#121820;border:1px solid #232c38;border-radius:14px;
padding:22px;box-shadow:0 18px 50px rgba(0,0,0,.45)}}
h1{{font-size:20px;margin:0 0 4px}}p.sub{{color:#8b949e;font-size:12px;margin:0 0 16px}}
label{{display:block;color:#9aa7b5;font-size:12px;margin:10px 0 4px}}
input{{width:100%;box-sizing:border-box;background:#0b0f14;border:1px solid #30363d;
border-radius:8px;padding:10px 12px;color:#e6edf3;outline:none}}
input:focus{{border-color:#3fb950}}
button{{width:100%;margin-top:16px;background:#238636;border:0;color:#fff;padding:10px;
border-radius:8px;font-size:14px;cursor:pointer}}
button:hover{{background:#2ea043}}
.err{{background:#3d1418;border:1px solid #da3633;color:#ffb3b8;border-radius:8px;
padding:8px 10px;font-size:12px;margin-bottom:8px}}
.ok{{background:#12351f;border:1px solid #238636;color:#7ee787;border-radius:8px;
padding:8px 10px;font-size:12px;margin-bottom:8px}}
.foot{{color:#6e7681;font-size:11px;margin-top:12px;text-align:center}}
.foot a{{color:#58a6ff;text-decoration:none}}
</style></head><body>
<form class="box" method="post" action="/login">
<h1>Kharon 远程灯光</h1>
<p class="sub">公网 MQTT over TLS · 设备 s3-0001</p>
{good}{err}
<label>用户名</label><input name="user" autocomplete="username" required>
<label>密码</label><input name="password" type="password" autocomplete="current-password" required>
<button type="submit">登录</button>
<div class="foot"><a href="/password">修改访问密码</a></div>
</form></body></html>"""


def password_html(error: str = "") -> str:
    err = f"<div class='err'>{error}</div>" if error else ""
    return f"""<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Kharon 灯光 · 修改密码</title>
<style>
:root{{color-scheme:dark}}
body{{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;
background:radial-gradient(1200px 600px at 50% -10%,#12351f 0%,#0b0f14 60%);color:#e6edf3;
font:14px/1.5 ui-sans-serif,system-ui,"Segoe UI",sans-serif}}
.box{{width:min(360px,88vw);background:#121820;border:1px solid #232c38;border-radius:14px;
padding:22px;box-shadow:0 18px 50px rgba(0,0,0,.45)}}
h1{{font-size:20px;margin:0 0 4px}}p.sub{{color:#8b949e;font-size:12px;margin:0 0 16px}}
label{{display:block;color:#9aa7b5;font-size:12px;margin:10px 0 4px}}
input{{width:100%;box-sizing:border-box;background:#0b0f14;border:1px solid #30363d;
border-radius:8px;padding:10px 12px;color:#e6edf3;outline:none}}
input:focus{{border-color:#3fb950}}
button{{width:100%;margin-top:16px;background:#238636;border:0;color:#fff;padding:10px;
border-radius:8px;font-size:14px;cursor:pointer}}
button:hover{{background:#2ea043}}
.err{{background:#3d1418;border:1px solid #da3633;color:#ffb3b8;border-radius:8px;
padding:8px 10px;font-size:12px;margin-bottom:8px}}
.foot{{color:#6e7681;font-size:11px;margin-top:12px;text-align:center}}
.foot a{{color:#58a6ff;text-decoration:none}}
</style></head><body>
<form class="box" method="post" action="/password">
<h1>修改访问密码</h1>
<p class="sub">需要先输入当前密码；改完所有已登录设备会下线</p>
{err}
<label>当前密码</label><input name="old" type="password" autocomplete="current-password" required>
<label>新密码</label><input name="new" type="password" autocomplete="new-password"
placeholder="至少 8 位，字母 + 数字" required>
<label>确认新密码</label><input name="confirm" type="password" autocomplete="new-password" required>
<button type="submit">修改</button>
<div class="foot"><a href="/login">返回登录</a></div>
</form></body></html>"""


def main() -> int:
    global _client, _auth_user, _auth_pass, _auth_file, _auth_record, _use_tls
    global _ops_token, _audit_file
    ap = argparse.ArgumentParser(description="Kharon 灯光远程控制台")
    ap.add_argument("--serve", action="store_true", help="启动网页控制台")
    ap.add_argument("--watch", action="store_true", help="只打印设备状态")
    ap.add_argument("--cmd", help="发布一条 JSON 命令，例如 '{\"mode\":\"rainbow\"}'")
    ap.add_argument("--no-browser", action="store_true", help="不自动打开浏览器")
    ap.add_argument("--host", default="127.0.0.1", help="监听地址，公网部署用 0.0.0.0")
    ap.add_argument("--port", type=int, default=HTTP_PORT, help="监听端口")
    ap.add_argument("--certfile", help="HTTPS 证书（PEM）")
    ap.add_argument("--keyfile", help="HTTPS 私钥（PEM）")
    ap.add_argument("--auth-file",
                    default=os.environ.get("KHARON_LED_AUTH_FILE",
                                           str(Path(__file__).with_name("auth.json"))),
                    help="账号密码存储文件，默认脚本目录下 auth.json")
    ap.add_argument("--auth-user", default=os.environ.get("KHARON_LED_USER", ""),
                    help="首次启动时的用户名；之后以 auth-file 为准")
    ap.add_argument("--auth-pass", default=os.environ.get("KHARON_LED_PASS", ""),
                    help="首次启动时的密码；之后可在网页里修改")
    ap.add_argument("--allow-no-auth", action="store_true",
                    help="允许在非本机地址上无鉴权启动（仅调试用）")
    ap.add_argument("--ops-token", default=os.environ.get("KHARON_OPS_TOKEN", ""),
                    help="运维二次解锁令牌；不配置则所有危险 RPC 一律拒绝")
    ap.add_argument("--audit-file",
                    default=os.environ.get("KHARON_AUDIT_FILE",
                                           str(Path(__file__).with_name("audit.log"))),
                    help="运维操作审计日志 JSONL")
    args = ap.parse_args()

    _auth_user = args.auth_user
    _auth_pass = args.auth_pass
    _auth_file = Path(args.auth_file).expanduser()
    _use_tls = bool(args.certfile)
    _ops_token = args.ops_token
    _audit_file = Path(args.audit_file).expanduser()

    record = _load_auth_file()
    if record is None and _auth_user and _auth_pass:
        _write_auth_file(_auth_user, _auth_pass)
        print(f"[auth] 已初始化账号 {_auth_user} -> {_auth_file}")
        record = _auth_record

    if args.host not in ("127.0.0.1", "localhost") and not record and not args.allow_no_auth:
        print("[http] 拒绝在公网地址上无鉴权启动；请设置 --auth-user/--auth-pass", file=sys.stderr)
        return 2
    if record is None:
        _auth_user = ""
        _auth_pass = ""
    if (args.certfile and not args.keyfile) or (args.keyfile and not args.certfile):
        print("[http] --certfile 和 --keyfile 必须同时提供", file=sys.stderr)
        return 2

    if not CA_FILE.exists():
        print(f"缺少 CA 证书：{CA_FILE}", file=sys.stderr)
        return 2

    _client = make_client()
    _client.loop_start()
    time.sleep(0.5)

    if args.cmd:
        cmd = json.loads(args.cmd)
        publish(cmd)
        print(f"[mqtt] -> {json.dumps(cmd, ensure_ascii=False)}")
        time.sleep(0.5)
        _client.loop_stop()
        _client.disconnect()
        return 0

    if args.watch:
        try:
            while True:
                with _state_lock:
                    s = dict(_state)
                s["_console_connected"] = _connected
                print(json.dumps(s, ensure_ascii=False))
                time.sleep(2)
        except KeyboardInterrupt:
            pass
        return 0

    server = ThreadingHTTPServer((args.host, args.port), Handler)
    scheme = "http"
    if args.certfile:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(args.certfile, args.keyfile)
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
        scheme = "https"

    host_for_url = "127.0.0.1" if args.host in ("0.0.0.0", "::") else args.host
    url = f"{scheme}://{host_for_url}:{args.port}"
    print(f"[http] {url} (listen={args.host}:{args.port}, auth={'on' if _auth_record else 'off'})")
    if args.host in ("127.0.0.1", "localhost") and not args.no_browser:
        threading.Timer(1.0, lambda: webbrowser.open(url)).start()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        _client.loop_stop()
        _client.disconnect()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
