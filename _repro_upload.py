import serial, time, sys

s = serial.Serial('COM8', 115200, timeout=1)
s.setDTR(False)
s.setRTS(False)
time.sleep(0.3)
s.reset_input_buffer()

lines_buf = []
def drain(sec):
    out = []
    t0 = time.time()
    while time.time() - t0 < sec:
        d = s.read(4096)
        if d:
            txt = d.decode('utf-8', 'replace')
            out.append(txt)
            lines_buf.extend(txt.splitlines())
    return ''.join(out)

drain(5)
print("=== [1] w: start AP ===")
s.write(b'w\n')
time.sleep(0.3)
drain(4)
print("--- lines so far (last 20) ---")
for l in lines_buf[-20:]:
    print(l)

lines_buf.clear()
print("=== [2] u: selftest upload ===")
s.write(b'u\n')
time.sleep(0.3)
drain(15)
print("--- ALL lines during upload (%d) ---" % len(lines_buf))
for l in lines_buf:
    print(l)

s.close()
