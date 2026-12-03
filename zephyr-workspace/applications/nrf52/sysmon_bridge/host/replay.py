"""replay.py — 上板首刷时用「合成帧」或「录下来的帧」喂板子（不依赖 psutil）

用途：第一次点亮时，把 PC 侧变量降到最少——只验证 USB + BLE + 拼帧，先排除采样因素。

用法：
    python replay.py --port COM7                 # 合成 60 帧（正弦波 CPU），1 Hz
    python replay.py --port COM7 --file cap.bin  # 回放之前录的帧（每帧 96 B）
    python replay.py --port COM7 --hz 5 --frames 500

录制：sysmon_agent.py 里加 `--save cap.bin` 就能存一份真实序列（见 README）。
"""

import argparse
import math
import sys
import time

import serial

import sysmon_proto as proto


def synth(i: int) -> bytes:
    """一条好看的测试曲线：CPU 正弦 20~80，内存缓慢上升，磁盘固定。"""
    cpu = int(50 + 30 * math.sin(i / 10.0))
    cores = [max(0, min(100, cpu + d)) for d in (-15, -5, 5, 15, -10, 0, 10, 20)]
    return proto.encode(
        seq=i & 0xFFFF,
        uptime_s=i,
        cpu_total=cpu,
        cores=cores,
        mem_used_kb=6_000_000 + i * 1000,
        mem_total_kb=16_000_000,
        swap_used_kb=0,
        disks=[(120_000, 500_000), (30_000, 200_000)],
        top1_pct=(cpu // 3),
        top1_name="replay",
    )


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True)
    ap.add_argument("--file", help="96 B 帧序列文件（可缺省，缺省用合成帧）")
    ap.add_argument("--hz", type=float, default=1.0)
    ap.add_argument("--frames", type=int, default=60)
    ap.add_argument("--baud", type=int, default=921600)
    args = ap.parse_args()

    frames = []
    if args.file:
        with open(args.file, "rb") as fh:
            data = fh.read()
        if len(data) % proto.FRAME_LEN:
            print("文件长度不是 96 的整数倍", file=sys.stderr)
            return 2
        frames = [data[i:i + proto.FRAME_LEN] for i in range(0, len(data), proto.FRAME_LEN)]
    else:
        frames = [synth(i) for i in range(args.frames)]

    # 合成帧再封一次 seal 只是幂等的写法提醒；录制的帧已经是封好的
    if not frames:
        print("没有可发的帧", file=sys.stderr)
        return 2

    port = serial.Serial(args.port, args.baud, dsrdtr=False, rtscts=False, timeout=0)
    print(f"已打开 {args.port}，{len(frames)} 帧 @ {args.hz} Hz")

    try:
        for i, f in enumerate(frames):
            port.write(f)
            d = proto.decode(f)
            print(f"[{i:4d}] seq={d['seq']} cpu={d['cpu_total']}% "
                  f"cores={d['cores'][:4]} mem={d['mem_used_kb']}KB")
            time.sleep(1.0 / args.hz)
    except KeyboardInterrupt:
        pass
    finally:
        port.close()

    print("发完。手机上应能看到完整曲线。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
