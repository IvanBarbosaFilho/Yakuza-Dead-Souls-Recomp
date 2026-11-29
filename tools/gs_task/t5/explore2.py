#!/usr/bin/env python3
"""explore2.py -- type 5 patch rule: ring copy vs microcode (w3, w6 bytes); where they differ (16-byte
constant slots) against the patch entries (w1: 12 x {u32 list ea, u16 a, u16 b}) and their lists in w2."""
import struct, sys
b = open(sys.argv[1], "rb").read()
mem = {}
def put(ea, d):
    for i in range(len(d)): mem[ea + i] = d[i]
def get(ea, n): return bytes(mem.get(ea + i, 0xEE) for i in range(n))
o = 0; last5 = None; shown = 0
while o < len(b) and shown < 3:
    tag = b[o:o+4]
    if tag in (b"GGET", b"GRNG"):
        t, ea, n = struct.unpack_from("<QII", b, o + 4); d = b[o+20:o+20+n]; o += 20 + n
        if tag == b"GGET": put(ea, d); continue
        w = last5
        if not w or n != w[6]: continue
        src = get(w[3], w[6])
        if src.count(0xEE) > 32: continue
        slots = sorted({i & ~15 for i in range(n) if d[i] != src[i]})
        print(f"== cmd5 w1 {w[1]:08X} w2 {w[2]:08X} w3 {w[3]:08X} w5 {w[5]} w6 {w[6]} w7 {w[7]}: {len(slots)} patched 16-byte slots at", [hex(s) for s in slots])
        for s in slots[:8]: print(f"     +{s:04X} src {src[s:s+16].hex()} ring {d[s:s+16].hex()}")
        hdr = get(w[1], 0x60)
        for k in range(12):
            ea, a, bb = struct.unpack_from(">IHH", hdr, 8 * k)
            if ea == 0xFFFFFFFF: continue
            lst = get(ea, max(16, a // 4))
            print(f"   patch {k}: list {ea:08X} (w2+{ea - w[2]:#x}) a={a:#06x} b={bb:#06x} -> list bytes {lst[:32].hex()}")
        shown += 1
        continue
    if tag == b"GCMD":
        t, _, np = struct.unpack_from("<QII", b, o + 4); cmd = b[o+20:o+52]; o += 52
        for i in range(np):
            ea, n = struct.unpack_from("<II", b, o); o += 8 + n
        w = struct.unpack(">8I", cmd)
        if w[0] == 5: last5 = w
        continue
    raise SystemExit("bad")
