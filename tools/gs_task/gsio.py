#!/usr/bin/env python3
"""gsio.py -- what each gs_task method reads and writes in main memory, and whether the calls depend on
each other: the first question of the HLE (a native reimplementation of the task's behaviour, not of its
instructions).

    gsio.py <trace.gst> [--site 0x4F5C] [--map out/functions.tsv] [--out out/io]

A method call is the dispatcher's indirect call (T_IB from --site); everything the task does until the
next one (the method, its helpers, the dispatcher in between) is that call's. For every call: the GETs
(main memory read: where, how much) and the PUTs (written), split into RSX command blocks and data.

Dependence: a GET that reads bytes an EARLIER call of the task PUT (16-byte lines) is a read-after-write
through main memory; reported per (writer method -> reader method) with the distance in calls. Calls
that only read what the PPU wrote and write disjoint ranges are independent in main memory (the local
store state they share is the other half of the question, see --ls).

Writes <out>/IO.md and <out>/methods_io.tsv.
"""
import argparse
import collections
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gstrace import read, decode_gcm, T_DMA, T_IB, T_ATOM, T_END, MFC   # noqa: E402

GET_CMDS = {0x40, 0x41, 0x44, 0x48, 0x4C, 0x50, 0x54}
PUT_CMDS = {0x20, 0x21, 0x22, 0x24, 0x26, 0x28, 0x29, 0x2A, 0x2C, 0x30}


def load_funcs(path):
    fs = []
    if path and os.path.exists(path):
        for line in open(path).read().splitlines()[1:]:
            f = line.split("\t")
            fs.append((int(f[0], 16), int(f[1], 16)))
    fs.sort()
    return fs


