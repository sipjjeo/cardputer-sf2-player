"""Quick probe: rebuild an SF2 with the sdta/smpl chunk emptied.

Used only to find out whether esp_midi's parser fails because it tries to
pull the whole sample area into RAM. Not a usable sound font afterwards.
"""
import struct
import sys


def chunks(buf):
    """Yield (id, payload_offset, payload_size) for the top-level RIFF body."""
    pos = 12
    while pos + 8 <= len(buf):
        cid = buf[pos:pos + 4]
        size = struct.unpack_from("<I", buf, pos + 4)[0]
        yield cid, pos + 8, size
        pos += 8 + size + (size & 1)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    buf = open(src, "rb").read()
    assert buf[:4] == b"RIFF" and buf[8:12] == b"sfbk"

    out = bytearray()
    for cid, off, size in chunks(buf):
        body = buf[off:off + size]
        if cid == b"LIST" and body[:4] == b"sdta":
            # keep only an empty 16 bit sample area
            inner = struct.pack("<4sI", b"smpl", 4) + b"\x00\x00\x00\x00"
            body = b"sdta" + inner
        out += cid + struct.pack("<I", len(body)) + body
        if len(body) & 1:
            out += b"\x00"

    riff = b"RIFF" + struct.pack("<I", len(out) + 4) + b"sfbk" + bytes(out)
    open(dst, "wb").write(riff)
    print(f"in  {len(buf):>9} bytes")
    print(f"out {len(riff):>9} bytes -> {dst}")


if __name__ == "__main__":
    main()
