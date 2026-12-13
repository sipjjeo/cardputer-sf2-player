import subprocess, time, sys
from serial.tools import list_ports

BUILD = r"E:\AI_PROD\cardputer-sf2-player-v0.7-release\cardputer-sf2-player\build"
PY = sys.executable
DL_PID = 0x1001          # ROM USB Serial/JTAG download mode
IMAGE = "soundfile_fluid.bin"   # FluidR3_GS bank image (0x210000)

def log(*a):
    print(*a, flush=True)

seen = set()
deadline = time.time() + 240
log("SOUNDFILE-FLASH monitor started. Waiting for ROM download port (VID303A:PID1001)...")
log("Will write %s -> 0x210000 (only soundfile partition, app untouched)" % IMAGE)

flashed = False
while time.time() < deadline and not flashed:
    ports = [p for p in list_ports.comports()
             if p.vid == 0x303A and p.pid == DL_PID]
    for p in ports:
        tag = (p.device, p.serial_number)
        if tag in seen:
            continue
        seen.add(tag)
        log("\n>>> probe %s" % p.device)
        try:
            r = subprocess.run(
                [PY, "-m", "esptool", "--port", p.device, "--chip", "esp32s3",
                 "--connect-attempts", "1", "flash-id"],
                capture_output=True, text=True, timeout=40)
            out = (r.stdout or "") + (r.stderr or "")
            ok = (r.returncode == 0) and ("fatal error" not in out.lower())
            log("    probe rc=%d ok=%s" % (r.returncode, ok))
        except Exception as e:
            log("    probe EXC", repr(e))
            ok = False
        if not ok:
            continue

        log(">>> CONNECT OK. Writing soundfile partition...")
        cmd = [PY, "-m", "esptool", "--port", p.device, "--chip", "esp32s3",
               "--baud", "460800", "write_flash", "0x210000", IMAGE]
        try:
            fr = subprocess.run(cmd, cwd=BUILD, capture_output=True, text=True, timeout=180)
            fout = (fr.stdout or "") + (fr.stderr or "")
            log(">>> FLASH rc=%d" % fr.returncode)
            log("\n".join(fout.strip().splitlines()[-20:]))
            if fr.returncode == 0 and "fatal error" not in fout.lower():
                flashed = True
                log("\n*** SOUNDFILE FLASH SUCCESS ***")
        except Exception as e:
            log(">>> FLASH EXC", repr(e))
    if not ports and int(time.time()) % 5 == 0:
        log("... still waiting for download port")
    time.sleep(0.5)

if not flashed:
    log("\n*** TIMEOUT: no usable download port found. ***")