def is_cmd_block(data):
    if len(data) < 8:
        return False
    w = struct.unpack(f">{len(data) // 4}I", data[:len(data) // 4 * 4])
    mm, cc = collections.Counter(), collections.Counter()
    bad = decode_gcm(w, mm, cc)
    hdrs = sum(mm.values())
    return bool(hdrs) and bad * 10 <= len(w) and sum(cc.values()) + hdrs + bad <= len(w) + 2


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("--site", default="0x4F5C", help="the dispatcher's method-call branch")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", "io"))
    ap.add_argument("--max-calls", type=int, default=0)
    a = ap.parse_args()
    site = int(a.site, 0)
    os.makedirs(a.out, exist_ok=True)

    calls = collections.Counter()
    get_b = collections.Counter(); put_cmd_b = collections.Counter(); put_dat_b = collections.Counter()
    get_n = collections.Counter(); put_n = collections.Counter(); atom_n = collections.Counter()
    get_regions = collections.defaultdict(collections.Counter)    # method -> 64 KB region -> bytes
    put_regions = collections.defaultdict(collections.Counter)
    no_io = collections.Counter()                                  # calls with no DMA at all
    seq = collections.Counter()                                    # method bigrams
    writer = {}                                                    # 16 B line -> (call index, method)
    raw = collections.Counter()                                    # (writer, reader) -> lines
    raw_dist = collections.defaultdict(list)
    raw_calls = collections.Counter()                              # reader method -> calls with a RAW
    ib_sites = collections.Counter()

    cur, idx, prev = None, -1, None
    cur_io = 0
    cur_raw = False

    def close():
        if cur is not None:
            if not cur_io:
                no_io[cur] += 1
            if cur_raw:
                raw_calls[cur] += 1

    for r, d in read(a.trace):
        typ, spu, ch, pc, x, y, z, ln, t = r
        if typ == T_END:
            break
        if typ == T_IB:
            ib_sites[y] += 1                       # y = the link: the call site + 4
            if y != site + 4:
                continue
            close()
            idx += 1
            prev, cur = cur, x
            calls[cur] += 1
            if prev is not None:
                seq[(prev, cur)] += 1
            cur_io, cur_raw = 0, False
            if a.max_calls and idx >= a.max_calls:
                break
            continue
        if cur is None:
            continue
        if typ == T_ATOM:
            atom_n[cur] += 1
            continue
        if typ != T_DMA:
            continue
        cmd, ea, size = ch, y, z
        if cmd in GET_CMDS:
            cur_io += 1
            get_n[cur] += 1; get_b[cur] += size; get_regions[cur][ea >> 16] += size
            for line in range(ea >> 4, (ea + size + 15) >> 4):
                w = writer.get(line)
                if w is not None and w[0] != idx:
                    raw[(w[1], cur)] += 1
                    if len(raw_dist[(w[1], cur)]) < 2000:
                        raw_dist[(w[1], cur)].append(idx - w[0])
                    cur_raw = True
        elif cmd in PUT_CMDS:
            cur_io += 1
            put_n[cur] += 1
            if d and is_cmd_block(d):
                put_cmd_b[cur] += size
            else:
                put_dat_b[cur] += size
                put_regions[cur][ea >> 16] += size
            for line in range(ea >> 4, (ea + size + 15) >> 4):
                writer[line] = (idx, cur)
    close()

    total = sum(calls.values())
    with open(os.path.join(a.out, "methods_io.tsv"), "w") as w:
        w.write("method\tcalls\tget_n\tget_bytes\tput_n\tput_cmd_bytes\tput_data_bytes\tatomics\tcalls_without_dma\tcalls_reading_task_writes\n")
        for m, c in calls.most_common():
            w.write(f"0x{m:05X}\t{c}\t{get_n[m]}\t{get_b[m]}\t{put_n[m]}\t{put_cmd_b[m]}\t{put_dat_b[m]}\t{atom_n[m]}\t{no_io[m]}\t{raw_calls[m]}\n")

    o = [f"# gs_task methods: main-memory I/O and dependence ({os.path.basename(a.trace)}, {total:,} method calls)", ""]
    o += ["## Per method (bytes per call)", "",
          "| method | calls | % | GET B/call | PUT cmd B/call | PUT data B/call | atomics/call | calls w/o DMA | calls reading the task's own writes |",
          "|---|---|---|---|---|---|---|---|---|"]
    for m, c in calls.most_common():
        o.append(f"| 0x{m:05X} | {c:,} | {100 * c / total:.1f} | {get_b[m] / c:.0f} | {put_cmd_b[m] / c:.0f} | "
                 f"{put_dat_b[m] / c:.0f} | {atom_n[m] / c:.2f} | {100 * no_io[m] / c:.0f}% | {100 * raw_calls[m] / c:.0f}% |")
    o += ["", "## Read-after-write through main memory (writer -> reader, 16 B lines, call distance)", "",
          "| writer | reader | lines | distance min / median / max |", "|---|---|---|---|"]
    for (wm, rm), n in raw.most_common(30):
        ds = sorted(raw_dist[(wm, rm)])
        o.append(f"| 0x{wm:05X} | 0x{rm:05X} | {n:,} | {ds[0]} / {ds[len(ds) // 2]} / {ds[-1]} |")
    o += ["", "## Where each method reads and writes data (64 KB regions, top 4)", ""]
    for m, c in calls.most_common(20):
        g = ", ".join(f"0x{k << 16:08X} {v // c}B" for k, v in get_regions[m].most_common(4))
        p = ", ".join(f"0x{k << 16:08X} {v // c}B" for k, v in put_regions[m].most_common(4))
        o.append(f"- 0x{m:05X}: reads {g or '-'}; writes data {p or '-'}")
    o += ["", "## Call sequence (the most common method pairs)", ""]
    for (p, q), n in seq.most_common(30):
        o.append(f"- 0x{p:05X} -> 0x{q:05X}: {n:,}")
    o += ["", "## Indirect-branch links seen (site + 4; to check --site)", ""]
    for s, n in ib_sites.most_common(8):
        o.append(f"- 0x{s:05X}: {n:,}")
    open(os.path.join(a.out, "IO.md"), "w").write("\n".join(o) + "\n")
    print(f"{total:,} method calls, {len(calls)} methods -> {a.out}/IO.md")


if __name__ == "__main__":
    main()
