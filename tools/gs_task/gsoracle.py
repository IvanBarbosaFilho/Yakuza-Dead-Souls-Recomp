#!/usr/bin/env python3
"""gsoracle.py -- the oracle of the gs_task HLE: for every command the task took from its ring, everything
the task read and wrote in main memory on its behalf, grouped by command type.

    gsoracle.py <trace.gst> [--out out/oracle] [--link 0x4F60]

Needs a DS_GSTRACE recording made with the 0x079B0 probe (GST_PROBE tag 1: a worker r3 takes the 32-byte
command at r4; lift/spu_raise/zz_gs_native probe) and the r80 payload on indirect branches.

Attribution: a command owns its worker (the 128 bytes at r3) from its probe until the worker's next
probe. DMA made between the probe and the next indirect branch (the handler setting the worker up) and
DMA made during a dispatcher call on an object inside the worker belong to the command; everything else
(the ring polls and clears, the main loop) is "protocol".

Writes <out>/ORACLE.md (per type: count, reads, writes, RSX methods, examples) and <out>/commands.jsonl
(one line per command: type, the 32 bytes, its GETs and PUTs with addresses and bytes) -- the pairs the
HLE must reproduce.
"""
import argparse
import collections
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gstrace import read, decode_gcm, T_DMA, T_IB, T_ATOM, T_END, MFC, ENGINE_NV, load_engine_methods  # noqa: E402
import gstrace  # noqa: E402

T_PROBE = 10
GET = {0x40, 0x41, 0x44, 0x48, 0x4C, 0x50, 0x54}
PUT = {0x20, 0x21, 0x22, 0x24, 0x26, 0x28, 0x29, 0x2A, 0x2C, 0x30}


