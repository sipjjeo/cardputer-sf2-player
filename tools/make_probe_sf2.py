"""Build a tiny but valid SF2 (one preset, one sample) to test the pipeline."""
import math
import struct
import sys


def chunk(cid, body):
    out = cid + struct.pack("<I", len(body)) + body
    if len(body) & 1:
        out += b"\x00"
    return out


def name20(s):
    return s.encode().ljust(20, b"\x00")[:20]


def gen(oper, amount):
    return struct.pack("<Hh", oper, amount)


def main():
    dst = sys.argv[1]

    # 64 frames of a sine, looping the whole thing
    frames = 64
    pcm = bytearray()
    for i in range(frames):
        v = int(20000 * math.sin(2 * math.pi * i / frames))
        pcm += struct.pack("<h", v)
    smpl = bytes(pcm)

    info = b"INFO"
    info += chunk(b"ifil", struct.pack("<HH", 2, 1))
    info += chunk(b"INAM", b"Probe Tone\x00")

    sdta = b"sdta" + chunk(b"smpl", smpl)

    pdta = b"pdta"

    # phdr: preset 0 / bank 0, one zone, then EOP
    phdr = name20("Probe") + struct.pack("<HHHIII", 0, 0, 0, 0, 0, 0)
    phdr += name20("EOP") + struct.pack("<HHHIII", 0, 0, 1, 0, 0, 0)
    pdta += chunk(b"phdr", phdr)

    pbag = struct.pack("<HH", 0, 0) * 2          # one zone + terminal
    pdta += chunk(b"pbag", pbag)

    pdta += chunk(b"pmod", b"\x00" * 10)          # single terminal modulator

    pgen = gen(41, 0) + gen(0, 0)                 # instrument 0, then terminal
    pdta += chunk(b"pgen", pgen)

    inst = name20("ProbeInst") + struct.pack("<H", 0)
    inst += name20("EOI") + struct.pack("<H", 1)
    pdta += chunk(b"inst", inst)

    ibag = struct.pack("<HH", 0, 0) * 2
    pdta += chunk(b"ibag", ibag)

    pdta += chunk(b"imod", b"\x00" * 10)

    igen = b""
    igen += gen(43, 0)          # keyRange 0..0 -> 0..127 via low byte packing below
    igen = b""
    igen += gen(43, (0 << 8) | 127)   # keyRange lo=0 hi=127
    igen += gen(44, (0 << 8) | 127)   # velRange
    igen += gen(53, 0)                # sampleID 0
    igen += gen(54, 1)                # sampleModes: continuous loop
    igen += gen(58, 60)               # overridingRootKey
    igen += gen(51, 0)                # coarseTune
    igen += gen(52, 0)                # fineTune
    igen += gen(48, 0)                # initialAttenuation
    igen += gen(0, 0)                 # terminal
    pdta += chunk(b"igen", igen)

    # shdr: one sample spanning the whole smpl area, loop 4..60
    shdr = name20("ProbeWave") + struct.pack("<IIIIIBbHH",
                                             0, frames, 4, 60, 22050, 60, 0, 0, 1)
    shdr += name20("EOS") + struct.pack("<IIIIIBbHH", 0, 0, 0, 0, 0, 0, 0, 0, 0)
    pdta += chunk(b"shdr", shdr)

    body = b"sfbk" + chunk(b"LIST", info) + chunk(b"LIST", sdta) + chunk(b"LIST", pdta)
    out = b"RIFF" + struct.pack("<I", len(body)) + body
    open(dst, "wb").write(out)
    print(f"wrote {len(out)} bytes -> {dst}")


if __name__ == "__main__":
    main()
