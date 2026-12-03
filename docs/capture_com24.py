import serial, subprocess, time
port='COM24'
s=serial.Serial(port,115200,timeout=0.2)
time.sleep(0.2)
cmd=[r'openocd', '-f', r'interface/cmsis-dap.cfg', '-f', r'target/stm32g4x.cfg',
     '-c', 'adapter speed 1000', '-c', 'init', '-c', 'reset run', '-c', 'shutdown']
p=subprocess.Popen(cmd, cwd=r'C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace',
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1.0)
end=time.time()+6
buf=bytearray()
while time.time()<end:
    buf += s.read(4096)
s.close()
print('BYTES', len(buf))
print(buf.decode('utf-8','replace'))