def cmd_methods(data):
    if len(data) < 8:
        return None
    w = struct.unpack(f">{len(data) // 4}I", data[:len(data) // 4 * 4])
    mm, cc = collections.Counter(), collections.Counter()
    bad = decode_gcm(w, mm, cc)
    hdrs = sum(mm.values())
    if hdrs and bad * 10 <= len(w) and sum(cc.values()) + hdrs + bad <= len(w) + 2:
        return mm
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", "oracle"))
    ap.add_argument("--link", default="0x4F60")
    ap.add_argument("--window-ms", type=float, default=30.0,
                    help="a write belongs to a command only this soon after it (trace time)")
    ap.add_argument("--ring", action="store_true",
                    help="take the commands from the ring lines the task reads (GETLLAR), not from probes: "
                         "works on any DS_GSTRACE recording")
    a = ap.parse_args()
    link = int(a.link, 0)
    os.makedirs(a.out, exist_ok=True)
    nv = load_engine_methods()

    import bisect
    cmds = []                    # dicts
    addr_keys, addr_vals = [], []   # sorted command addresses -> command index (most recent wins)
    def addr_attr(ea, span, t):
        # the command with the greatest address <= ea, if the write comes soon after it (the RSX command
        # buffer is reused every frame: a later frame's write at the same place is another command's)
        j = exact.get(ea)                     # a read/write at exactly a command's address is that command's
        if j is not None and t - cmds[j]["t"] < a.window_ms * 1e6:
            return j
        i = bisect.bisect_right(addr_keys, ea) - 1
        if i >= 0 and ea - addr_keys[i] < span and t - cmds[addr_vals[i]]["t"] < a.window_ms * 1e6:
            return addr_vals[i]
        return None
    def new_cmd(c32, t, worker):
        c = {"type": struct.unpack_from(">I", c32, 0)[0], "cmd": c32.hex(), "worker": worker,
             "t": t, "get": [], "put": [], "calls": 0}
        cmds.append(c)
        idx = len(cmds) - 1
        for v in struct.unpack(">8I", c32)[1:]:
            if 0x00100000 <= v < 0xE0000000 and not (v & 3):
                exact[v] = idx                       # any address-like word: reads/writes exactly there
            if 0x40000000 <= v < 0x70000000:
                exact[v] = idx
                for kv in {v}:
                    j = bisect.bisect_left(addr_keys, kv)
                    if j < len(addr_keys) and addr_keys[j] == kv:
                        addr_vals[j] = idx
                    else:
                        addr_keys.insert(j, kv); addr_vals.insert(j, idx)
    ring_last = {}
    all_gets = []                # (t, ea, bytes) of every GET: the memory as the task saw it
    ring_puts = []
    exact = {}
    owner = {}                   # worker base -> index in cmds
    cur = None                   # index of the command the current DMA belongs to
    proto = collections.Counter()
    n_probe = 0
    for r, d in read(a.trace):
        typ, spu, ch, pc, x, y, z, ln, t = r
        if typ == T_END:
            break
        if a.ring and typ == T_ATOM and ch == 0xD0 and len(d) >= 128:
            old = ring_last.get(y, bytes(128)); ring_last[y] = d[:128]
            for i in range(4):
                e = d[i * 32:i * 32 + 32]
                if any(e) and e != old[i * 32:i * 32 + 32]:
                    n_probe += 1; new_cmd(e, t, 0)
            continue
        if typ == T_PROBE and ch == 1 and not a.ring:
            n_probe += 1
            w = x & ~0x7F if False else x
            c = {"type": struct.unpack_from(">I", d, 0)[0], "cmd": d[:32].hex(), "worker": w,
                 "t": t, "get": [], "put": [], "calls": 0}
            cmds.append(c)
            idx = len(cmds) - 1
            ws = struct.unpack(">8I", d[:32])
            for k, v in enumerate(ws[1:], 1):
                if 0x40000000 <= v < 0x50000000:
                    j = bisect.bisect_left(addr_keys, v)
                    if j < len(addr_keys) and addr_keys[j] == v:
                        addr_vals[j] = idx
                    else:
                        addr_keys.insert(j, v); addr_vals.insert(j, idx)
            continue
        if typ == T_IB:
            if y == link and len(d) >= 4:
                obj = struct.unpack_from("<I", d, 0)[0]
                cur = None
                for wb, i in owner.items():
                    if wb <= obj < wb + 0x80:
                        cur = i; cmds[i]["calls"] += 1; break
            continue
        if typ == T_DMA and a.ring and (ch & 0xF0) in (0x20, 0x30) and d:
            # the task zeroing consumed ring lines: forget their old content, so a new command equal to
            # the one that was there before is still seen as new
            for la in range(y & ~127, y + z, 128):
                if la in ring_last:
                    lo, hi = max(la, y), min(la + 128, y + z)
                    old = bytearray(ring_last[la])
                    old[lo - la:hi - la] = d[lo - y:hi - y]
                    ring_last[la] = bytes(old)
        if typ == T_DMA and ch in GET and d:
            all_gets.append((t, y, d))
        if typ == T_DMA and ch in PUT and d and pc == 0x06848:
            ring_puts.append((t, y, d))          # the fragment-program ring (type 5's microcode)
        if typ == T_DMA:
            cur = addr_attr(y, 0x4000, t)
            if cur is None:
                proto[(MFC.get(ch, hex(ch)), z if z <= 256 else "big")] += 1
                continue
            rec = (y, z, d.hex() if d else "")
            if ch in GET:
                cmds[cur]["get"].append(rec)
            elif ch in PUT:
                cmds[cur]["put"].append(rec)

    with open(os.path.join(a.out, "commands.jsonl"), "w") as f:
        for c in cmds:
            f.write(json.dumps(c) + "\n")
    # the binary stream for the C test (tools/gs_task/hle/hle_test.c): per command
    #   "GCMD" u32 n_get u32 n_put, 32 command bytes, then n_get + n_put x (u32 ea, u32 size, bytes)
    # v2, in time order: "GGET" u64 t, u32 ea, u32 n, bytes -- every read; "GCMD" u64 t, u32 0, u32 n_put,
    # 32 command bytes, n_put x (u32 ea, u32 size, bytes) -- the writes attributed to the command
    with open(os.path.join(a.out, "oracle.bin"), "wb") as f:
        ev = [(t, 0, i) for i, (t, _, _) in enumerate(all_gets)] + [(c["t"], 1, i) for i, c in enumerate(cmds)] \
            + [(t, 2, i) for i, (t, _, _) in enumerate(ring_puts)]
        ev.sort()
        for t, kind, i in ev:
            if kind == 0:
                _, ea, b = all_gets[i]
                f.write(b"GGET" + struct.pack("<QII", t, ea, len(b)) + b)
                continue
            if kind == 2:
                _, ea, b = ring_puts[i]
                f.write(b"GRNG" + struct.pack("<QII", t, ea, len(b)) + b)
                continue
            c = cmds[i]
            ps = [p for p in c["put"] if p[2]]
            f.write(b"GCMD" + struct.pack("<QII", c["t"], 0, len(ps)) + bytes.fromhex(c["cmd"]))
            for ea, sz, h in ps:
                b = bytes.fromhex(h)
                f.write(struct.pack("<II", ea, len(b)) + b)

    by = collections.defaultdict(list)
    for c in cmds:
        by[c["type"]].append(c)
    o = [f"# gs_task command oracle ({os.path.basename(a.trace)}): {len(cmds):,} commands, {n_probe:,} probes", "",
         "| type | commands | dispatcher calls / cmd | GETs / cmd | GET B / cmd | PUTs / cmd | PUT B / cmd | RSX command PUTs / cmd | 4-byte PUTs / cmd |",
         "|---|---|---|---|---|---|---|---|---|"]
    for ty, cs in sorted(by.items(), key=lambda kv: -len(kv[1])):
        n = len(cs)
        gets = sum(len(c["get"]) for c in cs); getb = sum(sum(g[1] for g in c["get"]) for c in cs)
        puts = sum(len(c["put"]) for c in cs); putb = sum(sum(p[1] for p in c["put"]) for c in cs)
        rsx = sum(1 for c in cs for p in c["put"] if cmd_methods(bytes.fromhex(p[2])) is not None)
        p4 = sum(1 for c in cs for p in c["put"] if p[1] == 4)
        calls = sum(c["calls"] for c in cs)
        o.append(f"| {ty} | {n:,} | {calls / n:.1f} | {gets / n:.1f} | {getb / n:.0f} | {puts / n:.1f} | {putb / n:.0f} | {rsx / n:.2f} | {p4 / n:.2f} |")
    o += ["", "## Per type: the RSX methods its command blocks carry, and examples", ""]
    for ty, cs in sorted(by.items(), key=lambda kv: -len(kv[1])):
        mm = collections.Counter()
        for c in cs:
            for p in c["put"]:
                m = cmd_methods(bytes.fromhex(p[2]))
                if m:
                    mm.update({k[0] if isinstance(k, tuple) else k: v for k, v in m.items()})
        names = ", ".join(f"{nv.get(k, gstrace.NV.get(k, hex(k))) if isinstance(k, int) else k}x{v}" for k, v in mm.most_common(10))
        o.append(f"### type {ty} ({len(cs):,} commands)")
        o.append(f"- RSX methods: {names or '-'}")
        for c in cs[:3]:
            w = struct.unpack(">8I", bytes.fromhex(c["cmd"]))
            gs = ", ".join(f"{g[1]}B@{g[0]:08X}" for g in c["get"][:6])
            ps = ", ".join(f"{p[1]}B@{p[0]:08X}" for p in c["put"][:6])
            o.append(f"- `{' '.join(f'{v:08X}' for v in w)}` worker 0x{c['worker']:05X}: reads [{gs}] writes [{ps}]")
        o.append("")
    o += ["## Protocol DMA (not attributed to a command)", ""]
    for k, v in proto.most_common(12):
        o.append(f"- {k[0]} {k[1]}: {v:,}")
    open(os.path.join(a.out, "ORACLE.md"), "w").write("\n".join(o) + "\n")
    print(f"{len(cmds):,} commands, {len(by)} types -> {a.out}/ORACLE.md")


if __name__ == "__main__":
    main()
