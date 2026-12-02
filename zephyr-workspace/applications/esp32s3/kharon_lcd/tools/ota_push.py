#!/usr/bin/env python3
"""局域网 OTA 工具（复用 s3_wifi_portal / kharon_lcd 的 /ota 协议）。

只做两件事，不重新发明协议：
  status  GET  /api/ota/slots?k=<portal key>     看两个槽里各是什么版本
  push    POST /ota                              把 sysbuild 的 zephyr.signed.bin
                                                流式写进备用槽，可选再调
                                                /api/ota/reboot 让 MCUboot 换槽

版本号直接读 MCUboot 镜像头（major.minor）。sysbuild 默认签的是 0.0.0，
这种镜像设备端会按 OLD_VER 拒掉；工具会提前报错，提示先改
src/l0/ota.h 的 OTA_LOCAL_VERSION 并用 imgtool 重签，而不是把 0 当版本推上去。

用法:
  python tools/ota_push.py status
  python tools/ota_push.py push <signed.bin> --reboot
环境变量:
  KHARON_OTA_HOST  设备 IP（默认 10.115.126.238，即现有 OTA 实机）
  KHARON_OTA_PORT  默认 8080
  KHARON_OTA_KEY   配网页口令，默认 s3portal123（现有开发板默认）
"""
from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

# 同目录的 KDL1 生成器；不复制算法，避免发布端/设备端格式漂移。
sys.path.insert(0, str(Path(__file__).resolve().parent))
from kharon_delta import build_patch  # noqa: E402

MCUBOOT_MAGIC = 0x96F3B83D
SLOT_BYTES = 0x600000          # esp32s3_korvo 的 image-0/1 槽
HEADER_SIZE = 0x20             # 与 sysbuild 的 imgtool 命令一致
ALIGN = 4                      # 同上（不是通常的 8）


def _host(args) -> str:
    return args.host or os.environ.get("KHARON_OTA_HOST", "10.115.126.238")


def _port(args) -> int:
    return int(args.port or os.environ.get("KHARON_OTA_PORT", "8080"))


def _key(args) -> str:
    return args.key or os.environ.get("KHARON_OTA_KEY", "s3portal123")


def _conn(args, timeout: float) -> http.client.HTTPConnection:
    return http.client.HTTPConnection(_host(args), _port(args), timeout=timeout)


def image_version(path: Path) -> int:
    """MCUboot 镜像头 → 设备端 OTA_LOCAL_VERSION（纯整数）。

    布局：magic u32(0) / load_addr u32(4) / header_size u16(8) /
    protect_tlv u16(10) / img_size u32(12) / flags u32(16) /
    major u8(20) / minor u8(21) / revision u16(22)。
    现有发布流程写 ``--version 0.0.<N>``，N 落在 revision 字段；
    major/minor 非 0 的镜像这套 OTA 不认（返回 0，让调用方重签）。
    """
    b = path.read_bytes()[:28]
    if len(b) < 24 or int.from_bytes(b[0:4], "little") != MCUBOOT_MAGIC:
        return 0
    major, minor = b[20], b[21]
    revision = int.from_bytes(b[22:24], "little")
    if major != 0 or minor != 0:
        return 0
    return revision


def _workspace_root() -> Path:
    # .../zephyr-workspace/applications/esp32s3/kharon_lcd/tools/ota_push.py
    return Path(__file__).resolve().parents[4]


def source_version() -> int:
    """从 src/l0/ota.h 读 OTA_LOCAL_VERSION —— 开发者改的是这一处。"""
    hdr = Path(__file__).resolve().parents[1] / "src/l0/ota.h"
    m = re.search(r"^\s*#define\s+OTA_LOCAL_VERSION\s+(\d+)",
                  hdr.read_text(encoding="utf-8", errors="replace"), re.M)
    return int(m.group(1)) if m else 0


