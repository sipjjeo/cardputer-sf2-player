#!/usr/bin/env python3
"""Copy SoundFont banks onto the Cardputer-ADV TF card.

The card shows up as a removable drive on Windows. The firmware looks for
.sf2 files in three places on the card:

    /sf2/    preferred, dedicated library folder
    /midi/   next to the songs
    /       card root

This script copies the chosen banks into /sf2/ and creates the /midi/
folder if it is missing, so the player finds them on the next boot.

usage:
    python copy_banks_to_card.py                    # list the drives it can see
    python copy_banks_to_card.py --drive E:         # copy every bank
    python copy_banks_to_card.py --drive E: --only GM_Roland TimGM6mb
    python copy_banks_to_card.py --drive E: --all --yes
"""
import argparse
import os
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SF2_DIR = os.path.normpath(os.path.join(HERE, "..", "sf2"))
M5_PORTS = ("VID_303A",)


def list_drives():
    """Show the removable drives that could be the card."""
    import ctypes
    import string

    drives = []
    bitmask = ctypes.windll.kernel32.GetLogicalDrives()
    for letter in string.ascii_uppercase:
        if not bitmask & 1 << (ord(letter) - 65):
            continue
        root = letter + ":\\"
        dtype = ctypes.c_uint(0)
        try:
            ctypes.windll.kernel32.GetDriveTypeW(ctypes.c_wchar_p(root))
        except Exception:
            continue
        # 2 = removable, 3 = fixed
        dtype = ctypes.windll.kernel32.GetDriveTypeW(ctypes.c_wchar_p(root))
        name = ""
        buf = ctypes.create_unicode_buffer(261)
        if ctypes.windll.kernel32.GetVolumeInformationW(
                ctypes.c_wchar_p(root), buf, 261, None, None, None, None, 0):
            name = buf.value
        drives.append((letter + ":", dtype, name))
    return drives


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--drive", help="the card, e.g. E:")
    ap.add_argument("--only", nargs="+", help="copy only these bank names")
    ap.add_argument("--all", action="store_true",
                    help="copy every bank in sf2/ (about 66 MB)")
    ap.add_argument("--yes", action="store_true", help="do not ask")
    ap.add_argument("--list", action="store_true", help="only list the drives")
    args = ap.parse_args()

    drives = list_drives()
    if args.list or not args.drive:
        print("drives on this machine:")
        for d, dtype, name in drives:
            kind = {2: "removable", 3: "fixed"}.get(dtype, str(dtype))
            print("  %-4s %-10s %s" % (d, kind, name))
        if not args.drive:
            print("\npass --drive <letter:> to copy, e.g. --drive E:")
            return 0

    drive = args.drive.rstrip("\\/")
    root = drive + "/"
    if not os.path.isdir(root):
        print("no such drive: %s" % root)
        return 1

    banks = sorted(f for f in os.listdir(SF2_DIR) if f.lower().endswith(".sf2"))
    if args.only:
        wanted = set(args.only)
        banks = [b for b in banks
                 if b in wanted or os.path.splitext(b)[0] in wanted]
        if not banks:
            print("none of the requested banks are in %s" % SF2_DIR)
            print("available:")
            for b in sorted(os.listdir(SF2_DIR)):
                if b.lower().endswith(".sf2"):
                    print("  " + b)
            return 1

    if not args.all and not args.only:
        print("%d banks available in %s" % (len(banks), SF2_DIR))
        for b in banks:
            print("  %-40s %6.2f MB" % (b, os.path.getsize(
                os.path.join(SF2_DIR, b)) / 1048576))
        print("\nre-run with --only <name> or --all to copy")
        return 0

    total = sum(os.path.getsize(os.path.join(SF2_DIR, b)) for b in banks)
    print("about %.1f MB to copy" % (total / 1048576))
    if not args.yes:
        if input("copy %d banks to %s/sf2/? [y/N] " % (len(banks), drive)).lower() != "y":
            print("cancelled")
            return 0

    dest = os.path.join(root, "sf2")
    os.makedirs(dest, exist_ok=True)
    # the firmware also looks here; make sure it exists
    os.makedirs(os.path.join(root, "midi"), exist_ok=True)

    for b in banks:
        src = os.path.join(SF2_DIR, b)
        dst = os.path.join(dest, b)
        print("  %-40s -> /sf2/" % b)
        shutil.copyfile(src, dst)

    print("\ndone: %d banks in %s/sf2" % (len(banks), drive))
    print("eject the card safely, put it in the Cardputer-ADV, power on,")
    print("then go to page 6 (SOUNDFONT) and press ENT on the bank you want")
    return 0


if __name__ == "__main__":
    sys.exit(main())
