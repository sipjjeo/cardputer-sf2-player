#!/usr/bin/env python3
"""
sf2_inspect.py -- SoundFont 2 结构体检工具（无第三方依赖）

用途：在把 SF2 塞进 MCU flash 之前，先算清楚它到底占多少、采样率/位深/声道如何、
哪些 sample 实际被 preset 引用、索引结构要吃掉多少 RAM。

用法：
    py -3 sf2_inspect.py <bank.sf2> [--presets] [--csv out.csv]
"""

import argparse
import collections
import os
import struct
import sys

# ---- SF2 generator opcodes we care about -------------------------------------
GEN_INSTRUMENT = 41
GEN_KEYRANGE = 43
GEN_VELRANGE = 44
GEN_SAMPLE_ID = 53
GEN_SAMPLE_MODES = 54


def read_chunks(data, start, end):
    """Yield (id, offset, size) for chunks in [start, end)."""
    pos = start
    while pos + 8 <= end:
        cid = data[pos:pos + 4]
        size = struct.unpack_from("<I", data, pos + 4)[0]
        body = pos + 8
        yield cid, body, size
        pos = body + size + (size & 1)
    if pos != end:
        pass


def find_list_chunks(data):
    """Return {'INFO': (start,end), 'sdta': ..., 'pdta': ...} plus top-level size."""
    assert data[0:4] == b"RIFF" and data[8:12] == b"sfbk", "not a SoundFont 2 file"
    riff_size = struct.unpack_from("<I", data, 4)[0]
    lists = {}
    for cid, body, size in read_chunks(data, 12, min(len(data), riff_size + 8)):
        if cid == b"LIST":
            kind = data[body:body + 4].decode("latin-1")
            lists[kind] = (body + 4, body + size)
        else:
            lists.setdefault("_toplevel", []).append((cid, body, size))
    return riff_size, lists


def parse_info(data, span):
    info = {}
    for cid, body, size in read_chunks(data, span[0], span[1]):
        key = cid.decode("latin-1")
        raw = data[body:body + size]
        if key == "ifil":
            major, minor = struct.unpack_from("<HH", raw, 0)
            info["version"] = f"{major}.{minor}"
        else:
            info[key] = raw.rstrip(b"\x00").decode("latin-1", "replace")
    return info


def parse_smpl(data, span):
    smpl_off = smpl_len = 0
    sm24_len = 0
    for cid, body, size in read_chunks(data, span[0], span[1]):
        if cid == b"smpl":
            smpl_off, smpl_len = body, size
        elif cid == b"sm24":
            sm24_len = size
    return smpl_off, smpl_len, sm24_len


def parse_pdta(data, span):
    chunks = {}
    for cid, body, size in read_chunks(data, span[0], span[1]):
        chunks[cid.decode("latin-1")] = (body, size)
    return chunks


