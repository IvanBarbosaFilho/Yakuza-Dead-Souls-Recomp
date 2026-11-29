#!/usr/bin/env python3
"""vtables.py -- the EBOOT's function descriptors (OPD), the tables of them in data (vtables and
callback tables), and the virtual call sites of the lifted code with the slot each one reads.

    vtables.py <recompiled dir> <map dir>     (map dir: callgraph.py's output; adds vtables.tsv, vcalls.tsv)

A PS3 function pointer is the 32-bit address of an 8-byte descriptor {code, toc}. A vtable is a run
of such pointers (3+). A virtual call in the lifted code is
    rB = vm_read32(rObj + 0x0)    (the vtable)      rA = vm_read32(rB + K)   (the slot: a descriptor)
    rC = vm_read32(rA + 0x0); ctr = rC              (the code)
The slot K and, when the vtable load is the object's first word, the object register are recorded;
the targets are then "slot K of every vtable" (an over-approximation, narrowed later by type)."""
import collections, csv, glob, os, re, struct, sys

src, mp = sys.argv[1], sys.argv[2]
ELF = "/mnt/SSD/PS3/deadsouls/work/EBOOT.elf"; TOC = 0x13618B8
b = open(ELF, "rb").read()
phoff = struct.unpack_from(">Q", b, 0x20)[0]; n = struct.unpack_from(">H", b, 0x38)[0]
segs = []
for i in range(n):
    t, fl, off, va, pa, fs, ms, al = struct.unpack_from(">IIQQQQQQ", b, phoff + i * 56)
    if t == 1 and fs: segs.append((va, off, fs, fl))
funcs = {int(r["func"], 16) for r in csv.DictReader(open(os.path.join(mp, "functions.tsv")), delimiter="\t")}
opd = {}
for va, off, fs, fl in segs:
    if fl & 1: continue
    for i in range(0, fs - 8, 4):
        f, t = struct.unpack_from(">II", b, off + i)
        if t == TOC and f in funcs: opd[va + i] = f
print(f"{len(opd)} function descriptors")
vt = []
for va, off, fs, fl in segs:            # vtables sit in the read-only part of the code segment too
    i = 0
    while i < fs - 4:
        j = i
        while j < fs - 4 and struct.unpack_from(">I", b, off + j)[0] in opd: j += 4
        if (j - i) // 4 >= 3:
            vt.append((va + i, [opd[struct.unpack_from(">I", b, off + k)[0]] for k in range(i, j, 4)]))
            i = j
        else:
            i += 4
print(f"{len(vt)} tables of 3+ function pointers, {sum(len(e) for _, e in vt)} entries")
with open(os.path.join(mp, "vtables.tsv"), "w") as o:
    o.write("table\tslot\toffset\tfunc\n")
    for a, es in vt:
        for k, f in enumerate(es): o.write(f"{a:08X}\t{k}\t0x{4 * k:X}\t{f:08X}\n")
# the call sites
fn_re = re.compile(r"^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{\n(.*?)^\}", re.M | re.S)
sites = []
for fpath in sorted(glob.glob(os.path.join(src, "ppu_recomp_*.cpp"))):
    t = open(fpath).read()
    for m in fn_re.finditer(t):
        fa = int(m.group(1), 16); body = m.group(2)
        lines = body.split("\n")
        for li, l in enumerate(lines):
            cm = re.search(r"\bctr = (r\d+);", l)
            if not cm: continue
            rc = cm.group(1); win = lines[max(0, li - 14):li]
            def last_def(reg, upto):
                for k in range(len(upto) - 1, -1, -1):
                    d = re.search(rf"\b{reg} = vm_read32\((r\d+) \+ (-?0x[0-9A-F]+|-?\d+)\)", upto[k])
                    if d: return k, d.group(1), int(d.group(2), 0)
                    if re.search(rf"\b{reg} = ", upto[k]): return None
                return None
            d1 = last_def(rc, win)              # rC = [rA + 0]
            if not d1 or d1[2] != 0: continue
            d2 = last_def(d1[1], win[:d1[0]])   # rA = [rB + K]
            if not d2: continue
            d3 = last_def(d2[1], win[:d2[0]])   # rB = [rObj + 0] (a vtable) or not
            lr = re.search(r"ctx->lr = 0x([0-9A-F]+)", "\n".join(lines[li:li + 2]))
            kind = "vcall" if d3 and d3[2] == 0 else "fnptr"
            sites.append((fa, int(lr.group(1), 16) if lr else 0, kind, d2[2], d3[2] if d3 else -1))
print(f"{len(sites)} indirect call sites: " + ", ".join(f"{k} {v}" for k, v in collections.Counter(s[2] for s in sites).items()))
with open(os.path.join(mp, "vcalls.tsv"), "w") as o:
    o.write("func\tlr\tkind\tslot_offset\tobj_offset\n")
    for s in sites: o.write(f"{s[0]:08X}\t{s[1]:08X}\t{s[2]}\t0x{s[3]:X}\t{s[4]}\n")
