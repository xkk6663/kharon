import serial
import time
import sys

port = sys.argv[1] if len(sys.argv) > 1 else "COM15"
try:
    s = serial.Serial(port, 115200, timeout=0.2)
    s.dtr = True
    s.write(b"REBOOT\r\n")
    time.sleep(0.2)
    s.close()
except Exception as exc:
    print(f"send reboot failed: {exc}")

end = time.time() + 8
s = None
while time.time() < end:
    try:
        s = serial.Serial(port, 115200, timeout=0.2)
        s.dtr = True
        s.rts = True
        break
    except Exception:
        time.sleep(0.1)

if s is None:
    print("no port after reboot")
    raise SystemExit(1)

out = bytearray()
while time.time() < end:
    data = s.read(4096)
    if data:
        out.extend(data)
s.close()
print(out.decode("utf-8", "replace"))
