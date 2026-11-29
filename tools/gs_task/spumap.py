#!/usr/bin/env python3
"""spumap.py -- an automatic map of an SPU program, the groundwork for rewriting it natively.

    spumap.py <spu.elf> [--lift <spu_recomp.c>] [--prof <perf report>] [--yield 0xB640,0xB678,0xB6C0]
              [--out <dir>]

Reads the SPU ELF, decodes every instruction (engine/tools/spu_disasm.py) and writes to <dir>:
  functions.tsv   every function: range, size, callers/callees, loops, instruction mix, channel use,
                  constant LS accesses, RSX-command-like constants, profile share (self and inclusive)
  callgraph.dot   the static call graph (indirect calls marked)
  units.tsv       the dominator tree of the call graph cut into rewrite units: each unit is a function
                  with everything only it reaches, its inclusive profile share, and its I/O (LS ranges
                  read/written, DMA, channels, calls into the yield helpers)
  lsmap.tsv       every constant local-store address read or written, by whom
  dma.tsv         every channel access, with the constant operands that could be resolved
  REPORT.md       the summary

Static analysis only: register values are tracked by straight-line constant propagation inside each
function (il/ila/ilhu/iohl/ai/ori/a on known values), reset at every branch target; a value that
comes from a caller or memory is "?". Function starts come from the lift (one C function per SPU
function) when given, plus every brsl/brasl target.
"""
import argparse
import collections
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "engine", "tools"))
from spu_disasm import disassemble_spu          # noqa: E402
from find_spu_functions import parse_elf        # noqa: E402

REG = re.compile(r"\$r(\d+)")
BRANCH_IMM = {"br", "bra", "brnz", "brz", "brhnz", "brhz"}
CALL_IMM = {"brsl", "brasl"}
IND = {"bi", "bisl", "biz", "binz", "bihz", "bihnz", "bisled", "iret"}
CLASS = [
    ("float", re.compile(r"^(f[a-z]+|dfa|dfs|dfm|cflts|cfltu|csflt|cuflt)$")),
    ("shuffle", re.compile(r"^(shufb|rotq.*|shlq.*|cbd|chd|cwd|cdd|cbx|chx|cwx|cdx|fsmb.*|gb.*|selb)$")),
    ("load", re.compile(r"^(lq[adrx])$")),
    ("store", re.compile(r"^(stq[adrx])$")),
    ("branch", re.compile(r"^(br.*|bi.*|hbr.*|hbr)$")),
    ("channel", re.compile(r"^(wrch|rdch|rchcnt)$")),
    ("stop", re.compile(r"^(stop|stopd|sync|dsync|lnop|nop)$")),
]
MFC_CMDS = {0x20: "PUT", 0x24: "PUTB", 0x28: "PUTF", 0x40: "GET", 0x44: "GETB", 0x48: "GETF",
            0x24 | 0x10: "PUTL?", 0x44 | 0x10: "GETL?", 0xD0: "GETLLAR", 0xB4: "PUTLLC",
            0xB0: "PUTLLUC", 0xB8: "PUTQLLUC", 0x30: "PUTR?"}


def imm(tok):
    tok = tok.strip()
    try:
        return int(tok, 0)
    except ValueError:
        return None


def ops(insn):
    return [t.strip() for t in insn.operands.split(",")] if insn.operands else []


def regs(tok):
    return [int(x) for x in REG.findall(tok)]


def klass(m):
    for name, rx in CLASS:
        if rx.match(m):
            return name
    return "int"


def looks_like_nv_header(v):
    """A GCM method header: (count << 18) | method, count 1..2047, method < 0x10000 and word aligned,
    no jump/call/flag bits (bits 29..31)."""
    if v is None or v & 3 or v >> 29:
        return False
    count, method = (v >> 18) & 0x7FF, v & 0xFFFC
    return 1 <= count <= 64 and 0x40 <= method < 0x2000 and (v >> 16) & 3 == 0


