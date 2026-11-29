#!/usr/bin/env python3
"""classes.py -- classes from vtables: who installs each table (a function loading the table's address
from the TOC: the constructor), which hot functions are methods of which table, and the strings nearby.

    classes.py <recompiled dir> <map dir> [N hot functions]    -> <map>/classes.tsv, prints the hot ones"""
import collections, csv, glob, os, re, struct, sys
src, mp = sys.argv[1], sys.argv[2]; NH = int(sys.argv[3]) if len(sys.argv) > 3 else 40
ELF = "/mnt/SSD/PS3/deadsouls/work/EBOOT.elf"; TOC = 0x13618B8
b = open(ELF, "rb").read()
phoff = struct.unpack_from(">Q", b, 0x20)[0]; n = struct.unpack_from(">H", b, 0x38)[0]
segs = []
for i in range(n):
    t, fl, off, va, pa, fs, ms, al = struct.unpack_from(">IIQQQQQQ", b, phoff + i * 56)
    if t == 1 and fs: segs.append((va, off, fs))
def rd32(va):
    for v, o, fs in segs:
        if v <= va < v + fs - 3: return struct.unpack_from(">I", b, o + va - v)[0]
F = {int(r["func"], 16): r for r in csv.DictReader(open(os.path.join(mp, "functions.tsv")), delimiter="\t")}
tables = collections.defaultdict(list)
for r in csv.DictReader(open(os.path.join(mp, "vtables.tsv")), delimiter="\t"):
    tables[int(r["table"], 16)].append(int(r["func"], 16))
# a table may be referenced at its start or a few words in (header words before the first method)
tstart = sorted(tables)
import bisect
def table_of(addr):
    i = bisect.bisect_right(tstart, addr) - 1
    if i >= 0 and addr < tstart[i] + 4 * len(tables[tstart[i]]): return tstart[i]
    j = bisect.bisect_left(tstart, addr)
    if j < len(tstart) and 0 <= tstart[j] - addr <= 16: return tstart[j]
    return None
S = collections.defaultdict(list)
for r in csv.DictReader(open(os.path.join(mp, "strings.tsv")), delimiter="\t"): S[int(r["func"], 16)].append(r["string"])
toc_re = re.compile(r"\b(r\d+) = vm_read32\(r2 \+ (-?0x[0-9A-F]+)\)")
fn_re = re.compile(r"^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{\n(.*?)^\}", re.M | re.S)
installs = collections.defaultdict(set)      # table -> functions that store it at [obj + 0]
for fpath in sorted(glob.glob(os.path.join(src, "ppu_recomp_*.cpp"))):
    t = open(fpath).read()
    for m in fn_re.finditer(t):
        fa = int(m.group(1), 16); body = m.group(2)
        for rg, o in toc_re.findall(body):
            v = rd32(TOC + int(o, 16))
            if v is None: continue
            cands = {v}
            for c in re.findall(rf"\b(?:r\d+) = {rg} \+ (-?0x[0-9A-F]+|\d+);", body): cands.add((v + int(c, 0)) & 0xFFFFFFFF)
            for c in cands:
                tb = table_of(c)
                if tb is not None and re.search(r"vm_write32\(r\d+ \+ 0x0, r\d+\)", body): installs[tb].add(fa)
member = collections.defaultdict(set)
for tb, fs in tables.items():
    for f in fs: member[f].add(tb)
with open(os.path.join(mp, "classes.tsv"), "w") as o:
    o.write("table\tmethods\tinstalled_by\tstrings\n")
    for tb in sorted(tables):
        ss = sorted({s for f in installs[tb] for s in S[f]})
        o.write(f"{tb:08X}\t{len(tables[tb])}\t{' '.join(f'{f:08X}' for f in sorted(installs[tb]))}\t{' | '.join(ss)[:300]}\n")
print(f"{len(tables)} tables, {sum(1 for t in tables if installs[t])} with an installer found")
hot = sorted(F, key=lambda k: -float(F[k]["self_pct"]))[:NH]
for f in hot:
    tbs = sorted(member[f])
    desc = []
    for tb in tbs[:3]:
        ins = sorted(installs[tb])[:3]
        ss = sorted({s for x in installs[tb] for s in S[x]})[:3]
        desc.append(f"table {tb:08X}[{tables[tb].index(f)}/{len(tables[tb])}] ctor {','.join(f'{x:X}' for x in ins) or '-'} {'; '.join(ss)[:60]}")
    print(f"{f:08X} {float(F[f]['self_pct']):4.1f}%  " + (" || ".join(desc) if desc else "(no table)"))
