"""Shrink a SoundFont 2 file so it fits an ESP32-S3 without PSRAM.

The ESP-MIDI parser keeps a per-generator index in RAM, and a full GS bank
(Roland SCC-1: 19,293 generators over 1,331 zones) simply does not fit in the
~170 KB of contiguous heap the Cardputer has. This tool rewrites the file with
fewer zones per instrument and without modulators, which shrinks both the index
and the flash image while keeping every preset playable.

    py -3 tools/sf2_slim.py in.sf2 --out slim.sf2 --keep-zones 1
"""
import argparse
import struct

# generators worth keeping: ranges, sample binding, tuning, envelopes, level
KEEP_GENS = {
    17,   # pan
    34,   # attackVolEnv
    36,   # decayVolEnv
    37,   # sustainVolEnv
    38,   # releaseVolEnv
    43,   # keyRange
    44,   # velRange
    48,   # initialAttenuation
    51,   # coarseTune
    52,   # fineTune
    53,   # sampleID
    54,   # sampleModes
    58,   # overridingRootKey
}
OP_INSTRUMENT = 41
OP_SAMPLE_ID = 53
OP_KEY_RANGE = 43


def walk(buf, off, end):
    while off + 8 <= end:
        cid = buf[off:off + 4]
        size = struct.unpack_from("<I", buf, off + 4)[0]
        yield cid, off + 8, size
        if cid == b"LIST":
            yield from walk(buf, off + 12, off + 8 + size)
        off += 8 + size + (size & 1)


def chunk(cid, body):
    out = cid + struct.pack("<I", len(body)) + body
    return out + (b"\x00" if len(body) & 1 else b"")


def name20(s):
    raw = s.encode() if isinstance(s, str) else s
    return raw.ljust(20, b"\x00")[:20]


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


