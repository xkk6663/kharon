#!/usr/bin/env python3
"""Request the UF2 bootloader over the sysmon CDC port.

Three independent triggers are implemented in the firmware so this works
even if Windows does not deliver CDC SET_LINE_CODING:

1. 1200 bps line coding (standard Adafruit touch)
2. two DTR rising edges within 400 ms
3. the byte sequence AA 55 DE AD on the CDC data channel

The script does all three; whichever reaches the firmware first wins.
"""
import argparse
import time

import serial
from serial.tools import list_ports

VID = 0x2FE3
PIDS = (0x0001, 0x0004, 0x0006)
MAGIC = bytes((0xAA, 0x55, 0xDE, 0xAD))


def find_port(explicit: str | None) -> str:
    if explicit:
        return explicit

    candidates = []
    for p in list_ports.comports():
        if p.vid == VID and p.pid in PIDS:
            candidates.append(p.device)
    if len(candidates) == 1:
        return candidates[0]
    if not candidates:
        raise SystemExit("no sysmon CDC port found; pass --port COMx")
    raise SystemExit("multiple sysmon ports: " + ", ".join(candidates) + "; pass --port")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", help="e.g. COM15; auto-detect VID 0x2FE3 PID 0x0001/0x0004")
    args = ap.parse_args()

    port = find_port(args.port)
    print(f"touch {port}", flush=True)
    s = serial.Serial(port, 115200, dsrdtr=False, rtscts=False, timeout=0, write_timeout=1)
    try:
        # DTR double-pulse: normal terminal opens once; this opens twice.
        for _ in range(2):
            s.dtr = False
            time.sleep(0.05)
            s.dtr = True
            time.sleep(0.05)

        # 1200 bps touch (may or may not be delivered by the OS driver).
        try:
            s.baudrate = 1200
        except serial.SerialException:
            pass

        # Data-channel magic, independent of all modem-control handling.
        try:
            s.write(MAGIC)
            s.flush()
        except serial.SerialException:
            pass
        time.sleep(0.4)
    finally:
        s.close()
    print("touch sent", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
