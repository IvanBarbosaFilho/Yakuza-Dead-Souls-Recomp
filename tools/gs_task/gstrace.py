#!/usr/bin/env python3
"""gstrace.py -- reads a DS_GSTRACE recording (engine spu_jobrec.c) and maps what the traced SPU image
does at run time: what it reads and from where, what it writes and where to, the RSX commands it emits,
where its indirect branches go, how it synchronises.

    gstrace.py <trace.gst> [--map <spumap out dir>] [--out <dir>]

--map joins the static map (tools/gs_task/spumap.py functions.tsv) so indirect-branch targets are named
by function. Writes <out>/DYNAMIC.md and <out>/indirect.tsv, <out>/dma.tsv, <out>/methods.tsv.
"""
import argparse
import collections
import os
import struct
import sys

REC = struct.Struct("<BBHIIIIIQ")      # type spu ch pc a b c len t_ns (packed)
T_DMA, T_RDCH, T_RCHCNT, T_WRCH, T_ATOM, T_IB, T_STOP, T_LS, T_END = range(1, 10)
CH = {0: "RdEventStat", 1: "WrEventMask", 2: "WrEventAck", 3: "RdSigNotify1", 4: "RdSigNotify2", 7: "WrDec",
      8: "RdDec", 11: "RdEventMask", 13: "RdMachStat", 14: "WrSRR0", 15: "RdSRR0", 16: "MFC_LSA", 17: "MFC_EAH",
      18: "MFC_EAL", 19: "MFC_Size", 20: "MFC_TagID", 21: "MFC_Cmd", 22: "MFC_WrTagMask", 23: "MFC_WrTagUpdate",
      24: "MFC_RdTagStat", 25: "MFC_RdListStallStat", 26: "MFC_WrListStallAck", 27: "MFC_RdAtomicStat",
      28: "WrOutMbox", 29: "RdInMbox", 30: "WrOutIntrMbox"}
MFC = {0x20: "PUT", 0x21: "PUTS", 0x22: "PUTR", 0x24: "PUTL", 0x26: "PUTRL", 0x28: "PUTF", 0x29: "PUTFS",
       0x2A: "PUTRF", 0x2C: "PUTLF", 0x30: "PUTB", 0x40: "GET", 0x41: "GETS", 0x44: "GETL", 0x48: "GETF",
       0x4C: "GETLF", 0x50: "GETB", 0x54: "GETLB", 0xD0: "GETLLAR", 0xB4: "PUTLLC", 0xB0: "PUTLLUC", 0xB8: "PUTQLLUC"}
NV = {0x0050: "SET_REFERENCE", 0x0064: "SEMAPHORE_OFFSET", 0x0068: "SEMAPHORE_ACQUIRE", 0x006C: "SEMAPHORE_RELEASE",
      0x0100: "NOP?", 0x0180: "SET_OBJECT", 0x0200: "SURFACE_FORMAT", 0x0208: "SURFACE_COLOR_TARGET", 0x0300: "DITHER",
      0x0304: "ALPHA_TEST", 0x0310: "BLEND_ENABLE", 0x0340: "STENCIL", 0x0380: "SHADE_MODE", 0x08E4: "SHADER_PROGRAM",
      0x0A00: "VIEWPORT", 0x0A0C: "DEPTH_TEST?", 0x0B00: "TEXTURE_OFFSET[0..]", 0x1440: "VTX_DATA4F?",
      0x1680: "VERTEX_DATA_ARRAY_OFFSET", 0x1738: "TRANSFORM_PROGRAM?", 0x1740: "VERTEX_DATA_ARRAY_FORMAT",
      0x1808: "SET_BEGIN_END", 0x1814: "DRAW_ARRAYS", 0x1818: "INLINE_ARRAY", 0x181C: "INDEX_ARRAY_ADDRESS",
      0x1824: "DRAW_INDEX_ARRAY", 0x1A00: "TEXTURE_OFFSET", 0x1B00: "TEX_CONTROL?", 0x1D6C: "SEMAPHORE_OFFSET(3D)",
      0x1D70: "BACK_END_WRITE_SEMAPHORE", 0x1D94: "CLEAR_SURFACE", 0x1E94: "TRANSFORM_PROGRAM_START?",
      0x1E98: "?", 0x1EE0: "?", 0x1EF8: "TRANSFORM_PROGRAM_LOAD", 0x1EFC: "TRANSFORM_CONSTANT_LOAD",
      0x1FC0: "?", 0x0B40: "TEX_CONTROL3?"}


