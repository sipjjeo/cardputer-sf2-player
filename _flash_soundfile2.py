import subprocess, time, sys
from serial.tools import list_ports

BUILD = r"E:\AI_PROD\cardputer-sf2-player-v0.7-release\cardputer-sf2-player\build"
PY = sys.executable
DL_PID = 0x1001
IMAGE = "soundfile_roland.bin"
BAUD = "115200"          # conservative: last attempt dropped at 460800

def log(*a):
    print(*a, flush=True)

deadline = time.time() + 300
log("SOUNDFILE-FLASH v2 started. Baud=%s, image=%s -> 0x210000" % (BAUD, IMAGE))
log("Waiting for ROM download port (VID303A:PID1001)...")

last_try = 0
flashed = False
while time.time() < deadline and not flashed:
    ports = [p for p in list_ports.comports()
             if p.vid == 0x303A and p.pid == DL_PID]
    now = time.time()
    if ports and (now - last_try) > 8:   # allow retry on same port after a cooldown
        p = ports[0]
        last_try = now
        log("\n>>> found %s, probing..." % p.device)
        try:
            r = subprocess.run(
                [PY, "-m", "esptool", "--port", p.device, "--chip", "esp32s3",
                 "--connect-attempts", "2", "flash-id"],
                capture_output=True, text=True, timeout=40)
            out = (r.stdout or "") + (r.stderr or "")
            ok = (r.returncode == 0) and ("fatal error" not in out.lower())
            log("    probe rc=%d ok=%s" % (r.returncode, ok))
        except Exception as e:
            log("    probe EXC", repr(e))
            ok = False
        if not ok:
            continue

        log(">>> CONNECT OK. Writing soundfile partition @115200...")
        cmd = [PY, "-m", "esptool", "--port", p.device, "--chip", "esp32s3",
               "--baud", BAUD, "write_flash", "0x210000", IMAGE]
        try:
            fr = subprocess.run(cmd, cwd=BUILD, capture_output=True, text=True, timeout=240)
            fout = (fr.stdout or "") + (fr.stderr or "")
            log(">>> FLASH rc=%d" % fr.returncode)
            log("\n".join(fout.strip().splitlines()[-18:]))
            if fr.returncode == 0 and "Hash of data verified" in fout:
                flashed = True
                log("\n*** SOUNDFILE FLASH SUCCESS (hash verified) ***")
            else:
                log(">>> not verified, will retry on next port detection")
        except Exception as e:
            log(">>> FLASH EXC", repr(e))
    elif not ports and int(now) % 10 == 0:
        log("... still waiting for download port")
    time.sleep(0.5)

if not flashed:
    log("\n*** TIMEOUT / FAILED: soundfile not written. ***")
