import serial, time
from serial.tools import list_ports

s = serial.Serial('COM17', 115200, timeout=0.2)
time.sleep(0.2)
s.reset_input_buffer()
s.write(b'o\n')
s.flush()
print(">>> sent o, reading response for 3s:")
t0 = time.time()
buf = b''
while time.time() - t0 < 3:
    if s.in_waiting:
        buf += s.read(s.in_waiting)
    time.sleep(0.05)
print(buf.decode(errors='replace'))
try:
    s.close()
except Exception:
    pass

print(">>> sampling COM17 presence at 0.2s intervals for 6s:")
for i in range(30):
    present = any(p.device == 'COM17' for p in list_ports.comports())
    print(f"  {i*0.2:4.1f}s COM17={'YES' if present else 'no '}")
    time.sleep(0.2)