def load_engine_methods():
    """Every '#define NV4097_*/NV406E_* 0x...' of the engine's headers: the method names."""
    import re
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "engine")
    rx = re.compile(r"#define\s+(NV4097_[A-Z0-9_]+|NV406E_[A-Z0-9_]+|NV3089_[A-Z0-9_]+)\s+\(?0x([0-9A-Fa-f]+)")
    out = {}
    for d, _, files in os.walk(root):
        if "third_party" in d:
            continue
        for fn in files:
            if fn.endswith((".h", ".c", ".inc")):
                try:
                    for m in rx.finditer(open(os.path.join(d, fn), errors="replace").read()):
                        v = int(m.group(2), 16)
                        if v < 0x2000 and v not in out:
                            out[v] = m.group(1).replace("NV4097_", "")
                except OSError:
                    pass
    return out


ENGINE_NV = {}


def nvname(m):
    if m in ENGINE_NV:
        return ENGINE_NV[m]
    if m in NV:
        return NV[m]
    for base, name, span in ((0x1A00, "TEXTURE_*", 0x200), (0x1680, "VERTEX_DATA_ARRAY_OFFSET", 0x40),
                             (0x1740, "VERTEX_DATA_ARRAY_FORMAT", 0x40), (0x0B00, "TEXTURE_*", 0x100),
                             (0x1EFC, "TRANSFORM_CONSTANT_LOAD", 0x4)):
        if base <= m < base + span:
            return name
    return ""


def read(path):
    with open(path, "rb") as f:
        hdr = f.read(16)
        if hdr[:8] != b"DSGSTR01":
            sys.exit("not a DS_GSTRACE file")
        img, rsz = struct.unpack("<II", hdr[8:16])
        if rsz != REC.size:
            sys.exit(f"record size {rsz} != {REC.size}")
        while True:
            h = f.read(REC.size)
            if len(h) < REC.size:
                return
            r = REC.unpack(h)
            data = f.read(r[7]) if r[7] else b""
            yield r, data


