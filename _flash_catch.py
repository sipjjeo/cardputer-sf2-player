"""Try to catch the ROM USB Serial/JTAG (COM8) window by repeatedly
rebooting via the CDC console while polling COM8, then invoke esptool."""
import serial, time, threading, subprocess, serial.tools.list_ports, sys

IDF_PY = r"C:/Espressif/python_env/idf5.4_py3.12_env/Scripts/python.exe"
stop = threading.Event()

def rebooter():
    i = 0
    while not stop.is_set() and i < 80:
        try:
            s = serial.Serial('COM17', 115200, timeout=0.2)
            s.setDTR(False); s.setRTS(False); time.sleep(0.05)
            s.write(b'r\n')
            s.close()
        except Exception:
            pass
        i += 1
        time.sleep(0.3)

t = threading.Thread(target=rebooter, daemon=True)
t.start()

# Poll for COM8 with a try-open
caught = False
for i in range(200):
    try:
        s = serial.Serial('COM8', 115200, timeout=0.1)
        s.close()
        print("COM8 opened at poll", i)
        caught = True
        break
    except Exception:
        pass
    time.sleep(0.03)

stop.set()
print("caught:", caught)
