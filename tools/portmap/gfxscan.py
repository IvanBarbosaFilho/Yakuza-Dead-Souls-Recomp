"""Functions that write RSX commands inline (libgcm's inline command macros, compiled into the game): a method
   header built as (count << 18 | method) -- in the lift `rX = (int64_t)(int32_t)((uint32_t)0xN << 16);` then
   `rX = rX | 0xMMMM;` (N = count * 4, MMMM an RSX method offset). usage: gfxscan.py <recompiled dir> <out.json>"""
import glob, json, os, re, sys
DEF = re.compile(r'^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{')
HI = re.compile(r'\b(r\d+|ctx->gpr\[\d+\]) = \(int64_t\)\(int32_t\)\(\(uint32_t\)0x([0-9A-F]+) << 16\);')
OR = re.compile(r'\b(r\d+|ctx->gpr\[\d+\]) = \1 \| 0x([0-9A-F]+);')
out = {}
for path in sorted(glob.glob(os.path.join(sys.argv[1], 'ppu_recomp_*.cpp'))):
    cur = None; pend = {}
    for line in open(path, errors='replace'):
        m = DEF.match(line)
        if m: cur = m.group(1); pend = {}; continue
        if cur is None: continue
        if line.startswith('}'): cur = None; continue
        h = HI.search(line)
        if h:
            n = int(h.group(2), 16)
            if 4 <= n <= 0x7FC and n % 4 == 0: pend[h.group(1)] = n
            continue
        o = OR.search(line)
        if o and o.group(1) in pend:
            meth = int(o.group(2), 16)
            if meth % 4 == 0 and meth <= 0x1FFC:
                out.setdefault(cur, {}).setdefault('%04X' % meth, 0); out[cur]['%04X' % meth] += 1
            pend.pop(o.group(1), None)
json.dump(out, open(sys.argv[2], 'w'))
print(len(out), 'functions build RSX method headers;', sum(sum(v.values()) for v in out.values()), 'headers')