def decode_gcm(words, methods, counts):
    """Walk a block of RSX command words: (count << 18) | method headers with their arguments."""
    i = 0
    n = len(words)
    bad = 0
    while i < n:
        h = words[i]
        if h == 0:
            i += 1; continue
        if (h & 0xE0000003) == 0x20000000 or (h & 3) == 1 or (h & 3) == 2 or h == 0x00020000:
            methods[("JUMP/CALL/RET", 0)] += 1; i += 1; continue
        cnt, m = (h >> 18) & 0x7FF, h & 0xFFFC
        if m >= 0x2000 or cnt == 0:
            bad += 1; i += 1; continue
        non_inc = (h >> 30) & 1
        methods[(nvname(m) or f"0x{m:04X}", m)] += 1
        counts[m] += cnt
        i += 1 + cnt
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("--map")
    ap.add_argument("--out", default="gstrace_out")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    ENGINE_NV.update(load_engine_methods())

    funcs = []
    if a.map:
        p = os.path.join(a.map, "functions.tsv")
        for line in open(p).read().splitlines()[1:]:
            c = line.split("\t")
            funcs.append((int(c[0], 16), int(c[1], 16), float(c[3])))
        funcs.sort()

    def fname(pc):
        for s, e, _ in funcs:
            if s <= pc < e:
                return f"0x{s:05X}" + ("" if pc == s else f"+0x{pc - s:X}")
        return "outside"

    code = (min((s for s, _, _ in funcs), default=0x3000), max((e for _, e, _ in funcs), default=0xBC00))
    n = collections.Counter()
    t_end = 0
    dma = collections.Counter()          # (dir, cmd, size, ea region, lsa) -> count
    dma_bytes = collections.Counter()
    get_regions = collections.Counter()
    put_regions = collections.Counter()
    get_lsa = collections.Counter()
    put_lsa = collections.Counter()
    methods = collections.Counter()
    mcounts = collections.Counter()
    gcm_bad = 0
    ib = collections.Counter()            # target -> n
    ib_link = collections.Counter()       # (site function, target function) -> n
    enter = collections.Counter()         # entries into the image from outside: target
    leave = collections.Counter()         # branches leaving the image: target
    wrch = collections.Counter()
    rdch = collections.Counter()
    rdvals = collections.defaultdict(collections.Counter)
    atom = collections.Counter()
    atom_lines = collections.Counter()
    spus = collections.Counter()
    put_words = 0
    cmd_regions, data_regions = collections.Counter(), collections.Counter()
    last_pc = {}
    cur_gen = {}                                   # spu -> generator function (last indirect target)
    gen = collections.defaultdict(lambda: dict(calls=0, put=0, put_b=0, get=0, get_b=0, cmd_words=0,
                                               methods=collections.Counter(), small=0))
    first_t = None
    for r, data in read(a.trace):
        typ, spu, ch, pc, x, y, z, ln, t = r
        if typ == T_END:
            t_end = t; break
        if first_t is None:
            first_t = t
        src_pc = last_pc.get(spu, 0)
        last_pc[spu] = pc
        n[typ] += 1
        spus[spu] += 1
        if typ == T_DMA:
            cmd, lsa, ea, size = ch, x, y, z
            name = MFC.get(cmd & 0xFF, f"0x{cmd:X}")
            d = "PUT" if name.startswith("PUT") else "GET" if name.startswith("GET") else name
            dma[(d, name, size)] += 1
            dma_bytes[d] += size
            gg = gen[cur_gen.get(spu, "?")]
            if d == "PUT":
                gg["put"] += 1; gg["put_b"] += size
            elif d == "GET":
                gg["get"] += 1; gg["get_b"] += size
            if size <= 16:
                gg["small"] += 1
            if d == "GET":
                get_regions[ea >> 16] += size; get_lsa[lsa >> 8] += 1
            elif d == "PUT":
                put_regions[ea >> 16] += size; put_lsa[lsa >> 8] += 1
                if data and len(data) >= 4:
                    w = struct.unpack(f">{len(data) // 4}I", data[:len(data) // 4 * 4])
                    mm, cc = collections.Counter(), collections.Counter()
                    bad = decode_gcm(w, mm, cc)
                    hdrs = sum(mm.values())
                    # a command block: few non-header words, and its methods' arguments fit in it
                    if hdrs and bad * 10 <= len(w) and sum(cc.values()) + hdrs + bad <= len(w) + 2:
                        put_words += len(w); methods.update(mm); mcounts.update(cc)
                        gg["cmd_words"] += len(w); gg["methods"].update({k[0]: v for k, v in mm.items()})
                        cmd_regions[ea >> 16] += size
                    else:
                        data_regions[ea >> 16] += size
        elif typ == T_IB:
            target, link = x, y
            ib[target] += 1
            if funcs:
                g = fname(target).split("+")[0]
                if g != "outside":
                    cur_gen[spu] = g; gen[g]["calls"] += 1
            inside_t = code[0] <= target < code[1]
            inside_s = code[0] <= src_pc < code[1]
            if inside_t and not inside_s:
                enter[target] += 1
            elif inside_s and not inside_t:
                leave[target] += 1
            if funcs:
                ib_link[(fname(link - 4) if link else "?", fname(target))] += 1
        elif typ == T_WRCH:
            wrch[CH.get(ch, ch)] += 1
        elif typ in (T_RDCH, T_RCHCNT):
            k = ("rdch " if typ == T_RDCH else "rchcnt ") + str(CH.get(ch, ch))
            rdch[k] += 1
            rdvals[k][x] += 1
        elif typ == T_ATOM:
            atom[MFC.get(ch, f"0x{ch:X}")] += 1
            atom_lines[y] += 1
    secs = max((t_end - (first_t or 0)) / 1e9, 1e-9)

    with open(os.path.join(a.out, "indirect.tsv"), "w") as w:
        w.write("site_function\ttarget_function\tper_s\n")
        for (s, t), c in ib_link.most_common():
            w.write(f"{s}\t{t}\t{c / secs:.0f}\n")
    with open(os.path.join(a.out, "dma.tsv"), "w") as w:
        w.write("dir\tcmd\tsize\tper_s\n")
        for (d, name, size), c in sorted(dma.items(), key=lambda kv: -kv[1]):
            w.write(f"{d}\t{name}\t{size}\t{c / secs:.0f}\n")
    with open(os.path.join(a.out, "methods.tsv"), "w") as w:
        w.write("method\tname\theaders_per_s\targ_words_per_s\n")
        for (name, m), c in methods.most_common():
            w.write(f"0x{m:04X}\t{name}\t{c / secs:.0f}\t{mcounts[m] / secs:.0f}\n")

    with open(os.path.join(a.out, "DYNAMIC.md"), "w") as w:
        w.write(f"# Dynamic map: {os.path.basename(a.trace)} ({secs:.2f} s traced, SPUs {dict(spus)})\n\n")
        w.write("## Operations per second\n\n" + "".join(
            f"- {nm}: {n[t] / secs:,.0f}/s\n" for t, nm in ((T_DMA, "DMA"), (T_RDCH, "channel reads"), (T_RCHCNT, "channel counts"),
                                                            (T_WRCH, "channel writes"), (T_ATOM, "atomics"), (T_IB, "indirect branches"),
                                                            (T_STOP, "stops"))))
        w.write(f"\n## DMA\n\n- GET {dma_bytes['GET'] / secs / 1e6:.2f} MB/s, PUT {dma_bytes['PUT'] / secs / 1e6:.2f} MB/s\n\n")
        w.write("| dir | command | size | per s |\n|---|---|---|---|\n")
        for (d, name, size), c in sorted(dma.items(), key=lambda kv: -kv[1])[:25]:
            w.write(f"| {d} | {name} | {size} | {c / secs:,.0f} |\n")
        w.write("\n### GET sources (64 KB regions of main memory, by bytes)\n\n")
        for reg, b in get_regions.most_common(15):
            w.write(f"- 0x{reg << 16:08X}: {b / secs / 1e3:,.0f} KB/s\n")
        w.write("\n### PUT destinations: RSX command blocks\n\n")
        for reg, b in cmd_regions.most_common(15):
            w.write(f"- 0x{reg << 16:08X}: {b / secs / 1e3:,.0f} KB/s\n")
        w.write("\n### PUT destinations: data (vertices, constants, other)\n\n")
        for reg, b in data_regions.most_common(15):
            w.write(f"- 0x{reg << 16:08X}: {b / secs / 1e3:,.0f} KB/s\n")
        w.write("\n### Local-store buffers (256-byte blocks): GET targets / PUT sources\n\n- GET -> " +
                ", ".join(f"0x{k << 8:05X}x{c}" for k, c in get_lsa.most_common(12)) +
                "\n- PUT <- " + ", ".join(f"0x{k << 8:05X}x{c}" for k, c in put_lsa.most_common(12)) + "\n")
        w.write(f"\n## RSX commands in the PUT data ({put_words / secs:,.0f} words/s; {gcm_bad} words that are no header)\n\n")
        w.write("| method | name | headers/s | data words/s |\n|---|---|---|---|\n")
        for (name, m), c in methods.most_common(30):
            w.write(f"| 0x{m:04X} | {name} | {c / secs:,.0f} | {mcounts[m] / secs:,.0f} |\n")
        w.write("\n## Generators (indirect-branch targets) and what each one moves\n\n"
                "| generator | calls/s | GET/s | GET KB/s | PUT/s | PUT KB/s | DMA <= 16 B /s | command words/s | top methods |\n|---|---|---|---|---|---|---|---|---|\n")
        for g, v in sorted(gen.items(), key=lambda kv: -(kv[1]["put"] + kv[1]["get"] + kv[1]["calls"])):
            if v["calls"] + v["put"] + v["get"] == 0:
                continue
            w.write(f"| {g} | {v['calls'] / secs:,.0f} | {v['get'] / secs:,.0f} | {v['get_b'] / secs / 1e3:,.0f} | {v['put'] / secs:,.0f} | "
                    f"{v['put_b'] / secs / 1e3:,.0f} | {v['small'] / secs:,.0f} | {v['cmd_words'] / secs:,.0f} | "
                    + ", ".join(f"{k} {c / secs:,.0f}" for k, c in v["methods"].most_common(4)) + " |\n")
        w.write("\n## Indirect branches\n\n- entries into the image from outside (task starts/resumes): " +
                ", ".join(f"0x{t:05X} {fname(t)} x{c}" for t, c in enter.most_common(8)) +
                "\n- branches leaving the image (yields, kernel calls): " +
                ", ".join(f"0x{t:05X} x{c}" for t, c in leave.most_common(8)) + "\n\n")
        w.write("| from (function of the link) | to | per s |\n|---|---|---|\n")
        for (s, t), c in ib_link.most_common(30):
            w.write(f"| {s} | {t} | {c / secs:,.0f} |\n")
        w.write("\n## Channels\n\n- writes: " + ", ".join(f"{k} {c / secs:,.0f}/s" for k, c in wrch.most_common()) +
                "\n- reads: " + ", ".join(f"{k} {c / secs:,.0f}/s" for k, c in rdch.most_common()) + "\n")
        for k, vals in sorted(rdvals.items(), key=lambda kv: -sum(kv[1].values()))[:6]:
            w.write(f"  - {k}: values " + ", ".join(f"0x{v:X}x{c}" for v, c in vals.most_common(6)) + "\n")
        w.write("\n## Atomics\n\n- " + ", ".join(f"{k} {c / secs:,.0f}/s" for k, c in atom.most_common()) +
                "\n- lines: " + ", ".join(f"0x{l:08X} {c / secs:,.0f}/s" for l, c in atom_lines.most_common(8)) + "\n")
    print(f"{secs:.2f} s, {sum(n.values())} records -> {a.out}/DYNAMIC.md")


if __name__ == "__main__":
    main()