class Bank:
    def __init__(self, path):
        b = open(path, "rb").read()
        assert b[:4] == b"RIFF" and b[8:12] == b"sfbk", "not an SF2 file"
        ch = {}
        for cid, off, size in walk(b, 12, len(b)):
            if cid != b"LIST":
                ch[cid] = b[off:off + size]
        self.info = b[12:]

        self.phdr = [dict(zip("name preset bank bag lib genre morph".split(),
                              (ch[b"phdr"][i * 38:i * 38 + 20],
                               u16(ch[b"phdr"], i * 38 + 20),
                               u16(ch[b"phdr"], i * 38 + 22),
                               u16(ch[b"phdr"], i * 38 + 24),
                               u16(ch[b"phdr"], i * 38 + 26),
                               u16(ch[b"phdr"], i * 38 + 28),
                               u16(ch[b"phdr"], i * 38 + 30))))
                     for i in range(len(ch[b"phdr"]) // 38)]

        self.inst = [(ch[b"inst"][i * 22:i * 22 + 20], u16(ch[b"inst"], i * 22 + 20))
                     for i in range(len(ch[b"inst"]) // 22)]

        self.shdr = []
        for i in range(len(ch[b"shdr"]) // 46):
            o = ch[b"shdr"][i * 46:(i + 1) * 46]
            self.shdr.append(dict(
                name=o[:20],
                start=struct.unpack_from("<I", o, 20)[0],
                end=struct.unpack_from("<I", o, 24)[0],
                loopstart=struct.unpack_from("<I", o, 28)[0],
                loopend=struct.unpack_from("<I", o, 32)[0],
                rate=struct.unpack_from("<I", o, 36)[0],
                origpitch=o[40],
                pitchadj=struct.unpack_from("<b", o, 41)[0],
                link=struct.unpack_from("<H", o, 42)[0],
                stype=struct.unpack_from("<H", o, 44)[0],
            ))

        self.pgen = [(u16(ch[b"pgen"], i * 4), struct.unpack_from("<h", ch[b"pgen"], i * 4 + 2)[0])
                     for i in range(len(ch[b"pgen"]) // 4)]
        self.pbag = [(u16(ch[b"pbag"], i * 4), u16(ch[b"pbag"], i * 4 + 2))
                     for i in range(len(ch[b"pbag"]) // 4)]
        self.igen = [(u16(ch[b"igen"], i * 4), struct.unpack_from("<h", ch[b"igen"], i * 4 + 2)[0])
                     for i in range(len(ch[b"igen"]) // 4)]
        self.ibag = [(u16(ch[b"ibag"], i * 4), u16(ch[b"ibag"], i * 4 + 2))
                     for i in range(len(ch[b"ibag"]) // 4)]

        self.smpl = ch[b"smpl"]
        self.ifil = (2, 1)

    # ---- helpers -------------------------------------------------------
    def preset_zones(self, i):
        return range(self.phdr[i]["bag"], self.phdr[i + 1]["bag"])

    def inst_zones(self, i):
        return range(self.inst[i][1], self.inst[i + 1][1])

    def zone_gens(self, bag, z):
        return range(bag[z][0], bag[z + 1][0])


def slim(bank, keep_zones, preset_filter):
    # 1. preset selection
    keep_presets = []
    for i, p in enumerate(bank.phdr[:-1]):
        if preset_filter and (p["bank"], p["preset"]) not in preset_filter:
            continue
        keep_presets.append(i)

    # 2. instruments referenced by those presets
    keep_insts = set()
    for pi in keep_presets:
        for z in bank.preset_zones(pi):
            for g, a in bank.pgen[bank.zone_gens(bank.pbag, z).start:bank.zone_gens(bank.pbag, z).stop]:
                if g == OP_INSTRUMENT and 0 <= a < len(bank.inst) - 1:
                    keep_insts.add(a)
    keep_insts = sorted(keep_insts)

    # 3. per instrument keep the zones that cover the widest key range
    inst_zones = {}
    for ii in keep_insts:
        zones = list(bank.inst_zones(ii))
        scored = []
        for z in zones:
            lo, hi = 0, 127
            for g, a in bank.igen[bank.zone_gens(bank.ibag, z).start:bank.zone_gens(bank.ibag, z).stop]:
                if g == OP_KEY_RANGE:
                    lo, hi = a & 0xFF, (a >> 8) & 0xFF
                    break
            scored.append((hi - lo, z))
        scored.sort(reverse=True)
        inst_zones[ii] = sorted(z for _, z in scored[:keep_zones])

    # 4. samples used by the surviving generators
    used_samples = set()
    for ii, zs in inst_zones.items():
        for z in zs:
            for g, a in bank.igen[bank.zone_gens(bank.ibag, z).start:bank.zone_gens(bank.ibag, z).stop]:
                if g == OP_SAMPLE_ID and 0 <= a < len(bank.shdr) - 1:
                    used_samples.add(a)
    used_samples = sorted(used_samples)

    # 5. repack sample data (4 byte aligned)
    new_smpl = bytearray()
    smap = {}
    new_shdr = []
    for si in used_samples:
        s = bank.shdr[si]
        while len(new_smpl) % 4:
            new_smpl += b"\x00"
        base = len(new_smpl) // 2
        new_smpl += bank.smpl[s["start"] * 2:s["end"] * 2]
        smap[si] = len(new_shdr)
        new_shdr.append(dict(s, start=0, end=s["end"] - s["start"],
                             loopstart=max(0, s["loopstart"] - s["start"]),
                             loopend=max(0, s["loopend"] - s["start"])))
        # offsets stay relative to the sample start for this copy
        new_shdr[-1]["abs_start"] = base

    # 6. rebuild instrument tables
    new_igen = []
    new_ibag = []
    inst_bag = {}
    for ii in keep_insts:
        inst_bag[ii] = len(new_ibag)
        for z in inst_zones[ii]:
            gen_start = len(new_igen)
            for g, a in bank.igen[bank.zone_gens(bank.ibag, z).start:bank.zone_gens(bank.ibag, z).stop]:
                if g == 0:
                    continue
                if g == OP_SAMPLE_ID:
                    if a not in smap:
                        continue
                    a = smap[a]
                elif g not in KEEP_GENS:
                    continue
                new_igen.append((g, a))
            new_igen.append((0, 0))          # terminal record per zone
            new_ibag.append((gen_start, 0))

    # 7. rebuild preset tables
    new_pgen = []
    new_pbag = []
    preset_bag = {}
    keep_inst_set = set(keep_insts)
    for pi in keep_presets:
        preset_bag[pi] = len(new_pbag)
        for z in bank.preset_zones(pi):
            gen_start = len(new_pgen)
            for g, a in bank.pgen[bank.zone_gens(bank.pbag, z).start:bank.zone_gens(bank.pbag, z).stop]:
                if g == 0:
                    continue
                if g == OP_INSTRUMENT and a not in keep_inst_set:
                    continue
                new_pgen.append((g, a))
            new_pgen.append((0, 0))
            new_pbag.append((gen_start, 0))

    new_pbag.append((len(new_pgen), 0))       # terminal
    new_ibag.append((len(new_igen), 0))

    # 8. serialise
    phdr = b""
    for pi in keep_presets:
        p = bank.phdr[pi]
        phdr += p["name"] + struct.pack("<HHHIII", p["preset"], p["bank"], preset_bag[pi],
                                        p["lib"], p["genre"], p["morph"])
    phdr += name20("EOP") + struct.pack("<HHHIII", 0, 0, len(new_pbag) - 1, 0, 0, 0)

    inst = b""
    for ii in keep_insts:
        inst += bank.inst[ii][0] + struct.pack("<H", inst_bag[ii])
    inst += name20("EOI") + struct.pack("<H", len(new_ibag) - 1)

    shdr = b""
    for s in new_shdr:
        shdr += (s["name"] + struct.pack("<IIIIIBbHH", s["abs_start"], s["abs_start"] + s["end"],
                                         s["abs_start"] + s["loopstart"], s["abs_start"] + s["loopend"],
                                         s["rate"], s["origpitch"], s["pitchadj"], s["link"], s["stype"]))
    shdr += name20("EOS") + struct.pack("<IIIIIBbHH", 0, 0, 0, 0, 0, 0, 0, 0, 0)

    pdta = b"pdta"
    pdta += chunk(b"phdr", phdr)
    pdta += chunk(b"pbag", b"".join(struct.pack("<HH", g, m) for g, m in new_pbag))
    pdta += chunk(b"pmod", b"\x00" * 10)
    pdta += chunk(b"pgen", b"".join(struct.pack("<Hh", g, a) for g, a in new_pgen))
    pdta += chunk(b"inst", inst)
    pdta += chunk(b"ibag", b"".join(struct.pack("<HH", g, m) for g, m in new_ibag))
    pdta += chunk(b"imod", b"\x00" * 10)
    pdta += chunk(b"igen", b"".join(struct.pack("<Hh", g, a) for g, a in new_igen))
    pdta += chunk(b"shdr", shdr)

    info = b"INFO"
    for cid, off, size in walk(bank.info, 12, len(bank.info)):
        pass
    info = b"INFO"
    info += chunk(b"ifil", struct.pack("<HH", *bank.ifil))
    info += chunk(b"INAM", b"SCC-1 slim\x00")

    sdta = b"sdta" + chunk(b"smpl", bytes(new_smpl))

    body = b"sfbk" + chunk(b"LIST", info) + chunk(b"LIST", sdta) + chunk(b"LIST", pdta)
    out = b"RIFF" + struct.pack("<I", len(body)) + body

    stats = dict(presets=len(keep_presets), insts=len(keep_insts),
                 zones=len(new_ibag) - 1, gens=len(new_igen),
                 samples=len(new_shdr), smpl=len(new_smpl))
    return out, stats


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("--out", required=True)
    ap.add_argument("--keep-zones", type=int, default=1,
                    help="zones kept per instrument (widest key range wins)")
    ap.add_argument("--bank", type=int, action="append",
                    help="only keep this bank (repeatable)")
    args = ap.parse_args()

    bank = Bank(args.src)
    preset_filter = None
    if args.bank:
        preset_filter = {(p["bank"], p["preset"]) for p in bank.phdr[:-1] if p["bank"] in args.bank}

    data, st = slim(bank, args.keep_zones, preset_filter)
    open(args.out, "wb").write(data)
    print(f"presets {st['presets']}, instruments {st['insts']}, zones {st['zones']}, "
          f"generators {st['gens']}, samples {st['samples']}")
    print(f"sample data {st['smpl'] / 1048576:.2f} MB, file {len(data) / 1048576:.2f} MB -> {args.out}")


if __name__ == "__main__":
    main()
