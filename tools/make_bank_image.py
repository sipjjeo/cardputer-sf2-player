#!/usr/bin/env python3
"""
make_bank_image.py - 把 SF2 打包成可以烧到 soundfile 分区的镜像

用法:
    py -3 make_bank_image.py ..\\assets\\Roland_SCC-1_scc1t2.sf2 --part-size 0x5F0000

输出:
    build/soundfile.bin    （按分区大小补齐，可直接 esptool 写 0x210000）
"""
import argparse
import os
import struct
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("sf2")
    ap.add_argument("--part-size", default="0x5F0000")
    ap.add_argument("--out", default="build/soundfile.bin")
    args = ap.parse_args()

    part_size = int(args.part_size, 0)
    data = open(args.sf2, "rb").read()
    if data[:4] != b"RIFF":
        sys.exit("not a RIFF/SF2 file")

    riff_len = struct.unpack_from("<I", data, 4)[0] + 8
    print(f"file      : {len(data)} bytes (RIFF says {riff_len})")
    print(f"partition : {part_size} bytes ({part_size/1024/1024:.2f} MB)")

    if riff_len > part_size:
        sys.exit("bank does not fit into the partition")

    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    with open(args.out, "wb") as fh:
        fh.write(data)
        fh.write(b"\xff" * (part_size - len(data)))

    print(f"image     : {args.out}")
    print()
    print("flash with:")
    print(f"  esptool.py -p COMx -b 921600 write_flash 0x210000 {args.out}")


if __name__ == "__main__":
    main()