def load_profile(path):
    """perf report lines '  1.23%  sym' (the hybrid PMU doubles the totals: shares are normalised to
    the file's own sum)."""
    prof = {}
    if not path:
        return prof
    rows = []
    for line in open(path):
        m = re.match(r"\s*([\d.]+)%\s+(?:\[\.\]\s+)?(\S+)", line)
        if m:
            rows.append((float(m.group(1)), m.group(2)))
    tot = sum(p for p, _ in rows) or 1.0
    for p, s in rows:
        m = re.search(r"spu_func_([0-9A-Fa-f]+)$", s)
        if m:
            prof[int(m.group(1), 16)] = prof.get(int(m.group(1), 16), 0.0) + 100.0 * p / tot
    return prof


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("elf")
    ap.add_argument("--lift")
    ap.add_argument("--prof")
    ap.add_argument("--yield", dest="yields", default="")
    ap.add_argument("--out", default="spumap_out")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)

    buf = open(a.elf, "rb").read()
    elf = parse_elf(buf)
    ls = bytearray(0x40000)
    text = None
    for ph in elf["phs"]:
        if ph["type"] != 1:
            continue
        ls[ph["vaddr"]:ph["vaddr"] + ph["filesz"]] = buf[ph["off"]:ph["off"] + ph["filesz"]]
        if ph["flags"] & 1:
            text = (ph["vaddr"], ph["vaddr"] + ph["filesz"])
    data_ranges = [(ph["vaddr"], ph["vaddr"] + ph["memsz"]) for ph in elf["phs"] if ph["type"] == 1 and not ph["flags"] & 1]
    insns = disassemble_spu(bytes(ls[text[0]:text[1]]), text[0])
    by_addr = {i.addr: i for i in insns}
    yields = {int(x, 0) for x in a.yields.split(",") if x}

    # ---- function starts
    starts = {elf["entry"]}
    chunks = set()
    if a.lift:
        for m in re.finditer(r"spu_func_([0-9A-Fa-f]{4,8})\s*\(", open(a.lift, errors="replace").read()):
            chunks.add(int(m.group(1), 16))
    # address-taken code: an il/ila of a code address (a function pointer being built) and code
    # addresses stored in the data image (dispatch tables)
    def is_code(v):
        return v is not None and text[0] <= v < text[1] and not v & 3
    taken = collections.defaultdict(set)          # target -> functions (filled below) / "data"
    taken_sites = []
    for i in insns:
        if i.mnemonic in ("ila", "il") and len(ops(i)) == 2:
            v = imm(ops(i)[1])
            if is_code(v) and v in by_addr and by_addr[v].mnemonic not in ("lnop", "nop") :
                taken_sites.append((i.addr, v))
    data_ptrs = []
    for d0, d1 in [(ph["vaddr"], ph["vaddr"] + ph["filesz"]) for ph in elf["phs"] if ph["type"] == 1]:
        for x in range(d0 & ~3, d1 - 3, 4):
            if text[0] <= x < text[1]:
                continue
            v = struct.unpack_from(">I", ls, x)[0]
            if is_code(v) and v >= text[0] + 0x10:
                data_ptrs.append((x, v))
    for _, v in taken_sites + data_ptrs:
        starts.add(v)
    for i in insns:
        if i.mnemonic in CALL_IMM:
            t = imm(ops(i)[-1])
            if t is not None and text[0] <= t < text[1]:
                starts.add(t)
    starts = sorted(s for s in starts if text[0] <= s < text[1])
    bounds = {s: (starts[k + 1] if k + 1 < len(starts) else text[1]) for k, s in enumerate(starts)}

    # branch targets (for resetting constant propagation)
    targets = set()
    for i in insns:
        if i.mnemonic in BRANCH_IMM or i.mnemonic in CALL_IMM:
            t = imm(ops(i)[-1])
            if t is not None:
                targets.add(t)

    F = {}
    lsmap = collections.defaultdict(lambda: {"r": collections.Counter(), "w": collections.Counter()})
    dma = []
    for s in starts:
        e = bounds[s]
        f = dict(start=s, end=e, n=(e - s) // 4, callees=collections.Counter(), ind_calls=0, ind_jumps=0,
                 loops=0, mix=collections.Counter(), chan=collections.Counter(), ls_r=set(), ls_w=set(),
                 nv=set(), yields=collections.Counter(), stops=collections.Counter(), tail=set(), refs=set())
        known = {}
        for addr in range(s, e, 4):
            i = by_addr.get(addr)
            if not i:
                continue
            if addr in targets and addr != s:
                known = {}
            m, o = i.mnemonic, ops(i)
            f["mix"][klass(m)] += 1
            rr = [regs(t) for t in o]
            dst = rr[0][0] if rr and rr[0] else None
            # ---- constant propagation
            val = None
            if m in ("il", "ila") and len(o) == 2:
                val = imm(o[1]); val = (val & 0xFFFFFFFF) if val is not None else None
                if m == "il" and val is not None and val & 0x8000:
                    val |= 0xFFFF0000
            elif m == "ilhu" and len(o) == 2:
                v = imm(o[1]); val = ((v & 0xFFFF) << 16) if v is not None else None
            elif m == "iohl" and len(o) == 2 and dst in known:
                v = imm(o[1]); val = (known[dst] | (v & 0xFFFF)) if v is not None else None
            elif m in ("ai", "ahi") and len(o) == 3 and rr[1] and rr[1][0] in known:
                v = imm(o[2]); val = (known[rr[1][0]] + v) & 0xFFFFFFFF if v is not None else None
            elif m == "ori" and len(o) == 3 and rr[1] and rr[1][0] in known and imm(o[2]) == 0:
                val = known[rr[1][0]]
            elif m == "a" and len(o) == 3 and rr[1] and rr[2] and rr[1][0] in known and rr[2][0] in known:
                val = (known[rr[1][0]] + known[rr[2][0]]) & 0xFFFFFFFF
            if dst is not None and m not in ("stqd", "stqa", "stqx", "stqr", "wrch", "brnz", "brz", "brhnz",
                                              "brhz", "bi", "biz", "binz", "hbrr", "hbra", "hbr"):
                if val is None:
                    known.pop(dst, None)
                else:
                    known[dst] = val
            if val is not None and looks_like_nv_header(val):
                f["nv"].add(val)
            # ---- LS accesses
            if m in ("lqa", "stqa") and len(o) == 2:
                ea = imm(o[1])
                if ea is not None:
                    ea &= 0x3FFF0
                    (f["ls_w"] if m == "stqa" else f["ls_r"]).add(ea)
                    lsmap[ea]["w" if m == "stqa" else "r"][s] += 1
            elif m in ("lqd", "stqd") and len(o) == 2:
                mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", o[1])
                if mm and int(mm.group(2)) != 1 and int(mm.group(2)) in known:   # $r1 = stack
                    ea = (known[int(mm.group(2))] + int(mm.group(1), 0)) & 0x3FFF0
                    (f["ls_w"] if m == "stqd" else f["ls_r"]).add(ea)
                    lsmap[ea]["w" if m == "stqd" else "r"][s] += 1
            elif m in ("lqx", "stqx") and len(rr) == 3 and rr[1] and rr[2] and rr[1][0] in known and rr[2][0] in known:
                ea = (known[rr[1][0]] + known[rr[2][0]]) & 0x3FFF0
                (f["ls_w"] if m == "stqx" else f["ls_r"]).add(ea)
                lsmap[ea]["w" if m == "stqx" else "r"][s] += 1
            # ---- control flow
            if m in CALL_IMM:
                t = imm(o[-1])
                if t is not None:
                    f["callees"][t] += 1
                    if t in yields:
                        f["yields"][t] += 1
            elif m in BRANCH_IMM:
                t = imm(o[-1])
                if t is not None:
                    if s <= t <= addr:
                        f["loops"] += 1
                    elif not (s <= t < e):
                        f["tail"].add(t)
                        if t in yields:
                            f["yields"][t] += 1
            elif m == "bisl":
                f["ind_calls"] += 1
            elif m in ("bi", "biz", "binz", "bihz", "bihnz"):
                if not (o and o[-1] == "$r0"):
                    f["ind_jumps"] += 1
            elif m in ("stop", "stopd"):
                f["stops"][o[0] if o else "?"] += 1
            # ---- channels
            if m in ("wrch", "rdch", "rchcnt"):
                ch = o[0] if m == "wrch" else o[-1]
                f["chan"][f"{m}:{ch}"] += 1
                src = rr[-1][0] if m == "wrch" and rr and rr[-1] else None
                v = known.get(src) if src is not None else None
                note = ""
                if m == "wrch" and ch == "MFC_Cmd" and v is not None:
                    note = MFC_CMDS.get(v & 0xFF, f"cmd 0x{v:X}")
                dma.append((addr, s, m, ch, f"0x{v:X}" if v is not None else "?", note))
        F[s] = f

    # ---- callers, profile, inclusive share
    callers = collections.defaultdict(set)
    for s, f in F.items():
        for t in list(f["callees"]) + list(f["tail"]):
            if t in F:
                callers[t].add(s)
    prof_chunks = load_profile(a.prof)
    prof = collections.Counter()
    sorted_starts = starts
    import bisect
    for c, pv in prof_chunks.items():
        k = bisect.bisect_right(sorted_starts, c) - 1
        if k >= 0:
            prof[sorted_starts[k]] += pv
    # address-taken edges: the function that builds a code pointer (or "data" tables) may call it
    for site, v in taken_sites:
        k = bisect.bisect_right(sorted_starts, site) - 1
        if k >= 0 and v in F and v != sorted_starts[k]:
            F[sorted_starts[k]]["refs"].add(v)
            callers[v].add(sorted_starts[k])
    succ = {s: [t for t in list(F[s]["callees"]) + sorted(F[s]["tail"]) + sorted(F[s]["refs"]) if t in F] for s in F}
    # roots: the entry, plus code reached only through the data tables (a pseudo root "data")

    # dominator tree from the entry (iterative, Cooper-Harvey-Kennedy)
    entry = elf["entry"] if elf["entry"] in F else starts[0]
    order, seen = [], set()
    stack = [(entry, iter(succ[entry]))]
    seen.add(entry)
    while stack:
        n, it = stack[-1]
        nxt = next(it, None)
        if nxt is None:
            order.append(n); stack.pop()
        elif nxt not in seen:
            seen.add(nxt); stack.append((nxt, iter(succ[nxt])))
    rpo = list(reversed(order))
    idx = {n: k for k, n in enumerate(rpo)}
    preds = {n: [p for p in callers[n] if p in idx] for n in rpo}
    idom = {entry: entry}
    changed = True
    while changed:
        changed = False
        for n in rpo[1:]:
            ps = [p for p in preds[n] if p in idom]
            if not ps:
                continue
            new = ps[0]
            for p in ps[1:]:
                x, y = p, new
                while x != y:
                    while idx[x] > idx[y]:
                        x = idom[x]
                    while idx[y] > idx[x]:
                        y = idom[y]
                new = x
            if idom.get(n) != new:
                idom[n] = new; changed = True
    kids = collections.defaultdict(list)
    for n, d in idom.items():
        if n != d:
            kids[d].append(n)

    def subtree(n):
        out, st = [], [n]
        while st:
            x = st.pop(); out.append(x); st.extend(kids[x])
        return out

    incl = {}
    for n in F:
        incl[n] = sum(prof.get(x, 0.0) for x in subtree(n)) if n in idom else prof.get(n, 0.0)
    unreached = [s for s in F if s not in idom]

    # ---- outputs
    H = lambda v: f"0x{v:05X}"
    with open(os.path.join(a.out, "functions.tsv"), "w") as w:
        w.write("start\tend\tinsns\tself%\tincl%\tcallers\tcallees\tind_calls\tind_jumps\tloops\tfloat\tshuffle\tload\tstore\tbranch\tchannel\tyield_calls\tstops\tnv_consts\tls_read\tls_write\n")
        for s in starts:
            f = F[s]
            w.write("\t".join([H(s), H(f["end"]), str(f["n"]), f"{prof.get(s,0):.2f}", f"{incl.get(s,0):.2f}",
                               ",".join(H(c) for c in sorted(callers[s])) or "-",
                               ",".join(H(c) for c in sorted(f["callees"])) or "-",
                               str(f["ind_calls"]), str(f["ind_jumps"]), str(f["loops"])]
                              + [str(f["mix"][k]) for k in ("float", "shuffle", "load", "store", "branch", "channel")]
                              + [",".join(f"{H(k)}x{v}" for k, v in f["yields"].items()) or "-",
                                 ",".join(f"{k}x{v}" for k, v in f["stops"].items()) or "-",
                                 ",".join(f"0x{v:08X}" for v in sorted(f["nv"])) or "-",
                                 ",".join(H(x) for x in sorted(f["ls_r"])) or "-",
                                 ",".join(H(x) for x in sorted(f["ls_w"])) or "-"]) + "\n")
    with open(os.path.join(a.out, "callgraph.dot"), "w") as w:
        w.write("digraph spu {\n  node [shape=box,fontsize=9];\n")
        for s in starts:
            p = prof.get(s, 0)
            col = "red" if p >= 1 else "orange" if p >= 0.3 else "black"
            extra = " (yield)" if s in yields else ""
            w.write(f'  f{s:X} [label="{H(s)}{extra}\\n{F[s]["n"]} insn  {p:.1f}%/{incl.get(s,0):.1f}%",color={col}];\n')
            for t in F[s]["callees"]:
                if t in F:
                    w.write(f"  f{s:X} -> f{t:X};\n")
            for t in F[s]["tail"]:
                if t in F:
                    w.write(f"  f{s:X} -> f{t:X} [style=dashed];\n")
            for t in F[s]["refs"]:
                w.write(f"  f{s:X} -> f{t:X} [style=dotted,color=blue];\n")
            if F[s]["ind_calls"]:
                w.write(f'  f{s:X} -> ind{s:X} [style=dotted]; ind{s:X} [label="indirect x{F[s]["ind_calls"]}",shape=ellipse];\n')
        w.write("}\n")
    with open(os.path.join(a.out, "lsmap.tsv"), "w") as w:
        w.write("ls_addr\tregion\treaders\twriters\n")
        for ea in sorted(lsmap):
            reg = "code" if text[0] <= ea < text[1] else next((f"data {H(d0)}-{H(d1)}" for d0, d1 in data_ranges if d0 <= ea < d1), "outside image")
            w.write(f"{H(ea)}\t{reg}\t" + ",".join(f"{H(k)}x{v}" for k, v in lsmap[ea]["r"].items()) + "\t"
                    + ",".join(f"{H(k)}x{v}" for k, v in lsmap[ea]["w"].items()) + "\n")
    with open(os.path.join(a.out, "dma.tsv"), "w") as w:
        w.write("site\tfunction\top\tchannel\tvalue\tnote\n")
        for d in dma:
            w.write(f"{H(d[0])}\t{H(d[1])}\t{d[2]}\t{d[3]}\t{d[4]}\t{d[5]}\n")

    # units: children of the entry chain in the dominator tree, recursively split while a unit
    # holds more than 15% of the profile and has dominated children
    def unit_io(n):
        st = subtree(n)
        io = dict(r=set(), w=set(), chan=collections.Counter(), y=collections.Counter(), nv=set(), ind=0, insn=0)
        for x in st:
            f = F[x]
            io["r"] |= f["ls_r"]; io["w"] |= f["ls_w"]; io["chan"] += f["chan"]; io["y"] += f["yields"]
            io["nv"] |= f["nv"]; io["ind"] += f["ind_calls"] + f["ind_jumps"]; io["insn"] += f["n"]
        return st, io

    def ranges(addrs):
        out, cur = [], None
        for x in sorted(addrs):
            if cur and x <= cur[1] + 0x10:
                cur[1] = x
            else:
                if cur:
                    out.append(cur)
                cur = [x, x]
        if cur:
            out.append(cur)
        return " ".join(H(p) if p == q else f"{H(p)}-{H(q + 15)}" for p, q in out) or "-"

    units, work = [], [entry]
    while work:
        n = work.pop()
        ch = sorted(kids[n], key=lambda x: -incl.get(x, 0))
        if n == entry or (incl.get(n, 0) > 15 and ch and len(subtree(n)) > 8):
            if n != entry:
                units.append((n, True))
            work.extend(ch)
        else:
            units.append((n, False))
    units = [(n, split) for n, split in units if not split]
    units.sort(key=lambda u: -incl.get(u[0], 0))
    with open(os.path.join(a.out, "units.tsv"), "w") as w:
        w.write("unit\tincl%\tfunctions\tinsns\tindirect\tls_read\tls_write\tchannels\tyield_calls\tnv_consts\n")
        for n, _ in units:
            st, io = unit_io(n)
            w.write(f"{H(n)}\t{incl.get(n,0):.2f}\t{len(st)}\t{io['insn']}\t{io['ind']}\t{ranges(io['r'])}\t{ranges(io['w'])}\t"
                    + (",".join(f"{k}x{v}" for k, v in io["chan"].items()) or "-") + "\t"
                    + (",".join(f"{H(k)}x{v}" for k, v in io["y"].items()) or "-") + "\t"
                    + (",".join(f"0x{v:08X}" for v in sorted(io["nv"])) or "-") + "\n")

    # ---- report
    tot_prof = sum(prof.values())
    mix = collections.Counter()
    for f in F.values():
        mix += f["mix"]
    nins = sum(mix.values())
    with open(os.path.join(a.out, "REPORT.md"), "w") as w:
        w.write(f"# {os.path.basename(a.elf)}\n\n")
        w.write(f"- code {H(text[0])}-{H(text[1])} ({nins} instructions), entry {H(entry)}; data/bss: "
                + ", ".join(f"{H(d0)}-{H(d1)}" for d0, d1 in data_ranges) + "\n")
        w.write(f"- code pointers: {len(taken_sites)} built in code (il/ila), {len(data_ptrs)} in data tables; "
                f"{len(chunks)} lift chunks mapped onto the functions\n")
        w.write(f"- {len(F)} functions; {len(idom)} reached from the entry by direct calls/jumps, "
                f"{len(unreached)} only through indirect branches or not at all\n")
        w.write("- instruction mix: " + ", ".join(f"{k} {100*v/nins:.0f}%" for k, v in mix.most_common()) + "\n")
        w.write(f"- profile: {tot_prof:.0f}% of the thread's samples fall in this image's functions\n\n")
        w.write("## Hottest functions (self share of the thread)\n\n| function | insns | self | incl | loops | float/shuf | callers | yields |\n|---|---|---|---|---|---|---|---|\n")
        for s in sorted(F, key=lambda x: -prof.get(x, 0))[:25]:
            f = F[s]
            w.write(f"| {H(s)} | {f['n']} | {prof.get(s,0):.2f}% | {incl.get(s,0):.2f}% | {f['loops']} | "
                    f"{f['mix']['float']}/{f['mix']['shuffle']} | {len(callers[s])} | {sum(f['yields'].values())} |\n")
        w.write("\n## Rewrite units (dominator subtrees, by inclusive share)\n\n| unit | incl | funcs | insns | indirect | LS read | LS write | channels | yields |\n|---|---|---|---|---|---|---|---|---|\n")
        for n, _ in units[:20]:
            st, io = unit_io(n)
            w.write(f"| {H(n)} | {incl.get(n,0):.2f}% | {len(st)} | {io['insn']} | {io['ind']} | {ranges(io['r'])[:60]} | "
                    f"{ranges(io['w'])[:60]} | " + (", ".join(f"{k}x{v}" for k, v in io['chan'].most_common(4)) or "-")
                    + f" | {sum(io['y'].values())} |\n")
        nvf = sorted((s for s in F if F[s]["nv"]), key=lambda x: -len(F[x]["nv"]))
        w.write(f"\n## Functions building RSX-command-like constants ({len(nvf)})\n\n")
        for s in nvf[:25]:
            w.write(f"- {H(s)} ({prof.get(s,0):.2f}%): " + ", ".join(f"0x{v:08X}" for v in sorted(F[s]['nv'])[:8]) + "\n")
        w.write("\n## DMA and channels\n\n")
        cmds = collections.Counter((d[3], d[5] or d[4]) for d in dma)
        for (ch, v), c in cmds.most_common(30):
            w.write(f"- {ch} {v}: {c} site(s)\n")
        yf = sorted((s for s in F if F[s]["yields"]), key=lambda x: -prof.get(x, 0))
        w.write(f"\n## Functions that yield to the SPURS kernel ({len(yf)})\n\n" + ", ".join(H(s) for s in yf[:60]) + "\n")
        w.write("\n## Code pointers in data (dispatch tables)\n\n" + ", ".join(f"[{H(x)}]={H(v)}" for x, v in data_ptrs[:80]) + "\n")
        w.write("\n## Limits\n\n- Constants are tracked inside one function only; arguments and loaded values are unknown.\n"
                "- Indirect branches (bisl/bi through a register) are not resolved: their targets are missing from the graph.\n"
                "- The profile is a CPU sample of the thread; time in the engine's emulation helpers is not attributed here.\n")
    print(f"{len(F)} functions, {len(units)} units, {len(dma)} channel sites -> {a.out}/REPORT.md")


if __name__ == "__main__":
    main()
