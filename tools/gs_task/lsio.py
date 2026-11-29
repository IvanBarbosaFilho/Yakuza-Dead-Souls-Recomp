#!/usr/bin/env python3
"""lsio.py -- what each gs_task method call writes in the local store, from the job recordings
(work/jrec_fight: one dispatcher call each, LS before + the 16-byte lines that changed): the other half of
"are the calls independent?" (gsio.py answers it for main memory).

    lsio.py <recording dir> [--out out/io/LS.md]

Every changed line is classified by what it is relative to the call:
  stack    within [r1 - 16 KB, r1 + 256) at entry
  object   within 512 B of the object (r80 at entry, the dispatcher's current object) or of r3
  dma-in   a line a GET of the call filled (an input buffer)
  pool     the shared output slot pool (LS 0xBC90 .. +0x300) and the lines PUT sources
  global   anything else: state shared between calls (the dependence candidates)
and the global lines are listed per method (address, how many of its calls write it).
"""
import argparse
import collections
import glob
import os
import struct
import sys

HDR = struct.Struct("<8s4Ii4I3IQQ6IQQ8I")
EV = struct.Struct("<BBH6I")
LS = 256 * 1024
POOL = (0xBC90, 0xBC90 + 0x300)


def u32(b, reg):
    return struct.unpack_from("<I", b, reg * 16)[0]       # _u32[0] = the preferred word (host layout)


def load(path):
    b = open(path, "rb").read()
    h = HDR.unpack_from(b, 0)
    hdr_size, state_size, ev_size = h[2], h[3], h[4]
    entry, n_ev, data_len, n_lines = h[6], h[10], h[11], h[12]
    o = hdr_size + state_size
    gpr0 = b[o:o + 2048]; o += 2048
    ls0 = b[o:o + LS]; o += LS
    evs = [EV.unpack_from(b, o + i * ev_size) for i in range(n_ev)]; o += n_ev * ev_size
    o += data_len + state_size
    gpr1 = b[o:o + 2048]; o += 2048
    lines = {}
    for _ in range(n_lines):
        a = struct.unpack_from("<I", b, o)[0]
        lines[a] = b[o + 4:o + 20]; o += 20
    return entry, gpr0, gpr1, ls0, evs, lines


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", "io", "LS.md"))
    a = ap.parse_args()
    cls = collections.defaultdict(collections.Counter)          # method -> class -> lines
    glob_w = collections.defaultdict(collections.Counter)       # method -> line address -> calls
    glob_all = collections.Counter()                            # line address -> methods writing it
    writers = collections.defaultdict(set)
    calls = collections.Counter()
    objs = collections.defaultdict(set)
    for p in sorted(glob.glob(os.path.join(a.dir, "*.jrec"))):
        entry, g0, g1, ls0, evs, lines = load(p)
        m = entry
        calls[m] += 1
        r1, r3, r80 = u32(g0, 1) & 0x3FFF0, u32(g0, 3) & 0x3FFFF, u32(g0, 80) & 0x3FFFF
        objs[m].add(r80)
        dma_in, put_src = set(), set()
        for e in evs:
            typ, stream, ch, ea_lsa, ea, size, rc, ln, off = e
            if typ != 4:
                continue
            lsa = ea_lsa & 0x3FFFF
            rng = set(range(lsa & ~15, (lsa + size + 15) & ~15, 16))
            if (ch & 0xF0) == 0x40:
                dma_in |= rng
            elif (ch & 0xF0) in (0x20, 0x30):
                put_src |= rng
        seen = set()
        for addr in lines:
            if r1 - 0x4000 <= addr < r1 + 0x100:
                c = "stack"
            elif abs(addr - r80) < 512 or abs(addr - r3) < 512:
                c = "object"
            elif addr in dma_in:
                c = "dma-in"
            elif POOL[0] - 16 <= addr < POOL[1] or addr in put_src:
                c = "pool"
            else:
                c = "global"
                if addr not in seen:
                    glob_w[m][addr] += 1; writers[addr].add(m); seen.add(addr)
            cls[m][c] += 1
    o = [f"# gs_task methods: local-store writes per call ({sum(calls.values())} recorded calls, {a.dir})", "",
         "| method | calls | distinct objects (r80) | stack | object | dma-in | pool | global | global lines written (calls) |",
         "|---|---|---|---|---|---|---|---|---|"]
    for m, c in sorted(calls.items(), key=lambda kv: -sum(cls[kv[0]].values())):
        k = cls[m]
        top = ", ".join(f"0x{ad:05X}({n})" for ad, n in glob_w[m].most_common(6))
        o.append(f"| 0x{m:05X} | {c} | {len(objs[m])} | {k['stack'] / c:.1f} | {k['object'] / c:.1f} | "
                 f"{k['dma-in'] / c:.1f} | {k['pool'] / c:.1f} | {k['global'] / c:.1f} | {top} |")
    o += ["", "## Global lines written by more than one method (shared state between methods)", ""]
    shared = sorted(((ad, ms) for ad, ms in writers.items() if len(ms) > 1), key=lambda kv: -len(kv[1]))
    for ad, ms in shared[:40]:
        o.append(f"- 0x{ad:05X}: " + ", ".join(f"0x{x:05X}" for x in sorted(ms)))
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    open(a.out, "w").write("\n".join(o) + "\n")
    print(f"{sum(calls.values())} calls, {len(calls)} methods, {len(shared)} shared global lines -> {a.out}")


if __name__ == "__main__":
    main()
