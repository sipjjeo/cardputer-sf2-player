import subprocess, time, sys, os
from serial.tools import list_ports

BUILD = r"E:\AI_PROD\cardputer-sf2-player-v0.7-release\cardputer-sf2-player\firmware\build"
PY = sys.executable
CDC_PID = 0x4003          # TinyUSB CDC (running app) - skip
DL_PID  = 0x1001          # ROM USB Serial/JTAG (download mode) - want this

def log(*a):
    print(*a, flush=True)

seen = set()
deadline = time.time() + 240
log("AUTO-FLASH monitor started. Waiting for a ROM download port (VID303A:PID1001)...")
log("Current ports:")
for p in list_ports.comports():
    log(f"  {p.device} {p.vid:04X}:{p.pid:04X} {p.description}" if p.vid else f"  {p.device} ---- {p.description}")

flashed = False
while time.time() < deadline and not flashed:
    ports = [p for p in list_ports.comports()
             if p.vid == 0x303A and p.pid == DL_PID]
    for p in ports:
        tag = (p.device, p.serial_number)
        if tag in seen:
            continue
        seen.add(tag)
        log(f"\n>>> probe {p.device} {p.vid:04X}:{p.pid:04X} sn={p.serial_number}")
        try:
            r = subprocess.run(
                [PY, "-m", "esptool", "--port", p.device, "--chip", "esp32s3",
                 "--connect-attempts", "1", "flash-id"],
                capture_output=True, text=True, timeout=40)
            out = (r.stdout or "") + (r.stderr or "")
            ok = (r.returncode == 0) and ("fatal error" not in out.lower())
            log("    probe rc=%d ok=%s" % (r.returncode, ok))
            log("    " + " | ".join(out.strip().splitlines()[-3:]))
        except Exception as e:
            log("    probe EXC", repr(e))
            ok = False
        if not ok:
            continue

        log(f">>> CONNECT OK on {p.device}. FLASHING final firmware...")
        cmd = [PY, "-m", "esptool", "--port", p.device, "--chip", "esp32s3",
               "--baud", "460800", "write_flash",
               "0x0", "bootloader/bootloader.bin",
               "0x8000", "partition_table/partition-table.bin",
               "0x10000", "cardputer_sf2_player.bin"]
        try:
            fr = subprocess.run(cmd, cwd=BUILD, capture_output=True, text=True, timeout=180)
            fout = (fr.stdout or "") + (fr.stderr or "")
            log(">>> FLASH rc=%d" % fr.returncode)
            log("\n".join(fout.strip().splitlines()[-25:]))
            if fr.returncode == 0 and "fatal error" not in fout.lower():
                flashed = True
                log("\n*** FLASH SUCCESS *** final firmware written via %s" % p.device)
        except Exception as e:
            log(">>> FLASH EXC", repr(e))
    if not ports and int(time.time()) % 5 == 0:
        log("... still waiting for download port")
    time.sleep(0.5)

if not flashed:
    log("\n*** TIMEOUT: no usable download port found. ***")
