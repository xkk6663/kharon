#!/usr/bin/env python3
"""Read the sysmon CDC console (VID 0x2FE3, PID 0x0001/0x0004/0x0006) at 115200.

Do not run this at the same time as sysmon_agent.py on the same port: both
need exclusive access to the CDC serial device.
"""
import argparse
import time

import serial
from serial.tools import list_ports

VID = 0x2FE3
PIDS = (0x0001, 0x0004, 0x0006)


def find_port(explicit: str | None) -> str:
    if explicit:
        return explicit
    candidates = [p.device for p in list_ports.comports() if p.vid == VID and p.pid in PIDS]
    if len(candidates) == 1:
        return candidates[0]
    if not candidates:
        raise SystemExit("no sysmon CDC port found; pass --port COMx")
    raise SystemExit("multiple sysmon ports: " + ", ".join(candidates) + "; pass --port")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", help="e.g. COM15; auto-detect VID 0x2FE3 PID 0x0001/0x0004")
    ap.add_argument("--baud", type=int, default=115200)
    args = ap.parse_args()

    port = find_port(args.port)
    s = serial.Serial(port, args.baud, timeout=0.2)
    s.dtr = True
    s.rts = True
    print(f"[console] {port} @{args.baud}, Ctrl+C to stop", flush=True)
    try:
        while True:
            data = s.read(512)
            if data:
                print(data.decode("utf-8", errors="replace"), end="", flush=True)
            else:
                time.sleep(0.05)
    except KeyboardInterrupt:
        print("\n[console] stopped", flush=True)
    finally:
        s.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
