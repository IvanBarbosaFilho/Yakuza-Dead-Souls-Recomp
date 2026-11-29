#!/usr/bin/env python3
"""callgraph.py -- the static call graph of the lifted EBOOT and, with a perf profile, where the time is.

    callgraph.py <recompiled dir> <out dir> [--perf script.txt --tid N]

From the lifted sources: every function (address, size in lines), its direct calls (func_X(ctx)),
its indirect calls (ps3_indirect_call), and the 32-bit constants it builds that point into the
EBOOT's strings (string references). Writes <out>/functions.tsv, calls.tsv, strings.tsv and, with
a profile, self and inclusive-by-static-reach samples per function."""
import argparse, collections, glob, os, re, struct, sys

ap = argparse.ArgumentParser()
ap.add_argument("src"); ap.add_argument("out")
ap.add_argument("--elf", default="/mnt/SSD/PS3/deadsouls/work/EBOOT.elf")
ap.add_argument("--perf"); ap.add_argument("--tid")
a = ap.parse_args()
os.makedirs(a.out, exist_ok=True)

# the EBOOT's strings (printable runs of 5+ bytes, NUL-terminated)
b = open(a.elf, "rb").read()
phoff = struct.unpack_from(">Q", b, 0x20)[0]; n = struct.unpack_from(">H", b, 0x38)[0]
strs = {}
segs = []
for i in range(n):
    t, fl, off, va, pa, fs, ms, al = struct.unpack_from(">IIQQQQQQ", b, phoff + i * 56)
    if t != 1 or not fs: continue
    segs.append((va, off, fs))
    d = b[off:off + fs]
    for m in re.finditer(rb"[\x20-\x7E]{5,}\x00", d):
        strs[va + m.start()] = m.group(0)[:-1].decode()

def rd32(va):
    for v, o, fs in segs:
        if v <= va < v + fs - 3: return struct.unpack_from(">I", b, o + va - v)[0]
    return None
TOC = 0x13618B8          # the EBOOT's TOC (the entry descriptor's second word)
toc2_re = re.compile(r"\b(r\d+) = vm_read32\(r2 \+ (-?0x[0-9A-F]+)\)")
fn_re = re.compile(r"^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{\n(.*?)^\}", re.M | re.S)
call_re = re.compile(r"\bfunc_([0-9A-F]{8})\(ctx\)")
const_re = re.compile(r"0x([0-9A-Fa-f]{6,8})\b")
funcs, calls, srefs = {}, collections.defaultdict(set), collections.defaultdict(set)
for f in sorted(glob.glob(os.path.join(a.src, "ppu_recomp_*.cpp"))):
    t = open(f).read()
    for m in fn_re.finditer(t):
        ad = int(m.group(1), 16); body = m.group(2)
        funcs[ad] = (body.count("\n"), body.count("ps3_indirect_call"), os.path.basename(f))
        for c in call_re.findall(body):
            if int(c, 16) != ad: calls[ad].add(int(c, 16))
        # string addresses: built as lis+addi (high, low halves) -- the lifter folds them into one
        # constant when it can; take any constant that is a string's address
        for c in const_re.findall(body):
            v = int(c, 16)
            if v in strs: srefs[ad].add(v)
        for rg, o in toc2_re.findall(body):   # a TOC slot holding a string's address, or a base + offset
            v = rd32(TOC + int(o, 16))
            if v is None: continue
            if v in strs: srefs[ad].add(v)
            for c in re.findall(rf"\b{rg} \+ (-?0x[0-9A-F]+|\d+)\b", body):
                w = (v + int(c, 0)) & 0xFFFFFFFF
                if w in strs: srefs[ad].add(w)
print(f"{len(funcs)} functions, {sum(len(v) for v in calls.values())} direct call edges, "
      f"{sum(len(v) for v in srefs.values())} string references")
with open(os.path.join(a.out, "calls.tsv"), "w") as o:
    o.write("caller\tcallee\n")
    for k in sorted(calls):
        for c in sorted(calls[k]): o.write(f"{k:08X}\t{c:08X}\n")
with open(os.path.join(a.out, "strings.tsv"), "w") as o:
    o.write("func\tstring_addr\tstring\n")
    for k in sorted(srefs):
        for s in sorted(srefs[k]): o.write(f"{k:08X}\t{s:08X}\t{strs[s]}\n")
selfs = collections.Counter(); total = 0
if a.perf:
    for l in open(a.perf, errors="replace"):
        p = l.split()
        if len(p) < 3 or (a.tid and p[0] != a.tid): continue
        total += 1
        m = re.match(r"func_([0-9A-F]{8})", p[2])
        if m: selfs[int(m.group(1), 16)] += 1
callers = collections.defaultdict(set)
for k, v in calls.items():
    for c in v: callers[c].add(k)
with open(os.path.join(a.out, "functions.tsv"), "w") as o:
    o.write("func\tlines\tindirect\tcallers\tcallees\tself_pct\tstrings\tfile\n")
    for k in sorted(funcs):
        ln, ind, f = funcs[k]
        sp = 100.0 * selfs[k] / total if total else 0.0
        ss = " | ".join(strs[s] for s in sorted(srefs[k]))[:200]
        o.write(f"{k:08X}\t{ln}\t{ind}\t{len(callers[k])}\t{len(calls[k])}\t{sp:.2f}\t{ss}\t{f}\n")
print("wrote", a.out)
