#!/usr/bin/env python3
"""extract_blocks.py -- the RSX command blocks gs_task wrote in an oracle recording, back to back
(u32 length, then the big-endian words), for bench_dispatch.c.   extract_blocks.py <commands.jsonl> <out.bin>"""
import json, os, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "gs_task"))
from gsoracle import cmd_methods
n = nb = 0; t0 = t1 = None
with open(sys.argv[2], "wb") as o:
    for l in open(sys.argv[1]):
        c = json.loads(l)
        t0 = c["t"] if t0 is None else min(t0, c["t"]); t1 = c["t"] if t1 is None else max(t1, c["t"])
        for ea, sz, h in c["put"]:
            d = bytes.fromhex(h)
            if len(d) >= 8 and cmd_methods(d) is not None:
                d = d[:len(d) // 4 * 4]; o.write(struct.pack("<I", len(d)) + d); n += 1; nb += len(d)
print(f"{n} blocks, {nb / 1e6:.2f} MB over {(t1 - t0) / 1e9:.3f} s of trace")