def parse_sf2(path):
    data = open(path, "rb").read()
    riff_size, lists = find_list_chunks(data)
    info = parse_info(data, lists["INFO"]) if "INFO" in lists else {}
    smpl_off, smpl_len, sm24_len = parse_smpl(data, lists["sdta"]) if "sdta" in lists else (0, 0, 0)
    pdta = parse_pdta(data, lists["pdta"])

    def recs(name, size):
        if name not in pdta:
            return []
        off, ln = pdta[name]
        return [off + i for i in range(0, ln - size + 1, size)]

    # --- records -------------------------------------------------------------
    phdr = []
    for o in recs("phdr", 38):
        name = data[o:o + 20].split(b"\x00")[0].decode("latin-1", "replace")
        preset, bank, bag = struct.unpack_from("<HHH", data, o + 20)
        phdr.append({"name": name, "preset": preset, "bank": bank, "bag": bag})

    pbag = [struct.unpack_from("<HH", data, o) for o in recs("pbag", 4)]
    pmod = recs("pmod", 10)
    pgen = [struct.unpack_from("<HH", data, o) for o in recs("pgen", 4)]

    inst = []
    for o in recs("inst", 22):
        name = data[o:o + 20].split(b"\x00")[0].decode("latin-1", "replace")
        bag = struct.unpack_from("<H", data, o + 20)[0]
        inst.append({"name": name, "bag": bag})

    ibag = [struct.unpack_from("<HH", data, o) for o in recs("ibag", 4)]
    igen = [struct.unpack_from("<HH", data, o) for o in recs("igen", 4)]

    samples = []
    for o in recs("shdr", 46):
        name = data[o:o + 20].split(b"\x00")[0].decode("latin-1", "replace")
        start, end, ls, le, rate = struct.unpack_from("<IIIII", data, o + 20)
        orig, corr, link, stype = struct.unpack_from("<BbHH", data, o + 40)
        samples.append({"name": name, "start": start, "end": end, "loopstart": ls,
                        "loopend": le, "rate": rate, "orig": orig, "corr": corr,
                        "link": link, "type": stype, "len": max(0, end - start)})

    # --- reachability: preset -> pbag zones -> inst -> ibag zones -> igen ----
    used = set()
    preset_zones = []
    gen_hist = collections.Counter()

    for pi, p in enumerate(phdr[:-1]):  # last is EOP terminator
        nxt = phdr[pi + 1]["bag"]
        p_samples = set()
        p_bytes = 0
        for zi in range(p["bag"], nxt):
            if zi + 1 >= len(pbag):
                break
            g0 = pbag[zi][0]
            g1 = pbag[zi + 1][0]
            inst_id = None
            for gi in range(g0, g1):
                op, amt = pgen[gi]
                if op == GEN_INSTRUMENT:
                    inst_id = amt
            if inst_id is None or inst_id >= len(inst):
                continue
            i0 = inst[inst_id]["bag"]
            i1 = inst[inst_id + 1]["bag"] if inst_id + 1 < len(inst) else len(ibag)
            for izi in range(i0, i1):
                if izi + 1 >= len(ibag):
                    break
                b0 = ibag[izi][0]
                b1 = ibag[izi + 1][0]
                sid = None
                for gi in range(b0, b1):
                    op, amt = igen[gi]
                    gen_hist[op] += 1
                    if op == GEN_SAMPLE_ID:
                        sid = amt
                if sid is not None and sid < len(samples):
                    used.add(sid)
                    p_samples.add(sid)
            preset_zones.append({"bank": p["bank"], "preset": p["preset"],
                                 "name": p["name"], "inst": inst_id,
                                 "bank_preset": f"{p['bank']}:{p['preset']}",
                                 "n_samples": len(p_samples)})
        for sid in p_samples:
            p_bytes += samples[sid]["len"] * 2
        if preset_zones:
            preset_zones[-1]["bytes"] = p_bytes

    return {
        "path": path, "size": len(data), "riff_size": riff_size,
        "info": info, "smpl_len": smpl_len, "sm24_len": sm24_len,
        "phdr": phdr, "pbag": pbag, "pmod": pmod, "pgen": pgen,
        "inst": inst, "ibag": ibag, "igen": igen, "samples": samples,
        "used": used, "zones": preset_zones, "gen_hist": gen_hist,
    }


