"""Functions that materialise given guest addresses (lis hi; addi/ori lo) -- e.g. who references each SPU job
   binary / SPURS task image. usage: addrscan.py <recompiled dir> <out.json> name=0xADDR ..."""
import glob, json, os, re, sys
DEF = re.compile(r'^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{')
HI = re.compile(r'\b(r\d+|ctx->gpr\[\d+\]) = \(int64_t\)\(int32_t\)\(\(uint32_t\)0x([0-9A-F]+) << 16\);')
LO = re.compile(r'\b(r\d+|ctx->gpr\[\d+\]) = (r\d+|ctx->gpr\[\d+\]) (\+|\|) \(?(-?)(?:\(int64_t\)\()?(-?0x[0-9A-Fa-f]+|-?\d+)')
want = {}
for a in sys.argv[3:]:
    n, v = a.split('='); want[int(v, 16)] = n
out = {}
for path in sorted(glob.glob(os.path.join(sys.argv[1], 'ppu_recomp_*.cpp'))):
    cur = None; his = {}
    for line in open(path, errors='replace'):
        m = DEF.match(line)
        if m: cur = m.group(1); his = {}; continue
        if cur is None: continue
        if line.startswith('}'): cur = None; continue
        h = HI.search(line)
        if h: his[h.group(1)] = int(h.group(2), 16) << 16; continue
        l = LO.search(line)
        if l and l.group(2) in his:
            lo = int(l.group(5), 0)
            if l.group(4) == '-': lo = -lo
            v = (his[l.group(2)] + lo) & 0xFFFFFFFF if l.group(3) == '+' else his[l.group(2)] | (lo & 0xFFFF)
            if v in want: out.setdefault(want[v], []).append(cur)
for k in out: out[k] = sorted(set(out[k]))
json.dump(out, open(sys.argv[2], 'w'))
for n in want.values(): print('%-14s %s' % (n, ' '.join(out.get(n, [])) or '-'))
