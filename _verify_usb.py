import serial, time, serial.tools.list_ports

def find_cdc():
    for p in serial.tools.list_ports.comports():
        hw = (p.hwid or '').upper()
        if '303A' in hw and '4003' in hw:
            return p.device
    return None

port = find_cdc() or 'COM17'
s = serial.Serial(port, 115200, timeout=1)
s.setDTR(False); s.setRTS(False)
time.sleep(0.3); s.reset_input_buffer()

def drain(sec):
    out=[]; t0=time.time()
    while time.time()-t0<sec:
        try:
            d=s.read(4096)
            if d: out.append(d.decode('utf-8','replace'))
        except Exception as e:
            print('read err', e); break
    return ''.join(out)

drain(0.5)
for cmd, label in [(b'i\n','INFO'), (b'h\n','HEAP'), (b'l\n','TRACKS'), (b'w\n','USB-DISK TOGGLE')]:
    print(f"=== {label} ===")
    s.write(cmd)
    time.sleep(0.3)
    out = drain(2)
    # filter out the periodic lvgl/ui tick noise
    for l in out.splitlines():
        if ('lvgl:' in l or 'ui tick' in l or 'synth:' in l):
            continue
        if l.strip():
            print(l)
s.close()
