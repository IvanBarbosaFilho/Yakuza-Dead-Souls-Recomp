#!/usr/bin/env python3
"""gendossier.py -- one dossier per generator method of an SPU state-machine task (gs_task): what a native
rewrite of that method has to reproduce.

    gendossier.py <spu.elf> --map <spumap out> --dyn <gstrace out> [--out <dir>] [--yield 0xB640,...]

A method is an indirect-branch target of the dispatcher (gstrace indirect.tsv, link 0x4F60 = the call
in 0x4F00; the object pointer arrives in r3). For each one:
  - the code reachable from it inside the image (following branches and fall-through; direct calls are
    listed, not entered), up to its returns (bi $r0), yields (calls of the --yield helpers) and
    indirect branches;
  - the object fields it reads and writes: a forward dataflow of symbolic values (root, offset) over the
    reachable blocks, roots = the entry registers (r3 = the object, r1 = the stack, r0 = the link) and
    the constant zero; a load/store whose address is (r3, k) touches field +k; (r1, k) is the frame;
    constant addresses are local-store globals; anything else is "computed";
  - the helpers it calls (direct brsl targets), the RSX-method-like constants it builds, loops, size;
  - its dynamic weight (calls per second from the trace, profile share of its function).
Writes <out>/dossier/<target>.md and <out>/GENERATORS.md (ranked).
"""
import argparse
import collections
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "engine", "tools"))
from spu_disasm import disassemble_spu          # noqa: E402
from find_spu_functions import parse_elf        # noqa: E402

REG = re.compile(r"\$r(\d+)")
BR = {"br", "bra", "brz", "brnz", "brhz", "brhnz"}
CALL = {"brsl", "brasl"}
LOADS = {"lqd", "lqx", "lqa", "lqr"}
STORES = {"stqd", "stqx", "stqa", "stqr"}
NORES = STORES | BR | {"wrch", "bi", "biz", "binz", "bihz", "bihnz", "hbr", "hbra", "hbrr", "stop", "stopd",
                      "lnop", "nop", "sync", "dsync", "iret", "heq", "heqi", "hgt", "hgti", "hlgt", "hlgti"}
NAMES = {0x5110: "slot_alloc", 0x5F28: "dma_put_slot", 0x6248: "dma_poll", 0x50C0: "list_op_50C0",
         0x6A30: "emit_6A30", 0x3C78: "method_call"}


def ops(i):
    return [t.strip() for t in i.operands.split(",")] if i.operands else []


def regs(t):
    return [int(x) for x in REG.findall(t)]


def imm(t):
    try:
        return int(t, 0)
    except ValueError:
        return None


def looks_nv(v):
    if v is None or v & 3 or v >> 29:
        return False
    cnt, m = (v >> 18) & 0x7FF, v & 0xFFFC
    return 1 <= cnt <= 64 and 0x40 <= m < 0x2000 and (v >> 16) & 3 == 0


