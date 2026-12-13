import time, serial
from serial.tools import list_ports

deadline = time.time() + 200
log = lambda *a: print(*a, flush=True)
log("Waiting for application CDC port (VID303A:PID4003) to verify new firmware...")

seen_bad = set()
while time.time() < deadline:
    cdc = [p for p in list_ports.comports() if p.vid == 0x303A and p.pid == 0x4003]
    dl = [p for p in list_ports.comports() if p.vid == 0x303A and p.pid == 0x1001]
    if cdc:
        port = cdc[0].device
        log(f"FOUND application port {port}")
        time.sleep(2)
        try:
            s = serial.Serial(port, 115200, timeout=0.5)
            s.reset_input_buffer()
            time.sleep(0.3)
            for cmd in (b'i\n', b'h\n'):
                s.write(cmd)
                time.sleep(1.0)
                data = b''
                while s.in_waiting:
                    data += s.read(s.in_waiting)
                    time.sleep(0.05)
                log(f"[{cmd.decode().strip()}] " + data.decode(errors='replace').replace('\r','').strip())
            s.close()
        except Exception as e:
            log("serial error:", repr(e))
        log("VERIFY DONE")
        break
    else:
        state = "DL(1001)" if dl else "(no 303A)"
        if state not in seen_bad:
            log(f"... still waiting, current: {state}")
            seen_bad.add(state)
    time.sleep(0.5)
else:
    log("TIMEOUT: application port never appeared")
