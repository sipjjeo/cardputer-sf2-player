import serial, time
from serial.tools import list_ports

def show(tag):
    print(f"=== {tag} ===")
    for p in list_ports.comports():
        vid = f"{p.vid:04X}" if p.vid else "----"
        pid = f"{p.pid:04X}" if p.pid else "----"
        print(f"  {p.device:8} VID={vid} PID={pid}  {p.description}")

show("BEFORE")
print(">>> sending 'o' to COM17 (reboot into ROM download mode)")
try:
    s = serial.Serial('COM17', 115200, timeout=1)
    time.sleep(0.2)
    s.reset_input_buffer()
    s.write(b'o\n')
    s.flush()
    time.sleep(0.3)
    s.close()
    print(">>> sent o")
except Exception as e:
    print(">>> ERR opening COM17:", repr(e))

for i in range(15):
    time.sleep(1)
    ports = [(p.device, p.vid, p.pid) for p in list_ports.comports()]
    line = " ".join(f"{d}({v:04X}:{q:04X})" if v else f"{d}(----)" for d, v, q in ports)
    print(f"t+{i+1:02d}s: {line}")
