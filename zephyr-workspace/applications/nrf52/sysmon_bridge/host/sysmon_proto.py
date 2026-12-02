"""sysmon_proto — 96 B 帧 / 分片的 Python 侧实现（与固件 src/sysmon_proto.c 逐字段对齐）

对照文档：docs/zephyr/27-nice-nano-BLE系统资源监视器-可行性与技术方案.md §5
"""

import struct

MAGIC = 0xA5
VERSION = 0x01
FRAME_LEN = 96
FRAG_HDR_LEN = 3
CRC_OFFSET = 94
CORE_MAX = 8
DISK_MAX = 4
NAME_LEN = 12

# 6e4000xx-b5a3-f393-e0a9-e50e24dcca9e（NUS 家族，尾段必须是 12 hex）
UUID_TEMPLATE = "6e4000{:02x}-b5a3-f393-e0a9-e50e24dcca9e"
SVC_UUID = UUID_TEMPLATE.format(0x01)
TX_UUID = UUID_TEMPLATE.format(0x03)     # Notify：主帧分片
CMD_UUID = UUID_TEMPLATE.format(0x02)    # Write：命令
SNAP_UUID = UUID_TEMPLATE.format(0x04)   # Read：最新整帧

# 广播里真正发出去的 16 B：字段逆序 + 每段小端（= BT_UUID_128_ENCODE 的展开值）
SVC_UUID_LE = bytes.fromhex("9eca dc240ee5 a9e0 93f3 a3b5 0100406e".replace(" ", ""))


def crc16_ccitt(data: bytes, crc: int = 0xFFFF) -> int:
    """poly 0x1021 / init 0xFFFF / MSB-first / xorout 0 —— 与固件同名函数一致。"""
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def seal(frame: bytearray) -> bytearray:
    """补 magic/version 与 CRC（原地修改并返回）。"""
    frame[0] = MAGIC
    frame[1] = VERSION
    frame[CRC_OFFSET:CRC_OFFSET + 2] = struct.pack("<H", crc16_ccitt(bytes(frame[:CRC_OFFSET])))
    return frame


def check(frame: bytes) -> bool:
    if len(frame) != FRAME_LEN:
        return False
    if frame[0] != MAGIC or frame[1] != VERSION:
        return False
    return crc16_ccitt(frame[:CRC_OFFSET]) == struct.unpack_from("<H", frame, CRC_OFFSET)[0]


def encode(
    seq: int,
    uptime_s: int,
    cpu_total: int,
    cores: list[int],
    mem_used_kb: int,
    mem_total_kb: int,
    swap_used_kb: int,
    disks: list[tuple[int, int]],
    top1_pct: int,
    top1_name: str,
    logical_cores: int = 0,
    physical_cores: int = 0,
) -> bytes:
    """按 §5.1 布局打包 96 B。cores / disks 会自动补 0 或截断。"""
    ncore = min(len(cores), CORE_MAX)
    ndisk = min(len(disks), DISK_MAX)
    cores = (list(cores) + [0] * CORE_MAX)[:CORE_MAX]
    disks = (list(disks) + [(0, 0)] * DISK_MAX)[:DISK_MAX]
    name = top1_name.encode("ascii", "replace")[:NAME_LEN].ljust(NAME_LEN, b"\x00")

    f = bytearray(FRAME_LEN)
    struct.pack_into("<BBHIBB", f, 0, MAGIC, VERSION, seq & 0xFFFF, uptime_s, cpu_total, ncore)
    struct.pack_into("<8B", f, 10, *cores)
    struct.pack_into("<III", f, 18, mem_used_kb, mem_total_kb, swap_used_kb)
    struct.pack_into("<B", f, 30, ndisk)
    struct.pack_into("<4I", f, 31, *[d[0] for d in disks])
    struct.pack_into("<4I", f, 47, *[d[1] for d in disks])
    struct.pack_into("<B", f, 63, top1_pct)
    f[64:64 + NAME_LEN] = name
    # 76/77 给宿主告诉手机“实际大小核数”，其余保留 0；板子忽略这两个字节。
    struct.pack_into("<BB", f, 76, min(255, max(0, logical_cores)), min(255, max(0, physical_cores)))
    return bytes(seal(f))


def decode(frame: bytes) -> dict:
    (magic, ver, seq, uptime, cpu_total, ncore) = struct.unpack_from("<BBHIBB", frame, 0)
    cores = list(struct.unpack_from("<8B", frame, 10))[:ncore]
    mem_used, mem_total, swap = struct.unpack_from("<III", frame, 18)
    ndisk = frame[30]
    free = list(struct.unpack_from("<4I", frame, 31))[:ndisk]
    total = list(struct.unpack_from("<4I", frame, 47))[:ndisk]
    top1 = frame[63]
    name = frame[64:64 + NAME_LEN].split(b"\x00")[0].decode("ascii", "replace")
    logical_cores = frame[76]
    physical_cores = frame[77]
    return {
        "magic": magic, "version": ver, "seq": seq, "uptime_s": uptime,
        "cpu_total": cpu_total, "cores": cores,
        "mem_used_kb": mem_used, "mem_total_kb": mem_total, "swap_used_kb": swap,
        "disks": [{"free_mb": a, "total_mb": b} for a, b in zip(free, total)],
        "top1_pct": top1, "top1_name": name,
        "logical_cores": logical_cores, "physical_cores": physical_cores,
        "crc_ok": check(frame),
    }


def frag_count(payload_len: int = FRAME_LEN, chunk: int = 17) -> int:
    return max(1, -(-payload_len // chunk))


def frag_pack(frame_seq8: int, idx: int, cnt: int, payload: bytes) -> bytes:
    return bytes([frame_seq8 & 0xFF, idx & 0xFF, cnt & 0xFF]) + payload


def frag_stream(frame: bytes, chunk: int) -> list[bytes]:
    """把整帧切成 BLE 一片一片的包（chunk = ATT_MTU - 3 - 3）。"""
    cnt = frag_count(len(frame), chunk)
    return [frag_pack(frame[2], i, cnt, frame[i * chunk:(i + 1) * chunk]) for i in range(cnt)]


class Assembler:
    """收端拼片：按 (seq, idx) 落格，缺片超时丢整帧（不重传）。"""

    def __init__(self, timeout_s: float = 0.5):
        self.timeout_s = timeout_s
        self._cur = {}

    def feed(self, pkt: bytes, now: float) -> bytes | None:
        if len(pkt) < FRAG_HDR_LEN:
            return None
        seq, idx, cnt = pkt[0], pkt[1], pkt[2]
        if cnt == 0 or idx >= cnt:
            return None
        slot = self._cur.setdefault(seq, {"cnt": cnt, "parts": {}, "t0": now})
        if now - slot["t0"] > self.timeout_s:
            self._cur.pop(seq, None)
            slot = self._cur.setdefault(seq, {"cnt": cnt, "parts": {}, "t0": now})
        slot["parts"][idx] = pkt[FRAG_HDR_LEN:]
        if len(slot["parts"]) == cnt:
            self._cur.pop(seq, None)
            return b"".join(slot["parts"][i] for i in range(cnt))
        return None


def scan(buf: bytes) -> int:
    """返回第一个 magic 的位置，找不到返回 len(buf)（与固件 sysmon_frame_scan 一致）。"""
    i = buf.find(bytes([MAGIC]))
    return len(buf) if i < 0 else i