def resigned(image: Path, ver: int) -> Path:
    """sysbuild 默认签 0.0.0；按 ota.h 的版本用同一把 key 重签一份。

    只写 .work/ota/ 下的副本，不改构建目录，也不改源码常量。
    """
    if not 1 <= ver <= 65535:
        raise SystemExit(f"OTA_LOCAL_VERSION={ver} 超出 MCUboot revision 范围（1..65535）")
    ws = _workspace_root()
    src = image.with_name("zephyr.bin")
    if not src.is_file():
        raise SystemExit(f"找不到未签名镜像：{src}（sysbuild 构建没有产出 zephyr.bin）")
    key = ws / "bootloader/mcuboot/root-rsa-2048.pem"
    imgtool = ws / "bootloader/mcuboot/scripts/imgtool.py"
    for p in (key, imgtool):
        if not p.is_file():
            raise SystemExit(f"重签依赖缺失：{p}")
    out_dir = ws / ".work/ota"
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / f"{image.parent.parent.name}-v{ver}.signed.bin"
    if out.is_file() and image_version(out) == ver:
        print(f"复用已重签镜像：{out}")
        return out
    cmd = [sys.executable, str(imgtool), "sign", "--key", str(key),
           "--header-size", hex(HEADER_SIZE), "--align", str(ALIGN),
           "--version", f"0.0.{ver}", "--slot-size", hex(SLOT_BYTES),
           str(src), str(out)]
    print("重签：", " ".join(cmd))
    proc = subprocess.run(cmd, text=True, capture_output=True)
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout + proc.stderr)
        raise SystemExit(f"imgtool 重签失败（exit={proc.returncode}）")
    print(proc.stdout.strip())
    if image_version(out) != ver:
        raise SystemExit(f"重签后镜像头版本仍不是 {ver}：{out}")
    return out


def local_version(args) -> int | None:
    """设备当前运行版本；设备不在线返回 None（真正的失败让 push 报）。"""
    conn = _conn(args, 6)
    try:
        conn.request("GET", f"/api/ota/slots?k={_key(args)}")
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", "replace")
        if resp.status == 200:
            return int(json.loads(body).get("local_ver") or 0)
        print(f"preflight: GET slots -> {resp.status} {body}")
    except (OSError, ValueError) as exc:
        print(f"preflight 跳过（设备不在线？）：{exc}")
    finally:
        conn.close()
    return None


def cmd_status(args) -> int:
    path = f"/api/ota/slots?k={_key(args)}"
    conn = _conn(args, 10)
    try:
        conn.request("GET", path)
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", "replace")
        print(f"GET {path} -> {resp.status}")
        print(body)
        return 0 if resp.status == 200 else 1
    except OSError as exc:
        print(f"连接 {_host(args)}:{_port(args)} 失败：{exc}", file=sys.stderr)
        return 2
    finally:
        conn.close()


def _reboot(args, nonce: int) -> int:
    conn = _conn(args, 10)
    try:
        conn.request("POST", "/api/ota/reboot", body=b"",
                     headers={"X-Nonce": str(nonce), "X-Key": _key(args)})
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", "replace")
        print(f"POST /api/ota/reboot -> {resp.status}")
        print(body)
        return 0 if resp.status == 200 else 1
    except OSError as exc:
        # 设备可能已经在复位，连接被掐断不一定是失败
        print(f"reboot 请求结束（{exc}）；看串口是否进入 MCUboot 换槽")
        return 0
    finally:
        conn.close()


