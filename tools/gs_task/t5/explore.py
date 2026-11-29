#!/usr/bin/env python3
"""explore.py -- type 5 (fragment program) from the oracle: for each command, the source microcode at w2
(w5 bytes, as guest memory held it: the GGETs replayed in time order) against what the task wrote to the
fragment-program ring (GRNG), and the 0x70 bytes at w1 (the patch header)."""
import struct, sys, collections
b = open(sys.argv[1], "rb").read()
mem = {}                      # 16-byte line -> bytes (only what the trace read)
def put(ea, d):
    for i in range(len(d)): mem[ea + i] = d[i]
def get(ea, n): return bytes(mem.get(ea + i, 0xEE) for i in range(n))
o = 0; pending = []; shown = 0; stats = collections.Counter()
last5 = None
while o < len(b):
    tag = b[o:o+4]
    if tag == b"GGET":
        t, ea, n = struct.unpack_from("<QII", b, o + 4); put(ea, b[o+20:o+20+n]); o += 20 + n; continue
    if tag == b"GRNG":
        t, ea, n = struct.unpack_from("<QII", b, o + 4); d = b[o+20:o+20+n]; o += 20 + n
        if last5 and shown < 4:
            w = last5
            src = get(w[2], w[5]); hdr = get(w[1], 0x70)
            print(f"RING {n} B @ {ea:08X} after cmd5 w1 {w[1]:08X} w2 {w[2]:08X} w5 {w[5]}")
            print("   header:", " ".join(hdr[i:i+8].hex() for i in range(0, 0x70, 8)))
            if n >= w[5]:
                for base in range(0, n - w[5] + 1, 16):
                    pass
            diff = [i for i in range(min(n, len(src))) if d[i] != src[i]]
            print(f"   ring vs source: {len(diff)} bytes differ; first: {[hex(i) for i in diff[:24]]}")
            for i in sorted({x & ~15 for x in diff})[:6]:
                print(f"     +{i:03X} src {src[i:i+16].hex()}  ring {d[i:i+16].hex()}")
            shown += 1
        stats["ring"] += 1
        continue
    if tag == b"GCMD":
        t, _, np = struct.unpack_from("<QII", b, o + 4); cmd = b[o+20:o+52]; o += 52
        for i in range(np):
            ea, n = struct.unpack_from("<II", b, o); o += 8 + n
        w = struct.unpack(">8I", cmd)
        if w[0] == 5: last5 = w; stats["cmd5"] += 1
        continue
    raise SystemExit("bad tag")
print(dict(stats))