def rname(root):
    """a readable name of a symbolic root: obj, obj->+0xC, obj->+0xC->+0x8 ..."""
    if root == ("obj",):
        return "obj"
    if root == ("sp",):
        return "sp"
    if root and root[0] == "ld":
        _, base, off = root
        return f"{rname(base)}->+0x{off & 0xFFFF:X}"
    if root and root[0] == "const":
        return "LS"
    if root and root[0] == "in":
        return f"r{root[1]}@entry"
    if root and root[0] == "ret":
        return NAMES.get(root[1], f"call_{root[1]:05X}") + "()"
    return "?"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--map", required=True)
    ap.add_argument("--dyn", required=True)
    ap.add_argument("--out", default=None)
    ap.add_argument("--yield", dest="yields", default="0xB640,0xB678,0xB6C0")
    ap.add_argument("--link", default="0x4F00", help="the dispatcher function whose indirect calls are the methods")
    a = ap.parse_args()
    out = a.out or a.map
    os.makedirs(os.path.join(out, "dossier"), exist_ok=True)
    yields = {int(x, 0) for x in a.yields.split(",") if x}

    buf = open(a.elf, "rb").read()
    elf = parse_elf(buf)
    ph = next(p for p in elf["phs"] if p["type"] == 1 and p["flags"] & 1)
    insns = disassemble_spu(buf[ph["off"]:ph["off"] + ph["filesz"]], ph["vaddr"])
    by = {i.addr: i for i in insns}
    lo_t, hi_t = ph["vaddr"], ph["vaddr"] + ph["filesz"]
    funcs = []
    for line in open(os.path.join(a.map, "functions.tsv")).read().splitlines()[1:]:
        c = line.split("\t")
        funcs.append((int(c[0], 16), int(c[1], 16), float(c[3])))
    funcs.sort()

    def fn_of(x):
        best = None
        for s, e, p in funcs:
            if s <= x < e:
                best = (s, e, p)
        return best

    # the methods: indirect targets called from the dispatcher, with their rate
    rate = collections.Counter()
    for line in open(os.path.join(a.dyn, "indirect.tsv")).read().splitlines()[1:]:
        src, dst, per_s = line.split("\t")
        if not src.startswith(a.link.replace("0x", "0x0") if len(a.link) == 6 else a.link):
            if not src.startswith("0x%05X" % int(a.link, 0)):
                continue
        base, _, off = dst.partition("+")
        if base == "outside":
            continue
        t = int(base, 16) + (int(off, 16) if off else 0)
        rate[t] += float(per_s)

    rows = []
    for t in sorted(rate):
        # ---- reachable blocks from t (no entering calls)
        seen, work, order = set(), [t], []
        rets, ylds, ibs, calls = [], [], [], collections.Counter()
        while work:
            pc = work.pop()
            while lo_t <= pc < hi_t and pc not in seen:
                seen.add(pc); order.append(pc)
                i = by.get(pc)
                if not i:
                    break
                m, o = i.mnemonic, ops(i)
                if m in CALL:
                    tg = imm(o[-1])
                    if tg in yields:
                        ylds.append(pc)
                    elif tg is not None:
                        calls[tg] += 1
                    pc += 4; continue
                if m in BR:
                    tg = imm(o[-1])
                    if tg is not None:
                        work.append(tg)
                    if m in ("br", "bra"):
                        break
                    pc += 4; continue
                if m == "bi":
                    (rets if o and o[-1] == "$r0" else ibs).append(pc); break
                if m in ("biz", "binz", "bihz", "bihnz"):
                    (rets if o and o[-1] == "$r0" else ibs).append(pc); pc += 4; continue
                if m == "bisl":
                    ibs.append(pc); pc += 4; continue
                if m in ("stop", "stopd"):
                    break
                pc += 4
        code = sorted(seen)
        # ---- forward symbolic dataflow (iterate to a fixpoint over the reachable instructions in order)
        UNK = None
        entry = {3: (("obj",), 0), 1: (("sp",), 0), 0: (("link",), 0), 4: (("in", 4), 0)}
        for r_ in range(80, 128):
            entry[r_] = (("in", r_), 0)   # callee-saved: whatever the generator left there (its state pointers)
        state_in = {t: dict(entry)}
        fields_r, fields_w, globals_r, globals_w = collections.Counter(), collections.Counter(), collections.Counter(), collections.Counter()
        frame_r, frame_w, computed = collections.Counter(), collections.Counter(), collections.Counter()
        struct_r, struct_w = collections.Counter(), collections.Counter()
        nv, loops = set(), 0
        succs = {}
        for pc in code:
            i = by[pc]; m, o = i.mnemonic, ops(i)
            nx = []
            if m in BR:
                tg = imm(o[-1])
                if tg in seen:
                    nx.append(tg)
                    if tg <= pc:
                        loops += 1
                if m not in ("br", "bra") and pc + 4 in seen:
                    nx.append(pc + 4)
            elif m in ("bi",) or m in ("stop", "stopd"):
                pass
            elif pc + 4 in seen:
                nx.append(pc + 4)
            succs[pc] = nx

        def meet(a_, b_):
            if a_ is None:
                return dict(b_)
            out_ = {}
            for k in a_:
                if k in b_:
                    if a_[k] == b_[k]:
                        out_[k] = a_[k]
                    elif a_[k] and b_[k] and a_[k][0] == b_[k][0] and a_[k][0] not in (("quad",), ("const",)):
                        out_[k] = (a_[k][0], None)      # same base, moving offset: an array over it
            return out_

        changed = True
        for _ in range(40):
            if not changed:
                break
            changed = False
            for pc in code:
                st = dict(state_in.get(pc, {}))
                i = by[pc]; m, o = i.mnemonic, ops(i)
                rr = [regs(x) for x in o]
                dst = rr[0][0] if rr and rr[0] and m not in NORES else None
                nvv = UNK
                if m in ("il", "ila") and len(o) == 2:
                    v = imm(o[1])
                    if v is not None:
                        if m == "il" and v & 0x8000:
                            v -= 0x10000
                        nvv = (("const",), v & 0xFFFFFFFF)
                elif m == "ilhu" and len(o) == 2 and imm(o[1]) is not None:
                    nvv = (("const",), (imm(o[1]) & 0xFFFF) << 16)
                elif m == "iohl" and dst in st and st[dst][0] == ("const",) and imm(o[1]) is not None:
                    nvv = (("const",), st[dst][1] | (imm(o[1]) & 0xFFFF))
                elif m == "ai" and len(o) == 3 and rr[1] and rr[1][0] in st and st[rr[1][0]][0] != ("quad",) and imm(o[2]) is not None:
                    r0_, off = st[rr[1][0]]; nvv = (r0_, None if off is None else (off + imm(o[2])) & 0xFFFFFFFF)
                elif m in ("ori", "shlqbyi") and len(o) == 3 and imm(o[2]) == 0 and rr[1] and rr[1][0] in st:
                    nvv = st[rr[1][0]]
                elif m == "a" and len(o) == 3 and rr[1] and rr[2]:
                    va, vb = st.get(rr[1][0]), st.get(rr[2][0])
                    if va and vb and va[0] == ("const",) and va[1] is not None:
                        nvv = (vb[0], None if vb[1] is None else (vb[1] + va[1]) & 0xFFFFFFFF)
                    elif va and vb and vb[0] == ("const",) and vb[1] is not None:
                        nvv = (va[0], None if va[1] is None else (va[1] + vb[1]) & 0xFFFFFFFF)
                    elif va and vb and va[0] not in (("quad",), ("const",)):
                        nvv = (va[0], None)            # base + a computed index
                    elif va and vb and vb[0] not in (("quad",), ("const",)):
                        nvv = (vb[0], None)
                elif m in ("lqd", "lqx") and dst is not None:
                    a_ = None
                    if m == "lqd" and len(o) == 2:
                        mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", o[1])
                        if mm and int(mm.group(2)) in st and st[int(mm.group(2))][0] != ("quad",):
                            b_ = st[int(mm.group(2))]; a_ = (b_[0], None if b_[1] is None else (b_[1] + int(mm.group(1), 0)) & 0xFFFFFFFF)
                    elif m == "lqx" and len(rr) == 3:
                        va, vb = st.get(rr[1][0]), st.get(rr[2][0])
                        if va and vb and vb[0] == ("const",) and vb[1] is not None and va[1] is not None: a_ = (va[0], (va[1] + vb[1]) & 0xFFFFFFFF)
                        elif va and vb and va[0] == ("const",) and va[1] is not None and vb[1] is not None: a_ = (vb[0], (vb[1] + va[1]) & 0xFFFFFFFF)
                    nvv = (("quad",), a_) if a_ else UNK
                elif m == "rotqby" and rr[1] and rr[2]:
                    q_, sh_ = st.get(rr[1][0]), st.get(rr[2][0])
                    # the word at (root, off) of a quad loaded from (root, off & ~15): a pointer / field load
                    if (q_ and q_[0] == ("quad",) and sh_ and q_[1] and sh_[0] == q_[1][0] and sh_[1] is not None and q_[1][1] is not None
                            and len(str(q_[1][0])) < 120):
                        # the word rotqby brings to the preferred slot: quad base + the shift's low 4 bits
                        nvv = (("ld", q_[1][0], ((q_[1][1] & ~15) + (sh_[1] & 15)) & 0xFFFFFFFF), 0)
                    else:
                        nvv = UNK
                if nvv and nvv[0] == ("const",) and looks_nv(nvv[1]):
                    nv.add(nvv[1])
                if m in CALL:     # a call clobbers the volatile registers; r3 is its result
                    for r_ in list(st):
                        if 2 <= r_ < 80:
                            del st[r_]
                    tg_ = imm(o[-1])
                    if tg_ is not None:
                        st[3] = (("ret", tg_), 0)
                if dst is not None:
                    if nvv is None:
                        st.pop(dst, None)
                    else:
                        st[dst] = nvv
                for n_ in succs.get(pc, []):
                    old = state_in.get(n_)
                    new = meet(old, st)
                    if new != old:
                        state_in[n_] = new; changed = True
        # ---- classify memory accesses
        for pc in code:
            st = state_in.get(pc, {})
            i = by[pc]; m, o = i.mnemonic, ops(i)
            rr = [regs(x) for x in o]
            if m not in LOADS | STORES:
                continue
            w = m in STORES
            addr = None
            add_ = lambda x, y: None if x is None or y is None else (x + y) & 0xFFFFFFFF
            if m in ("lqd", "stqd") and len(o) == 2:
                mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", o[1])
                if mm:
                    b = st.get(int(mm.group(2)))
                    if b:
                        addr = (b[0], add_(b[1], int(mm.group(1), 0)))
            elif m in ("lqx", "stqx") and len(rr) == 3:
                va, vb = st.get(rr[1][0]), st.get(rr[2][0])
                if va and vb and vb[0] == ("const",):
                    addr = (va[0], add_(va[1], vb[1]))
                elif va and vb and va[0] == ("const",):
                    addr = (vb[0], add_(vb[1], va[1]))
                elif va and vb and va[0] not in (("quad",), ("const",)):
                    addr = (va[0], None)
                elif va and vb and vb[0] not in (("quad",), ("const",)):
                    addr = (vb[0], None)
            elif m in ("lqa", "stqa", "lqr", "stqr") and len(o) == 2 and imm(o[1]) is not None:
                addr = (("const",), imm(o[1]) & 0x3FFFF)
            if addr is None:
                computed["w" if w else "r"] += 1
                continue
            root, off = addr
            if root == ("quad",):
                computed["w" if w else "r"] += 1
                continue
            if off is None:
                (struct_w if w else struct_r)[(rname(root) + "[i]", 0)] += 1
                continue
            off16 = off & ~15 if root == ("const",) else off
            if root == ("obj",):
                (fields_w if w else fields_r)[off & 0xFFFF] += 1
            elif root == ("sp",):
                (frame_w if w else frame_r)[off - (1 << 32) if off >> 31 else off] += 1
            elif root == ("const",):
                (globals_w if w else globals_r)[off16] += 1
            else:
                nm = rname(root)
                (struct_w if w else struct_r)[(nm, off & 0xFFFF)] += 1
        f = fn_of(t)
        prof = f[2] if f else 0.0
        rows.append(dict(t=t, func=f[0] if f else None, prof=prof, rate=rate[t], insns=len(code), loops=loops,
                         rets=len(rets), yields=len(ylds), ibs=len(ibs), calls=calls, nv=sorted(nv),
                         fr=fields_r, fw=fields_w, gr=globals_r, gw=globals_w, computed=computed,
                         structs=len({nm for nm, _ in list(struct_r) + list(struct_w)})))
        H = lambda v: f"0x{v:05X}"
        with open(os.path.join(out, "dossier", f"{t:05X}.md"), "w") as w_:
            w_.write(f"# method {H(t)} (function {H(f[0]) if f else '?'}, {f[2] if f else 0:.2f}% of the thread)\n\n")
            w_.write(f"- {rate[t]:,.0f} calls/s; {len(code)} reachable instructions, {loops} back edges, "
                     f"{len(rets)} returns, {len(ylds)} yields, {len(ibs)} indirect branches\n")
            w_.write("- calls: " + (", ".join(f"{NAMES.get(c, H(c))} x{n}" for c, n in calls.most_common()) or "-") + "\n")
            w_.write("- object fields read (offset x accesses): " + (", ".join(f"+0x{k:X}x{n}" for k, n in sorted(fields_r.items())) or "-") + "\n")
            w_.write("- object fields written: " + (", ".join(f"+0x{k:X}x{n}" for k, n in sorted(fields_w.items())) or "-") + "\n")
            w_.write("- LS globals read: " + (", ".join(f"{H(k)}x{n}" for k, n in sorted(globals_r.items())) or "-") + "\n")
            w_.write("- LS globals written: " + (", ".join(f"{H(k)}x{n}" for k, n in sorted(globals_w.items())) or "-") + "\n")
            per_s = collections.defaultdict(lambda: [collections.Counter(), collections.Counter()])
            for (nm, off), n in struct_r.items(): per_s[nm][0][off] += n
            for (nm, off), n in struct_w.items(): per_s[nm][1][off] += n
            for nm in sorted(per_s):
                rd_, wr_ = per_s[nm]
                w_.write(f"- struct {nm}: read " + (", ".join(f"+0x{k:X}" for k in sorted(rd_)) or "-") +
                         "; written " + (", ".join(f"+0x{k:X}" for k in sorted(wr_)) or "-") + "\n")
            w_.write(f"- frame accesses: {sum(frame_r.values())} reads, {sum(frame_w.values())} writes; "
                     f"computed addresses: {computed['r']} reads, {computed['w']} writes\n")
            w_.write("- RSX-method-like constants: " + (", ".join(f"0x{v:08X}" for v in sorted(nv)) or "-") + "\n")
            w_.write("\n## code\n\n```\n" + "\n".join(str(by[p]) for p in code) + "\n```\n")
    # ---- summary
    rows.sort(key=lambda r: -(r["rate"] * r["insns"]))
    with open(os.path.join(out, "GENERATORS.md"), "w") as w_:
        w_.write("# Generator methods (indirect calls of the dispatcher), by calls/s x reachable size\n\n"
                 "| method | function | calls/s | insns | loops | yields | calls | obj fields r/w | sub-structs | unresolved r/w | RSX consts |\n"
                 "|---|---|---|---|---|---|---|---|---|---|---|\n")
        for r in rows:
            w_.write(f"| 0x{r['t']:05X} | 0x{(r['func'] or 0):05X} | {r['rate']:,.0f} | {r['insns']} | {r['loops']} | {r['yields']} | "
                     + ", ".join(f"{NAMES.get(c, '0x%05X' % c)}" for c in r["calls"]) + f" | {len(r['fr'])}/{len(r['fw'])} | {r['structs']} | "
                     f"{r['computed']['r']}/{r['computed']['w']} | {len(r['nv'])} |\n")
    print(f"{len(rows)} methods -> {os.path.join(out, 'GENERATORS.md')}, {os.path.join(out, 'dossier')}/")


if __name__ == "__main__":
    main()