def cmd_push(args) -> int:
    img = Path(args.image).resolve()
    if not img.is_file():
        print(f"签名镜像不存在：{img}（先跑 sysbuild 构建）", file=sys.stderr)
        return 2
    ver = args.version or image_version(img)
    if ver <= 0:
        ver = source_version()
        print(f"镜像头是 0（sysbuild 默认 0.0.0）；改用 src/l0/ota.h 的 OTA_LOCAL_VERSION={ver}")
    if ver <= 0:
        print("读不到 OTA_LOCAL_VERSION，无法确定要推的版本", file=sys.stderr)
        return 2
    if image_version(img) != ver:
        img = resigned(img, ver)
    target = img.read_bytes()
    target_size = len(target)
    if target_size > args.slot_bytes:
        print(f"镜像 {target_size} B 超过槽容量 {args.slot_bytes} B", file=sys.stderr)
        return 2

    local = None
    if not args.skip_preflight:
        local = local_version(args)
        if local is not None and ver <= local:
            print(f"设备本地版本 {local}，新镜像 {ver} 不比它大；先调大 "
                  f"OTA_LOCAL_VERSION 再构建/重签（X-Force 也越不过版本门禁）",
                  file=sys.stderr)
            return 2

    delta = False
    base_ver = 0
    base_sha = ""
    data = target
    meta = None

    if args.delta_base:
        base_path = Path(args.delta_base).resolve()
        if not base_path.is_file():
            print(f"差分基线镜像不存在：{base_path}", file=sys.stderr)
            return 2
        base = base_path.read_bytes()
        base_ver = image_version(base_path)
        if base_ver <= 0:
            print("差分基线镜像头版本读不到（需要 0.0.N 的已签名镜像）",
                  file=sys.stderr)
            return 2
        if local is not None and base_ver != local:
            print(f"差分基线版本 {base_ver} != 设备运行版本 {local}；"
                  f"请用设备当前槽里的那一版镜像作 --delta-base", file=sys.stderr)
            return 2
        data, meta = build_patch(base, target)
        delta = True
        base_sha = hashlib.sha256(base).hexdigest()
        if args.delta_out:
            out = Path(args.delta_out)
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(data)
            print(f"delta={out}")

    sha = hashlib.sha256(target).hexdigest()
    nonce = args.nonce or int(time.time())
    print(f"image={img}")
    print(f"target={target_size} sha={sha} ver={ver} nonce={nonce} "
          f"host={_host(args)}:{_port(args)}")
    if delta:
        print(f"delta_patch={len(data)} B base_v={base_ver} base_sha={base_sha}")
        print(f"delta_meta={meta}")

    conn = _conn(args, 30)
    t0 = time.time()
    try:
        headers = {
            "Content-Type": "application/octet-stream",
            "X-Version": str(ver),
            "X-Sha256": sha,
            "X-Nonce": str(nonce),
            "X-Force": "1" if args.force else "0",
            "X-Key": _key(args),
        }
        if delta:
            headers.update({
                "X-Delta": "1",
                "X-Target-Size": str(target_size),
                "X-Base-Version": str(base_ver),
                "X-Base-Sha256": base_sha,
            })
        conn.request("POST", "/ota", body=data, headers=headers)
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", "replace")
        print(f"POST /ota -> {resp.status}（{time.time() - t0:.1f}s）")
        print(body)
        if resp.status != 200 or '"ok":true' not in body.replace(" ", ""):
            return 1
    except OSError as exc:
        print(f"上传失败：{exc}", file=sys.stderr)
        return 2
    finally:
        conn.close()

    if args.reboot:
        return _reboot(args, nonce)
    print("已写入备用槽；需要重启才换槽（加 --reboot 或设备端 portal reboot）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--host", default="", help="设备 IP（默认 KHARON_OTA_HOST）")
    ap.add_argument("--port", default=0, type=int, help="默认 8080")
    ap.add_argument("--key", default="", help="配网页口令（默认 KHARON_OTA_KEY）")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status", help="只读：两个 OTA 槽的版本/状态")

    p = sub.add_parser("push", help="推签名镜像到备用槽")
    p.add_argument("image", help="sysbuild app 域的 zephyr.signed.bin")
    p.add_argument("--version", type=int, default=0, help="覆盖镜像头版本（默认读头）")
    p.add_argument("--nonce", type=int, default=0, help="覆盖 nonce（默认时间戳秒）")
    p.add_argument("--force", action="store_true", help="X-Force: 1（设备端仍独立裁决）")
    p.add_argument("--skip-preflight", action="store_true",
                   help="不先 GET slots 对比设备版本（离线压测时用）")
    p.add_argument("--reboot", action="store_true", help="上传成功后调 /api/ota/reboot")
    p.add_argument("--delta-base", default="",
                   help="差分基线（设备运行槽里的旧完整签名镜像）；给此项则只发差分补丁")
    p.add_argument("--delta-out", default="",
                   help="可选：把生成的 .kdl 另存一份，便于复用/排查")
    p.add_argument("--slot-bytes", type=int, default=6 * 1024 * 1024,
                   help="槽容量上限，默认 6 MiB（esp32s3_korvo 16M 分区）")

    args = ap.parse_args()
    return cmd_status(args) if args.cmd == "status" else cmd_push(args)


if __name__ == "__main__":
    raise SystemExit(main())
