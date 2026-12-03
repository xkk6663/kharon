#!/usr/bin/env python3
"""KDL1 差分补丁生成/校验工具（与固件 src/l0/ota.c 的 delta_feed 对应）。

设计边界（MVP，先解决"每次 1.37 MB 全量"的痛点）：
  * 只处理同一块板、相邻两个签名镜像；旧镜像 = 设备运行槽里的完整镜像。
  * 不做跨版本链、不压缩补丁、不支持断点续传。
  * 补丁只负责"重建目标字节"；目标整包 SHA-256 和 MCUboot 验签仍由设备做。
  * 新旧镜像都按内容定义分块（CDC），旧块按 SHA-1 建索引，新块命中则 COPY，
    否则 LITERAL。这样代码插入/删除导致后续整体偏移时，后面的块仍能匹配。

KDL1 布局（全部小端）：
  header 16 B: magic "KDL1" / u8 version=1 / u8 flags=0 / u16 header_size=16
               / u32 target_size / u32 old_size
  op 7 B:      u8 type (0=COPY, 1=LITERAL, 2=END) / u16 len / u32 src_off
  COPY:    src_off 是旧镜像内偏移
  LITERAL: 操作头后紧跟 len 字节原始数据

用法：
  python tools/kharon_delta.py build --old old.signed.bin --new new.signed.bin --out fw.kdl
  python tools/kharon_delta.py apply --old old.signed.bin --patch fw.kdl --out rebuilt.bin
  python tools/kharon_delta.py info --patch fw.kdl
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

MAGIC = b"KDL1"
VERSION = 1
HDR_SIZE = 16
OP_SIZE = 7
OP_COPY = 0
OP_LIT = 1
OP_END = 2

MIN_CHUNK = 512
MAX_CHUNK = 8192
MASK = 0x7FF  # avg ~2 KB


def _gear_table() -> list[int]:
    """确定性 64-bit gear 表；避免每次构建结果漂移。"""
    table = []
    x = 0x9E3779B97F4A7C15
    for _ in range(256):
        x ^= (x >> 12)
        x ^= (x << 25) & 0xFFFFFFFFFFFFFFFF
        x ^= (x >> 27)
        table.append((x * 0x2545F4914F6CDD1D) & 0xFFFFFFFFFFFFFFFF)
    return table


GEAR = _gear_table()


def chunks(data: bytes):
    """内容定义分块，返回 (start, end)。"""
    n = len(data)
    start = 0
    h = 0
    i = 0
    while i < n:
        h = ((h << 1) + GEAR[data[i]]) & 0xFFFFFFFFFFFFFFFF
        i += 1
        size = i - start
        if size >= MIN_CHUNK and ((h & MASK) == 0 or size >= MAX_CHUNK):
            yield start, i
            start = i
            h = 0
    if start < n:
        yield start, n


def build_patch(old: bytes, new: bytes) -> tuple[bytes, dict]:
    old_index: dict[bytes, tuple[int, int]] = {}
    for s, e in chunks(old):
        d = old[s:e]
        old_index.setdefault(hashlib.sha1(d).digest(), (s, e - s))

    ops: list[bytes] = []
    copy_bytes = 0
    lit_bytes = 0
    copy_ops = 0
    lit_ops = 0

    for s, e in chunks(new):
        d = new[s:e]
        hit = old_index.get(hashlib.sha1(d).digest())
        if hit is not None and hit[1] == len(d):
            src, ln = hit
            ops.append(struct.pack("<BHI", OP_COPY, ln, src))
            copy_bytes += ln
            copy_ops += 1
        else:
            ops.append(struct.pack("<BHI", OP_LIT, len(d), 0) + d)
            lit_bytes += len(d)
            lit_ops += 1

    ops.append(struct.pack("<BHI", OP_END, 0, 0))
    header = struct.pack("<4sBBHII", MAGIC, VERSION, 0, HDR_SIZE, len(new), len(old))
    patch = header + b"".join(ops)
    meta = {
        "old_size": len(old),
        "new_size": len(new),
        "patch_size": len(patch),
        "ratio": (len(patch) / len(new)) if new else 0.0,
        "copy_bytes": copy_bytes,
        "lit_bytes": lit_bytes,
        "copy_ops": copy_ops,
        "lit_ops": lit_ops,
    }
    return patch, meta


def apply_patch(old: bytes, patch: bytes) -> bytes:
    if len(patch) < HDR_SIZE:
        raise ValueError("patch too short")
    magic, version, _flags, hdr_size, target_size, old_size = struct.unpack(
        "<4sBBHII", patch[:HDR_SIZE]
    )
    if magic != MAGIC or version != VERSION or hdr_size != HDR_SIZE:
        raise ValueError("bad KDL1 header")
    if old_size != len(old):
        raise ValueError(f"old size mismatch: patch={old_size} actual={len(old)}")

    out = bytearray()
    p = HDR_SIZE
    while p + OP_SIZE <= len(patch):
        op, ln, src = struct.unpack("<BHI", patch[p:p + OP_SIZE])
        p += OP_SIZE
        if op == OP_END:
            if len(out) != target_size:
                raise ValueError(f"END with size {len(out)} != {target_size}")
            return bytes(out)
        if op == OP_COPY:
            if src + ln > len(old):
                raise ValueError("COPY out of range")
            out += old[src:src + ln]
        elif op == OP_LIT:
            if p + ln > len(patch):
                raise ValueError("truncated LITERAL")
            out += patch[p:p + ln]
            p += ln
        else:
            raise ValueError(f"unknown op {op}")
    raise ValueError("patch missing END")


def patch_info(patch: bytes) -> dict:
    if len(patch) < HDR_SIZE:
        raise ValueError("patch too short")
    magic, version, flags, hdr_size, target_size, old_size = struct.unpack(
        "<4sBBHII", patch[:HDR_SIZE]
    )
    if magic != MAGIC:
        raise ValueError("bad KDL1 magic")
    copy_bytes = lit_bytes = 0
    copy_ops = lit_ops = 0
    p = HDR_SIZE
    ops = 0
    while p + OP_SIZE <= len(patch):
        op, ln, _src = struct.unpack("<BHI", patch[p:p + OP_SIZE])
        p += OP_SIZE
        ops += 1
        if op == OP_END:
            break
        if op == OP_COPY:
            copy_ops += 1
            copy_bytes += ln
        elif op == OP_LIT:
            lit_ops += 1
            lit_bytes += ln
            p += ln
        else:
            raise ValueError(f"unknown op {op}")
    return {
        "magic": magic.decode("ascii", "replace"),
        "version": version,
        "flags": flags,
        "header_size": hdr_size,
        "target_size": target_size,
        "old_size": old_size,
        "ops": ops,
        "copy_ops": copy_ops,
        "lit_ops": lit_ops,
        "copy_bytes": copy_bytes,
        "lit_bytes": lit_bytes,
    }


def _read(path: Path) -> bytes:
    if not path.is_file():
        raise SystemExit(f"文件不存在：{path}")
    return path.read_bytes()


def cmd_build(args) -> int:
    old = _read(Path(args.old))
    new = _read(Path(args.new))
    patch, meta = build_patch(old, new)
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(patch)

    rebuilt = apply_patch(old, patch)
    ok = hashlib.sha256(rebuilt).digest() == hashlib.sha256(new).digest()
    print(json.dumps(meta, indent=2))
    print(f"patch={out}  rebuilt_sha_ok={ok}")
    if not ok:
        print("补丁自检失败：重建结果与目标镜像不一致", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(meta))
    return 0


def cmd_apply(args) -> int:
    old = _read(Path(args.old))
    patch = _read(Path(args.patch))
    rebuilt = apply_patch(old, patch)
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(rebuilt)
    print(f"rebuilt={out} size={len(rebuilt)} sha256={hashlib.sha256(rebuilt).hexdigest()}")
    return 0


def cmd_info(args) -> int:
    patch = _read(Path(args.patch))
    print(json.dumps(patch_info(patch), indent=2))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    b = sub.add_parser("build", help="生成 KDL1 补丁")
    b.add_argument("--old", required=True, help="旧完整签名镜像")
    b.add_argument("--new", required=True, help="新完整签名镜像")
    b.add_argument("--out", required=True, help="输出 .kdl")
    b.add_argument("--json", action="store_true", help="额外输出一行 JSON")

    a = sub.add_parser("apply", help="在 PC 上校验补丁并重建")
    a.add_argument("--old", required=True)
    a.add_argument("--patch", required=True)
    a.add_argument("--out", required=True)

    i = sub.add_parser("info", help="查看补丁头/操作统计")
    i.add_argument("--patch", required=True)

    args = ap.parse_args()
    return {"build": cmd_build, "apply": cmd_apply, "info": cmd_info}[args.cmd](args)


if __name__ == "__main__":
    raise SystemExit(main())
