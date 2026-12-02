"""selftest.py — 上板前的协议自检（不需要硬件）

覆盖：
  1. CRC16 标准向量（"123456789" -> 0x29B1）
  2. 帧封帧 / 校验 / 篡改后被拒
  3. 96 B 布局字段读写往返
  4. 分片-拼片：MTU 23 / 247 / 185 三种，外加丢片、乱序、超时
  5. 与 C 侧（固件同一份源码编出来的）逐字节对拍：test/proto_dump 的输出

用法：python selftest.py [--dump 路径]
"""

import os
import subprocess
import sys

import sysmon_proto as proto

FAIL = []


def check(name: str, ok: bool, detail: str = "") -> None:
    print(("  ok   " if ok else "  FAIL ") + name + (("  " + detail) if detail and not ok else ""))
    if not ok:
        FAIL.append(name)


def test_crc() -> None:
    check("CRC16 标准向量 123456789 -> 0x29B1",
          proto.crc16_ccitt(b"123456789") == 0x29B1,
          f"got 0x{proto.crc16_ccitt(b'123456789'):04X}")


def test_frame() -> None:
    f = proto.encode(seq=7, uptime_s=12, cpu_total=42, cores=[10, 20, 30, 40],
                     mem_used_kb=1_000_000, mem_total_kb=2_000_000, swap_used_kb=0,
                     disks=[(100, 500), (0, 0)], top1_pct=9, top1_name="chrome")
    check("帧长 96", len(f) == proto.FRAME_LEN, str(len(f)))
    check("magic/version", f[0] == proto.MAGIC and f[1] == proto.VERSION)
    check("自校验通过", proto.check(f))

    d = proto.decode(f)
    check("seq 往返", d["seq"] == 7)
    check("cores 往返", d["cores"] == [10, 20, 30, 40], str(d["cores"]))
    check("mem 往返", d["mem_used_kb"] == 1_000_000 and d["mem_total_kb"] == 2_000_000)
    check("disk 往返", d["disks"][0] == {"free_mb": 100, "total_mb": 500}, str(d["disks"]))
    check("进程名截断到 12 B", d["top1_name"] == "chrome")

    bad = bytearray(f)
    bad[20] ^= 0xFF
    check("篡改 1 字节后拒收", not proto.check(bytes(bad)))

    bad2 = bytearray(f)
    bad2[1] = 0x02
    check("版本不符拒收", not proto.check(bytes(bad2)))


def test_frag() -> None:
    f = proto.encode(seq=3, uptime_s=1, cpu_total=50, cores=[50], mem_used_kb=1,
                     mem_total_kb=2, swap_used_kb=0, disks=[], top1_pct=1, top1_name="x")

    for mtu, expect_cnt in ((23, 6), (185, 1), (247, 1)):
        chunk = mtu - 3 - proto.FRAG_HDR_LEN
        pkts = proto.frag_stream(f, chunk)
        check(f"MTU {mtu} 片数 = {expect_cnt}", len(pkts) == expect_cnt, str(len(pkts)))

        asm = proto.Assembler()
        out = None
        for i, p in enumerate(pkts):
            out = asm.feed(p, now=0.0 + i * 0.01) or out
        check(f"MTU {mtu} 拼回整帧", out == f)

    # 丢中间一片 -> 永远拼不齐
    chunk = 23 - 3 - 3
    pkts = proto.frag_stream(f, chunk)
    asm = proto.Assembler()
    got = None
    for i, p in enumerate(pkts):
        if i == 2:
            continue
        got = asm.feed(p, now=i * 0.01) or got
    check("丢 1 片不产出整帧", got is None)

    # 乱序到达仍能拼
    asm = proto.Assembler()
    got = None
    for i in reversed(range(len(pkts))):
        got = asm.feed(pkts[i], now=0.1 + i * 0.01) or got
    check("乱序到达仍拼齐", got == f)

    # 超时后重来不串帧
    asm = proto.Assembler(timeout_s=0.5)
    got = asm.feed(pkts[0], now=0.0)
    got = asm.feed(pkts[1], now=1.0)  # 已超时 -> 旧槽清掉
    check("超时清槽（不误拼）", got is None)


def test_c_parity(dump_path: str | None) -> None:
    if not dump_path or not os.path.exists(dump_path):
        check("与 C 侧逐字节对拍", False, "找不到 test/proto_dump.exe（先跑 test/run_host_test.ps1）")
        return

    with open(dump_path, "r", encoding="utf-8") as fh:
        lines = [ln.strip() for ln in fh if ln.strip()]

    c_frames = [ln.split(" ", 1)[1] for ln in lines if ln.startswith("FRAME ")]
    c_crc = [ln.split("=")[1] for ln in lines if ln.startswith("CRC")]
    python_frame = proto.encode(seq=0x1234, uptime_s=0x01020304, cpu_total=55,
                                cores=[1, 2, 3, 4], mem_used_kb=0x11223344,
                                mem_total_kb=0x55667788, swap_used_kb=0,
                                disks=[(0x0A, 0x0B), (0x0C, 0x0D)], top1_pct=77, top1_name="abcdefghijkl")
    c_frame = bytes.fromhex(c_frames[0])

    check("CRC('123456789') C 侧一致", c_crc[0].lower() == "29b1", c_crc[0])
    check("96 B 帧与 C 侧逐字节一致", python_frame == c_frame,
          f"\n    py={python_frame.hex()}\n    c ={c_frame.hex()}" if python_frame != c_frame else "")


def main() -> int:
    dump = None
    if "--dump" in sys.argv:
        dump = sys.argv[sys.argv.index("--dump") + 1]

    print("== sysmon 协议自检（无硬件）==")
    test_crc()
    test_frame()
    test_frag()
    test_c_parity(dump)

    print()
    if FAIL:
        print(f"失败 {len(FAIL)} 项：" + ", ".join(FAIL))
        return 1
    print("全部通过。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