def human(n):
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return f"{n:.1f}{unit}" if unit != "B" else f"{n}B"
        n /= 1024


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("sf2")
    ap.add_argument("--presets", action="store_true", help="列出全部 preset")
    ap.add_argument("--csv", help="把 preset 明细导出 CSV")
    args = ap.parse_args()

    r = parse_sf2(args.sf2)
    samples = r["samples"]
    used = r["used"]

    print(f"file            : {os.path.basename(r['path'])}")
    print(f"size            : {human(r['size'])} ({r['size']} bytes)")
    print(f"sound engine    : {r['info'].get('isng','?')} / {r['info'].get('INAM','?')}")
    print(f"sf2 version     : {r['info'].get('version','?')}")
    print(f"smpl chunk      : {human(r['smpl_len'])}")
    print(f"sm24 chunk      : {human(r['sm24_len']) if r['sm24_len'] else 'none (16-bit only)'}")
    print()
    print(f"presets         : {len(r['phdr']) - 1}")
    print(f"instruments     : {len(r['inst']) - 1}")
    print(f"samples         : {len(samples) - 1}  (referenced: {len(used)})")
    print(f"pbag/pgen/pmod  : {len(r['pbag'])} / {len(r['pgen'])} / {len(r['pmod'])}")
    print(f"ibag/igen       : {len(r['ibag'])} / {len(r['igen'])}")
    print()

    # sample statistics
    rates = collections.Counter()
    stereo = collections.Counter()
    total_bytes = 0
    loop_bytes = 0
    referenced_bytes = 0
    long_loops = 0
    for i, s in enumerate(samples[:-1]):
        rates[s["rate"]] += 1
        st = {1: "mono", 2: "right", 4: "left"}.get(s["type"], f"type{s['type']}")
        stereo[st] += 1
        total_bytes += s["len"] * 2
        loop_bytes += max(0, s["loopend"] - s["loopstart"]) * 2
        if i in used:
            referenced_bytes += s["len"] * 2
        if s["loopend"] > s["loopstart"] and (s["loopend"] - s["loopstart"]) * 2 > 65536:
            long_loops += 1

    print("sample rates    : " + ", ".join(f"{k}Hz x{v}" for k, v in sorted(rates.items())))
    print("channel types   : " + ", ".join(f"{k} x{v}" for k, v in stereo.items()))
    print(f"sample bytes    : {human(total_bytes)} (referenced {human(referenced_bytes)})")
    print(f"loop bytes      : {human(loop_bytes)}")
    print(f"loops >64KB     : {long_loops}")
    print()

    # index RAM estimate (what a device-side parser must keep)
    est = (len(r["phdr"]) * 32 + len(r["pbag"]) * 8 + len(r["pgen"]) * 6 +
           len(r["inst"]) * 24 + len(r["ibag"]) * 8 + len(r["igen"]) * 6 +
           len(samples) * 56)
    print(f"index RAM est.  : {human(est)} (naive full parse)")
    print()

    banks = collections.Counter(p["bank"] for p in r["phdr"][:-1])
    print("banks           : " + ", ".join(f"bank{b} x{c}" for b, c in sorted(banks.items())))

    names = {0: "startAddrsOffset", 1: "endAddrsOffset", 2: "startloopAddrsOffset",
             3: "endloopAddrsOffset", 4: "startAddrsCoarseOffset", 8: "initialFilterFc",
             9: "initialFilterQ", 11: "pan", 15: "chorusEffectsSend", 16: "reverbEffectsSend",
             21: "delayVibLFO", 25: "delayModLFO", 33: "delayVolEnv", 34: "attackVolEnv",
             35: "holdVolEnv", 36: "decayVolEnv", 37: "sustainVolEnv", 38: "releaseVolEnv",
             41: "instrument", 43: "keyRange", 44: "velRange", 45: "startloopAddrsCoarseOffset",
             48: "initialAttenuation", 50: "endAddrsCoarseOffset", 51: "coarseTune",
             52: "fineTune", 53: "sampleID", 54: "sampleModes", 56: "scaleTuning",
             57: "exclusiveClass", 58: "overridingRootKey"}
    top = r["gen_hist"].most_common(16)
    print("igen opcodes    : " + ", ".join(f"{names.get(o, o)}x{c}" for o, c in top))

    gm = [z for z in r["zones"] if z["bank"] in (0, 128)]
    gm_bytes = sum(z.get("bytes", 0) for z in gm)
    print(f"GM subset (b0+b128): {len(gm)} presets, ~{human(gm_bytes)} sample data (dup-counted)")

    if args.presets:
        print("\nbank:prog  zones  name")
        for z in r["zones"]:
            print(f"{z['bank']:03d}:{z['preset']:03d}  {z['n_samples']:5d}  {z['name']}")

    if args.csv:
        import csv
        with open(args.csv, "w", newline="", encoding="utf-8") as fh:
            w = csv.writer(fh)
            w.writerow(["bank", "program", "name", "instrument", "sample_zones"])
            for z in r["zones"]:
                w.writerow([z["bank"], z["preset"], z["name"], z["inst"], z["n_samples"]])
        print(f"\ncsv written: {args.csv}")


if __name__ == "__main__":
    sys.exit(main())
