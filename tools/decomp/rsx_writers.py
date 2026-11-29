#!/usr/bin/env python3
"""rsx_writers.py -- the PPU functions that write RSX command headers, from the EBOOT's own code.

    rsx_writers.py <disasm.txt> <functions.json> <out dir>

disasm.txt: one instruction per line ("ADDR:  WORD  mnemonic operands", engine/tools/ppu_disasm.py).
Constants are tracked per register inside a function (lis/oris/ori/addi/li; any other write forgets
the register); a stw/stwx/stwu of a value that is an RSX command header -- method < 0x2000 with an
engine name, count 1..256, subchannel 0, increment/non-increment form -- counts as a command write.
Writes <out>/rsx_writers.tsv (function, headers, distinct methods, the methods) and prints a summary."""
import collections, json, os, re, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gs_task"))
from gstrace import load_engine_methods
NV = load_engine_methods()
dis, fj, out = sys.argv[1:4]
fns = sorted((int(f["start"], 16), int(f["end"], 16)) for f in json.load(open(fj)))
import bisect
starts = [s for s, _ in fns]
def fn_of(a):
    i = bisect.bisect_right(starts, a) - 1
    return fns[i][0] if i >= 0 and a < fns[i][1] else None
def is_header(v):
    if v < 0x40000 or (v & 3): return None
    if (v >> 29) not in (0, 2): return None
    if (v >> 13) & 7: return None
    m, c = v & 0x1FFC, (v >> 18) & 0x7FF
    if not (1 <= c <= 256) or m not in NV: return None
    return m, c
rx = re.compile(r"^([0-9A-F]{8}):\s+[0-9A-F]{8}\s+(\S+)\s*(.*)$")
reg = {}; cur = None
hits = collections.defaultdict(list)
def num(s): return int(s, 0)
for l in open(dis):
    m = rx.match(l)
    if not m: continue
    a = int(m.group(1), 16); mn = m.group(2); ops = [o.strip() for o in m.group(3).split(",")]
    f = fn_of(a)
    if f != cur: reg = {}; cur = f
    if f is None: continue
    try:
        if mn == "lis": reg[ops[0]] = (num(ops[1]) << 16) & 0xFFFFFFFF; continue
        if mn == "li": reg[ops[0]] = num(ops[1]) & 0xFFFFFFFF; continue
        if mn in ("ori", "oris", "addi", "addic") and len(ops) == 3:
            s = reg.get(ops[1]); imm = num(ops[2])
            if s is None or (mn.startswith("addi") and ops[1] == "r0"): reg.pop(ops[0], None); continue
            v = s | imm if mn == "ori" else s | (imm << 16) if mn == "oris" else s + imm
            reg[ops[0]] = v & 0xFFFFFFFF; continue
        if mn in ("stw", "stwx", "stwu", "stwbrx"):
            v = reg.get(ops[0])
            if v is not None:
                h = is_header(v)
                if h: hits[f].append(h)
            continue
    except ValueError:
        pass
    if ops and re.fullmatch(r"r\d+", ops[0]) and not mn.startswith(("st", "cmp", "b", "mt", "tw", "dcb")):
        reg.pop(ops[0], None)
    if mn in ("bl", "bctrl", "blrl"):
        for r in ("r0", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12"): reg.pop(r, None)
os.makedirs(out, exist_ok=True)
DRAW = {0x1808, 0x1814, 0x1818, 0x1824, 0x1828, 0x182C}
meth = collections.Counter()
with open(os.path.join(out, "rsx_writers.tsv"), "w") as o:
    o.write("func\theaders\tmethods\tdraws\tlist\n")
    for f in sorted(hits):
        ms = collections.Counter(m for m, _ in hits[f]); meth.update(ms.keys())
        o.write(f"{f:08X}\t{len(hits[f])}\t{len(ms)}\t{sum(v for k, v in ms.items() if k in DRAW)}\t"
                + " ".join(f"{NV[k]}x{v}" for k, v in ms.most_common()) + "\n")
def rng(f): return "pxd 0xE1-0xEF" if 0xE10000 <= f < 0xF00000 else "libs 0xF0+" if f >= 0xF00000 else "game <0xE1"
byr = collections.Counter(rng(f) for f in hits)
draws = [f for f in hits if any(m in DRAW for m, _ in hits[f])]
print(f"{len(hits)} functions write RSX command headers ({sum(len(v) for v in hits.values())} header stores); by range: {dict(byr)}")
print(f"{len(draws)} of them write draw methods (BEGIN_END / DRAW_*): by range {dict(collections.Counter(rng(f) for f in draws))}")
print("distinct methods written:", len(meth))
