#!/usr/bin/env python3
"""spu2c.py -- a first-pass decompiler of SPU code into readable C, the starting point of a native rewrite.

    spu2c.py <spu.elf> --start 0x<addr> [--dossier <gendossier out>] [--out file.c]

Follows the code reachable from --start (as gendossier.py does: branches and fall-through; direct calls
are emitted as calls). Each SPU instruction becomes one C statement, with the address in a comment:
  - the compiler's scalar idioms become scalar C:  lqd q,d(b) ; rotqby v,q,b      -> v = LD32(b + d)
                                                    lqd q ; cwd m ; shufb q2,v,q,m ; stqd q2  -> ST32(b + d, v)
  - word-wise integer ops become 32-bit C on the preferred word (a, ai, sf, and, or, xor, shl, rotm,
    ceq, cgt, clgt, il, ila, ilhu/iohl ...): `r5 = r3 + 20;`
  - branches become `if (r) goto L_xxxx;`, calls `r3 = slot_alloc(r3, r4, ...);`, returns `return r3;`
  - everything else stays a vector operation, `r9 = SPU_SHUFB(r1, r2, r3);`, and is flagged VEC.
This is NOT exact C: the scalar reading assumes the preferred word is the one that matters (true for
the compiler's scalar code; spudemand.py proves it where it can). It is for a human to read and rewrite.
"""
import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "engine", "tools"))
from spu_disasm import disassemble_spu          # noqa: E402
from find_spu_functions import parse_elf        # noqa: E402

REG = re.compile(r"\$r(\d+)")
BR = {"br", "bra", "brz", "brnz", "brhz", "brhnz"}
NAMES = {0x5110: "slot_alloc", 0x5F28: "dma_put_slot", 0x6248: "dma_poll", 0x50C0: "list_op_50C0",
         0x6A30: "emit_6A30", 0x3C78: "method_call", 0xB640: "yield_B640", 0xB678: "yield_B678", 0xB6C0: "yield_B6C0"}
BIN = {"a": "+", "sf": "-", "and": "&", "or": "|", "xor": "^", "andc": "& ~", "orc": "| ~",
       "ceq": "==", "cgt": ">", "clgt": ">", "shl": "<<", "rot": "rotl", "mpy": "*", "mpyu": "*"}
IMMOP = {"ai": "+", "sfi": "-", "andi": "&", "ori": "|", "xori": "^", "ceqi": "==", "cgti": ">", "clgti": ">",
         "shli": "<<", "mpyi": "*", "mpyui": "*"}


def ops(i):
    return [t.strip() for t in i.operands.split(",")] if i.operands else []


def r(t):
    m_ = REG.findall(t)
    return int(m_[0]) if m_ else None


def imm(t):
    try:
        return int(t, 0)
    except ValueError:
        return None


LBL = re.compile(r"^L_([0-9A-F]{5}):$")
CGO = re.compile(r"^(\s*)if \((.*)\) goto L_([0-9A-F]{5});(\s*/\*.*\*/)?$")
UGO = re.compile(r"^(\s*)goto L_([0-9A-F]{5});(\s*/\*.*\*/)?$")


def negate(c):
    c = c.strip()
    if re.match(r"^![\w>\-\.\[\]]+$", c):
        return c[1:]
    return f"!{c}" if re.match(r"^[\w>\-\.\[\]]+$", c) else f"!({c})"


def structure(lines):
    """goto -> return / if / do-while where the shape allows; everything else keeps its goto"""
    head, body, tail = lines[:3], lines[3:-1], lines[-1:]
    # 1. a label whose code is only a return: gotos to it become that return
    for _ in range(20):
        changed = False
        idx = {LBL.match(l.strip()).group(1): k for k, l in enumerate(body) if LBL.match(l.strip())}
        for name, k in idx.items():
            nxt = next((l for l in body[k + 1:] if l.strip()), "")
            if nxt.strip().startswith("return ") or nxt.strip().startswith("return;"):
                ret = nxt.strip().split("/*")[0].strip()
                for j, l in enumerate(body):
                    m1, m2 = CGO.match(l), UGO.match(l)
                    if m1 and m1.group(3) == name:
                        body[j] = f"{m1.group(1)}if ({m1.group(2)}) {ret}".ljust(48) + (m1.group(4) or "").strip(); changed = True
                    elif m2 and m2.group(2) == name:
                        body[j] = f"{m2.group(1)}{ret}".ljust(48) + (m2.group(3) or "").strip(); changed = True
        if not changed:
            break
    def clean(b):
        rf = set()
        for l in b:
            rf |= set(re.findall(r"goto L_([0-9A-F]{5})", l))
        b = [l for l in b if not (LBL.match(l.strip()) and LBL.match(l.strip()).group(1) not in rf)]
        out, dead = [], False
        for l in b:
            if LBL.match(l.strip()):
                dead = False
            if not dead:
                out.append(l)
            st = l.strip().split("/*")[0].strip()
            if (st.startswith("return") or UGO.match(l)) and not st.startswith("if") and not st.startswith("}"):
                dead = True
        return out
    body = clean(body)
    def label_at(b, name):
        return next((j for j, x in enumerate(b) if LBL.match(x.strip()) and LBL.match(x.strip()).group(1) == name), None)
    def try_if(b):
        for k, l in enumerate(b):
            m1 = CGO.match(l)
            if not m1:
                continue
            name = m1.group(3)
            t = label_at(b, name)
            if t is None or t <= k:
                continue
            region = b[k + 1:t]
            inner = {LBL.match(x.strip()).group(1) for x in region if LBL.match(x.strip())}
            outside = b[:k] + b[t:]
            if inner and any(re.search(r"goto L_(%s);" % "|".join(inner), x) for x in outside):
                continue
            if any(g not in inner | {name} for x in region for g in re.findall(r"goto L_([0-9A-F]{5})", x)):
                continue
            ind = m1.group(1)
            new = [f"{ind}if ({negate(m1.group(2))}) {{"] + ["    " + x for x in region] + [f"{ind}}}"]
            return b[:k] + new + b[t:], True
        return b, False
    def try_loop(b):
        for k, l in enumerate(b):
            m1 = CGO.match(l)
            if not m1:
                continue
            name = m1.group(3)
            h = label_at(b, name)
            if h is None or h >= k:
                continue
            region = b[h + 1:k]
            inner = {LBL.match(x.strip()).group(1) for x in region if LBL.match(x.strip())}
            outside = b[:h] + b[k + 1:]
            if inner and any(re.search(r"goto L_(%s);" % "|".join(inner), x) for x in outside):
                continue
            if sum(1 for x in b if re.search(r"goto L_%s;" % name, x)) != 1:
                continue
            ind = m1.group(1)
            new = [f"{ind}do {{"] + ["    " + x for x in region] + [f"{ind}}} while ({m1.group(2)});"]
            return b[:h] + new + b[k + 1:], True
        return b, False
    for _ in range(300):
        body, a1 = try_loop(body)
        body, a2 = try_if(body)
        body = clean(body)
        if not (a1 or a2):
            break
    return head + body + tail


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--start", required=True)
    ap.add_argument("--dossier")
    ap.add_argument("--out")
    a = ap.parse_args()
    start = int(a.start, 0)
    buf = open(a.elf, "rb").read()
    elf = parse_elf(buf)
    ph = next(p for p in elf["phs"] if p["type"] == 1 and p["flags"] & 1)
    insns = disassemble_spu(buf[ph["off"]:ph["off"] + ph["filesz"]], ph["vaddr"])
    by = {i.addr: i for i in insns}
    lo_t, hi_t = ph["vaddr"], ph["vaddr"] + ph["filesz"]

    # reachable code (no entering calls)
    seen, work, labels = set(), [start], set()
    while work:
        pc = work.pop()
        while lo_t <= pc < hi_t and pc not in seen:
            seen.add(pc)
            i = by.get(pc)
            if not i:
                break
            m, o = i.mnemonic, ops(i)
            if m in BR:
                t = imm(o[-1])
                if t is not None:
                    work.append(t); labels.add(t)
                if m in ("br", "bra"):
                    break
            if m in ("bi", "stop", "stopd"):
                break
            pc += 4
    code = sorted(seen)
    # idiom pairing inside straight runs: a rotqby of a quad loaded from (base, disp), with base as shift
    loaded = {}        # reg -> (base reg, disp, pc) of its lqd, invalidated on redefinition of either
    skip, ld_of, st_of, fed_by = set(), {}, {}, {}
    run = []
    for pc in code:
        if pc in labels:
            loaded = {}
        i = by[pc]; m, o = i.mnemonic, ops(i)
        rr = [r(t) for t in o]
        if m == "lqd" and len(o) == 2:
            mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", o[1])
            if mm:
                loaded[rr[0]] = (int(mm.group(2)), int(mm.group(1), 0), pc)
        elif m == "lqx" and len(rr) == 3:
            loaded[rr[0]] = (rr[1], ("x", rr[2]), pc)
        elif m in ("lqr", "lqa") and len(o) == 2 and imm(o[1]) is not None:
            loaded[rr[0]] = (None, imm(o[1]) & 0x3FFFF, pc)
        elif m == "rotqbyi" and len(o) == 3 and rr[1] in loaded and loaded[rr[1]][0] is None and imm(o[2]) is not None:
            _, A, lpc = loaded[rr[1]]
            ld_of[pc] = (None, (A & ~15) + (imm(o[2]) & 15)); fed_by[pc] = lpc
        elif m == "rotqby" and len(rr) == 3 and rr[1] in loaded and loaded[rr[1]][0] is not None:
            b, d, lpc = loaded[rr[1]]
            if rr[2] == b:
                ld_of[pc] = (b, d); fed_by[pc] = lpc
        if m not in ("lqd", "lqx", "lqr", "lqa") and rr and rr[0] is not None and m not in ("stqd", "stqx", "stqa", "stqr", "wrch") and m not in BR:
            loaded.pop(rr[0], None)
            for k in [k for k, v in loaded.items() if v[0] == rr[0]]:
                loaded.pop(k, None)
        if m in ("brsl", "brasl", "bisl", "bi", "stop"):
            loaded = {}
    # store idiom: stqd/stqx of a shufb(v, q, cwd-mask) of a quad loaded from the same address
    defs = {}
    for pc in code:
        if pc in labels:
            defs = {}
        i = by[pc]; m, o = i.mnemonic, ops(i)
        rr = [r(t) for t in o]
        if m in ("stqr", "stqa") and rr[0] in defs and defs[rr[0]].mnemonic == "shufb" and imm(o[1]) is not None:
            sh = defs[rr[0]]; so = [r(t) for t in ops(sh)]
            if len(so) == 4 and so[3] in defs and defs[so[3]].mnemonic == "cwd" and so[2] in defs and defs[so[2]].mnemonic in ("lqr", "lqa"):
                cw = defs[so[3]]; co = ops(cw)
                # cwd m, d(rb) with rb 16-byte aligned (the stack pointer): the word at d & 0xC
                if r(co[1]) == 1 and imm(co[2]) is not None:
                    st_of[pc] = (None, (imm(o[1]) & 0x3FFF0) + (imm(co[2]) & 0xC), so[1])
                    skip |= {cw.addr, defs[so[2]].addr, sh.addr}
        if m in ("stqd", "stqx") and rr[0] in defs and defs[rr[0]].mnemonic == "shufb":
            sh = defs[rr[0]]; so = [r(t) for t in ops(sh)]
            if len(so) == 4 and so[3] in defs and defs[so[3]].mnemonic in ("cwd", "cwx") and so[2] in defs and defs[so[2]].mnemonic in ("lqd", "lqx"):
                if m == "stqd":
                    mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", o[1])
                    st_of[pc] = (int(mm.group(2)), int(mm.group(1), 0), so[1]) if mm else None
                else:
                    st_of[pc] = (rr[1], ("x", rr[2]), so[1])
                if st_of[pc]:
                    skip |= {defs[so[3]].addr, defs[so[2]].addr, sh.addr}
        if rr and rr[0] is not None and m not in ("stqd", "stqx", "wrch") and m not in BR:
            defs[rr[0]] = i
        if m in ("brsl", "brasl", "bisl"):
            defs = {}

    # an lqd whose register is read only by the LD32 it feeds (before being redefined) is folded into it
    readers = {}
    for k_, pc in enumerate(code):
        i = by[pc]; o_ = ops(i)
        rr_ = [r(t) for t in o_]
        srcs = rr_[1:] if (rr_ and by[pc].mnemonic not in ("stqd", "stqx", "wrch") and by[pc].mnemonic not in BR) else rr_
        for x in srcs:
            if x is not None:
                readers.setdefault(x, []).append(pc)
    for pc, lpc in fed_by.items():
        q = r(ops(by[lpc])[0])
        later = [x for x in readers.get(q, []) if x > lpc]
        nxt_def = next((x for x in code if x > lpc and by[x].mnemonic not in ("stqd", "stqx", "wrch") and
                        ops(by[x]) and r(ops(by[x])[0]) == q), None)
        uses = [x for x in later if nxt_def is None or x <= nxt_def]
        if uses == [pc]:
            skip.add(lpc)

    # forward symbolic values (root, offset): names for pointers and fields
    import collections as _c
    CALLS_ = {"brsl", "brasl"}
    NORES_ = {"stqd", "stqx", "stqa", "stqr", "wrch", "br", "bra", "brz", "brnz", "brhz", "brhnz", "bi", "biz",
              "binz", "bihz", "bihnz", "hbr", "hbra", "hbrr", "stop", "stopd", "lnop", "nop", "sync", "dsync"}
    entry = {3: (("obj",), 0), 1: (("sp",), 0), 4: (("parent",), 0)}
    for r_ in range(80, 128):
        entry[r_] = (("in", r_), 0)
    succ = {}
    for pc in code:
        i = by[pc]; m_, o_ = i.mnemonic, ops(i)
        nx = []
        if m_ in BR:
            t_ = imm(o_[-1])
            if t_ in seen: nx.append(t_)
            if m_ not in ("br", "bra") and pc + 4 in seen: nx.append(pc + 4)
        elif m_ in ("bi", "stop", "stopd"):
            pass
        elif pc + 4 in seen:
            nx.append(pc + 4)
        succ[pc] = nx
    sin = {start: dict(entry)}
    def meet(a_, b_):
        if a_ is None: return dict(b_)
        return {k: a_[k] for k in a_ if k in b_ and a_[k] == b_[k]}
    for _it in range(40):
        ch = False
        for pc in code:
            st = dict(sin.get(pc, {}))
            i = by[pc]; m_, o_ = i.mnemonic, ops(i)
            rr_ = [r(t) for t in o_]
            dst = rr_[0] if rr_ and rr_[0] is not None and m_ not in NORES_ else None
            nv = None
            if m_ in ("il", "ila") and len(o_) == 2 and imm(o_[1]) is not None:
                v = imm(o_[1]); v = v - 0x10000 if m_ == "il" and v & 0x8000 else v
                nv = (("const",), v & 0xFFFFFFFF)
            elif m_ == "ilhu" and imm(o_[1]) is not None:
                nv = (("const",), (imm(o_[1]) & 0xFFFF) << 16)
            elif m_ == "iohl" and dst in st and st[dst][0] == ("const",):
                nv = (("const",), st[dst][1] | (imm(o_[1]) & 0xFFFF))
            elif m_ == "ai" and rr_[1] in st and st[rr_[1]][0] not in (("quad",),) and imm(o_[2]) is not None:
                nv = (st[rr_[1]][0], (st[rr_[1]][1] + imm(o_[2])) & 0xFFFFFFFF)
            elif m_ in ("ori", "shlqbyi") and len(o_) == 3 and imm(o_[2]) == 0 and rr_[1] in st:
                nv = st[rr_[1]]
            elif m_ == "a" and len(rr_) == 3:
                va, vb = st.get(rr_[1]), st.get(rr_[2])
                if va and vb and va[0] == ("const",): nv = (vb[0], (vb[1] + va[1]) & 0xFFFFFFFF)
                elif va and vb and vb[0] == ("const",): nv = (va[0], (va[1] + vb[1]) & 0xFFFFFFFF)
            elif m_ in ("lqd", "lqx"):
                a_ = None
                if m_ == "lqd":
                    mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", o_[1])
                    if mm and int(mm.group(2)) in st and st[int(mm.group(2))][0] != ("quad",):
                        b_ = st[int(mm.group(2))]; a_ = (b_[0], (b_[1] + int(mm.group(1), 0)) & 0xFFFFFFFF)
                else:
                    va, vb = st.get(rr_[1]), st.get(rr_[2])
                    if va and vb and vb[0] == ("const",): a_ = (va[0], (va[1] + vb[1]) & 0xFFFFFFFF)
                    elif va and vb and va[0] == ("const",): a_ = (vb[0], (vb[1] + va[1]) & 0xFFFFFFFF)
                nv = (("quad",), a_) if a_ else None
            elif m_ == "rotqby" and len(rr_) == 3:
                q_, sh_ = st.get(rr_[1]), st.get(rr_[2])
                # the word rotqby brings to the preferred slot: quad base + the shift's low 4 bits
                if q_ and q_[0] == ("quad",) and q_[1] and sh_ and sh_[0] == q_[1][0] and len(str(q_[1][0])) < 200:
                    nv = (("ld", q_[1][0], ((q_[1][1] & ~15) + (sh_[1] & 15)) & 0xFFFFFFFF), 0)
            if m_ in CALLS_:
                for r_ in list(st):
                    if 2 <= r_ < 80: del st[r_]
                t_ = imm(o_[-1])
                if t_ is not None: st[3] = (("ret", t_), 0)
            if dst is not None:
                if nv is None: st.pop(dst, None)
                else: st[dst] = nv
            for n_ in succ.get(pc, []):
                old = sin.get(n_); new = meet(old, st)
                if new != old: sin[n_] = new; ch = True
        if not ch: break

    for pc in code:
        if pc in ld_of:
            continue
        i_ = by[pc]
        if i_.mnemonic != "rotqby":
            continue
        rr_ = [r(t) for t in ops(i_)]
        if len(rr_) != 3:
            continue
        lpc = None
        for x in reversed(code[:code.index(pc)]):
            o2 = ops(by[x]); r2 = [r(t) for t in o2]
            if r2 and r2[0] == rr_[1] and by[x].mnemonic not in ("stqd", "stqx", "stqa", "stqr", "wrch") and by[x].mnemonic not in BR:
                lpc = x; break
            if x in labels or by[x].mnemonic in ("brsl", "brasl", "bisl"):
                break
        if lpc is None or by[lpc].mnemonic != "lqd":
            continue
        mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", ops(by[lpc])[1])
        if not mm:
            continue
        b_, d_ = int(mm.group(2)), int(mm.group(1), 0)
        vb, vs = sin.get(lpc, {}).get(b_), sin.get(pc, {}).get(rr_[2])
        if vb and vs and vb[0] == vs[0] and vb[0] not in (("quad",),):
            qa = (vb[1] + d_) & 0xFFFFFFFF
            word = ((qa & ~15) + (vs[1] & 15)) & 0xFFFFFFFF
            # the same base register + the word's offset from it: printed as a field of the base
            ld_of[pc] = (b_, (word - vb[1]) & 0xFFFFFFFF if ((word - vb[1]) & 0xFFFFFFFF) < 0x80000000 else word - vb[1] - (1 << 32))
            fed_by[pc] = lpc
            readers_lpc = [x for x in code if x > lpc and rr_[1] in [r(t) for t in ops(by[x])[1:]]]
            if readers_lpc == [pc]:
                skip.add(lpc)

    def rname(root):
        if root == ("obj",): return "obj"
        if root == ("parent",): return "parent"
        if root == ("sp",): return "sp"
        if root[0] == "in": return {80: "st"}.get(root[1], f"r{root[1]}_in")
        if root[0] == "ret": return {0x5110: "slot"}.get(root[1], NAMES.get(root[1], f"fn_{root[1]:05X}") + "_ret")
        if root[0] == "ld": return f"{rname(root[1])}->f{root[2] & 0xFFFF:X}"
        if root[0] == "const": return "LS"
        return "?"

    def val_txt(pc, reg):
        """a register as a name when its value is known symbolically, else rN"""
        v = sin.get(pc, {}).get(reg)
        if not v: return f"r{reg}"
        root, off = v
        if root == ("const",): return f"0x{off:X}"
        if root == ("quad",): return f"r{reg}"
        if root[0] == "ld" and off == 0: return f"r{reg}"       # a value read from memory: the register
        base = rname(root)
        if off == 0:
            return base if root[0] in ("ld", "ret") or root in (("obj",), ("parent",), ("sp",)) or root[0] == "in" else base
        return f"&{base}->f{off & 0xFFFF:X}" if root[0] in ("ld", "ret", "in") or root in (("obj",), ("parent",)) else f"({base} + 0x{off:X})"

    def field_txt(pc, b, d):
        """the lvalue at register b + displacement d (or + register): st->f10, LS[0xBC90] ..."""
        if b is None:
            return f"LS32[0x{d:X}]"
        v = sin.get(pc, {}).get(b)
        if isinstance(d, tuple):
            vd = sin.get(pc, {}).get(d[1])
            if v and vd and vd[0] == ("const",) and v[0] not in (("quad",),):
                d = vd[1]
            elif vd and v and v[0] == ("const",) and vd[0] not in (("quad",),):
                v, d = vd, v[1]
            elif vd and vd[0] == ("const",):
                return f"*(u32*)(r{b} + 0x{vd[1]:X})"
            else:
                return f"*(u32*)(r{b} + r{d[1]})"
        if v and v[0] not in (("quad",),):
            root, off = v; off = (off + d) & 0xFFFFFFFF
            if root == ("const",): return f"LS32[0x{off:X}]"
            if off & 3:
                # a sub-word load: the SPU compiler rotates by (address - 3) for a byte, (address - 2) for a halfword
                return f"{rname(root)}->f{off & 0xFFFF:X} /* low byte = +0x{(off + 3) & 0xFFFF:X}, low half = +0x{(off + 2) & 0xFFFF:X} */"
            return f"{rname(root)}->f{off & 0xFFFF:X}"
        return f"*(u32*)(r{b}" + (f" + 0x{d:X}" if d else "") + ")"

    def cond_txt(pc, reg):
        """a tested register by its value: the call result or field it holds"""
        v = sin.get(pc, {}).get(reg)
        if v and v[1] == 0 and v[0][0] == "ret":
            return rname(v[0])
        # a field tested right after its load (no store in between): its name
        if v and v[1] == 0 and v[0][0] == "ld":
            k_ = code.index(pc)
            lpc = next((code[j] for j in range(k_ - 1, -1, -1) if code[j] in ld_of and r(ops(by[code[j]])[0]) == reg), None)
            if lpc is not None and not any(by[code[j]].mnemonic in ("stqd", "stqx", "stqa", "stqr", "brsl", "brasl")
                                           for j in range(code.index(lpc) + 1, k_)):
                return rname(v[0])
        return f"r{reg}"

    def callee_args(t, limit=400):
        """the highest argument register (r3..r10) read before written anywhere in the callee's reachable
        code (address order; over-approximates across paths, never under)"""
        seen_, work_ = set(), [t]
        while work_:
            p_ = work_.pop()
            while lo_t <= p_ < hi_t and p_ not in seen_ and len(seen_) < limit and p_ in by:
                seen_.add(p_); i_ = by[p_]; m_, o_ = i_.mnemonic, ops(i_)
                if m_ in BR:
                    tt = imm(o_[-1])
                    if tt is not None: work_.append(tt)
                    if m_ in ("br", "bra"): break
                if m_ in ("bi", "stop", "stopd"): break
                p_ += 4
        written_, read_ = set(), set()
        for p_ in sorted(seen_):
            i_ = by[p_]; m_, o_ = i_.mnemonic, ops(i_); rr_ = [r(x) for x in o_]
            srcs = rr_ if m_ in ("stqd", "stqx", "stqa", "stqr", "wrch") or m_ in BR or m_ in ("bi", "biz", "binz") else rr_[1:]
            for x in srcs:
                if x is not None and 3 <= x <= 10 and x not in written_:
                    read_.add(x)
            d_ = rr_[0] if rr_ and rr_[0] is not None and m_ not in ("stqd", "stqx", "stqa", "stqr", "wrch") and m_ not in BR else None
            if d_ is not None and m_ not in ("brsl", "brasl"):
                written_.add(d_)
        return max(read_) if read_ else 3

    def callee_args_first_block(t, limit=200):
        """the last argument register (r3..r10) the callee at t reads before writing it (straight-line scan
        of its first block chain, following only fall-through and unconditional branches)"""
        written_, read_ = set(), set()
        pc_, n_ = t, 0
        while n_ < limit and lo_t <= pc_ < hi_t and pc_ in by:
            i_ = by[pc_]; m_, o_ = i_.mnemonic, ops(i_); rr_ = [r(x) for x in o_]
            srcs = rr_ if m_ in ("stqd", "stqx", "stqa", "stqr", "wrch") or m_ in BR or m_ in ("bi", "biz", "binz") else rr_[1:]
            for x in srcs:
                if x is not None and 3 <= x <= 10 and x not in written_:
                    read_.add(x)
            d_ = rr_[0] if rr_ and rr_[0] is not None and m_ not in ("stqd", "stqx", "stqa", "stqr", "wrch") and m_ not in BR else None
            if d_ is not None:
                written_.add(d_)
            if m_ in ("bi", "stop", "brsl", "brasl", "bisl") or m_ in ("brz", "brnz", "brhz", "brhnz"):
                break
            if m_ in ("br", "bra"):
                pc_ = imm(o_[-1]) or 0; n_ += 1; continue
            pc_ += 4; n_ += 1
        return max(read_) if read_ else 3

    def addr_txt(b, d):
        if isinstance(d, tuple):
            return f"r{b} + r{d[1]}"
        return f"r{b}" + (f" + 0x{d:X}" if d > 0 else (f" - 0x{-d:X}" if d < 0 else ""))

    sym_known = lambda pc, reg: bool(sin.get(by[pc].addr + 4 if False else pc, {}).get(reg))
    def readers_of(pc, reg):
        out_ = []
        for x in code:
            if x <= pc: continue
            i_ = by[x]; o_ = ops(i_); rr_ = [r(t) for t in o_]
            m_ = i_.mnemonic
            srcs = rr_ if m_ in ("stqd", "stqx", "stqa", "stqr", "wrch") or m_ in BR or m_ in ("bi", "biz", "binz") else rr_[1:]
            if m_ in ("brsl", "brasl"): srcs = list(range(3, 11))
            if reg in srcs: out_.append(x)
            d_ = rr_[0] if rr_ and rr_[0] is not None and m_ not in ("stqd", "stqx", "stqa", "stqr", "wrch") and m_ not in BR else None
            if m_ in ("brsl", "brasl") and 2 <= reg < 80: break
            if d_ == reg: break
            if x in labels and x != pc: pass
        return out_
    folded = set(ld_of) | set(st_of) | skip
    drop, frame_ops = set(), set()
    for _ in range(3):
        for pc in code:
            if pc in drop or (pc in folded and pc not in ld_of): continue
            i_ = by[pc]; m_, o_ = i_.mnemonic, ops(i_); rr_ = [r(t) for t in o_]
            if m_ in ("stqd", "lqd") and len(o_) == 2 and o_[1].endswith("($r1)") and rr_ and rr_[0] is not None and (rr_[0] in (0, 1) or rr_[0] >= 80):
                drop.add(pc); frame_ops.add(pc); continue   # prologue / epilogue: callee-saved and link save/restore
            is_ld = pc in ld_of
            if not is_ld and (m_ not in ("il", "ila", "ilhu", "iohl", "ai", "a", "ori", "shlqbyi") or not rr_ or rr_[0] is None): continue
            nxt = code[code.index(pc) + 1] if code.index(pc) + 1 < len(code) else None
            if nxt is None or not sin.get(nxt, {}).get(rr_[0]): continue
            rd = readers_of(pc, rr_[0])
            call_ok = () if is_ld else ("brsl", "brasl")      # a loaded value passed to a call must be shown
            ok_readers = all(x in folded or x in drop or by[x].mnemonic in call_ok + ("lqd", "lqx", "rotqby", "cwd", "cwx",
                                                                                 "brz", "brnz", "biz", "binz") for x in rd)
            if ok_readers and all(not (by[x].mnemonic in ("ai", "a", "ori") and x not in drop) for x in rd):
                if not is_ld or all(by[x].mnemonic not in ("brsl", "brasl") or True for x in rd):
                    drop.add(pc)
    # quad copies: lqd q,(src) whose only reader is a following whole-quad store of q
    qsrc, qcopy_regs = {}, {}
    for pc in code:
        i_ = by[pc]; m_, o_ = i_.mnemonic, ops(i_); rr_ = [r(t) for t in o_]
        if m_ == "lqd" and len(o_) == 2 and pc not in skip and not o_[1].endswith("($r1)"):
            rd = readers_of(pc, rr_[0])
            if len(rd) == 1 and by[rd[0]].mnemonic in ("stqa", "stqr", "stqd", "stqx") and rd[0] not in st_of and \
               r(ops(by[rd[0]])[0]) == rr_[0]:
                mm = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", o_[1])
                qsrc[rr_[0]] = (pc, (lambda t_: t_[:t_.rfind("->f")] + "->q" + t_[t_.rfind("->f") + 3:] if "->f" in t_ else t_)(field_txt(pc, int(mm.group(2)), int(mm.group(1), 0))) if mm else "?")
                qcopy_regs[pc] = (rr_[0],)
    lines = [f"/* spu2c: method 0x{start:05X} -- first-pass decompilation (not exact C; see the header of spu2c.py) */",
             f"void method_{start:05X}(u32 r3 /* obj */, u32 r4 /* parent */)", "{"]
    vec = 0
    for pc in code:
        i = by[pc]; m, o = i.mnemonic, ops(i)
        rr = [r(t) for t in o]
        if pc in labels:
            lines.append(f"L_{pc:05X}:")
        c = f"0x{pc:05X}"
        if pc in skip or pc in drop:
            continue
        if pc in st_of and st_of[pc]:
            b, d, v = st_of[pc]
            lines.append(f"    {field_txt(pc, b, d)} = {val_txt(pc, v)};" .ljust(48) + f"/* {c} */"); continue
        if pc in ld_of:
            b, d = ld_of[pc]
            lines.append(f"    r{rr[0]} = {field_txt(pc, b, d)};".ljust(48) + f"/* {c} */"); continue
        s = None
        if m in ("nop", "lnop", "hbr", "hbra", "hbrr"):
            continue
        if m in ("lqd", "lqx") and pc in {by[x].addr for x in code if x in ld_of} :
            pass
        if m in ("stqa", "stqr", "stqd", "stqx") and pc not in st_of and rr and rr[0] in qsrc:
            spc, stxt = qsrc[rr[0]]
            dtxt = (f"LS[0x{imm(o[1]) & 0x3FFFF:X}]" if m in ("stqa", "stqr") else
                    field_txt(pc, *((lambda mm: (int(mm.group(2)), int(mm.group(1), 0)))(re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\(\$r(\d+)\)", o[1])))) if m == "stqd" else
                    f"*(r{rr[1]} + r{rr[2]})")
            lines.append(f"    COPY16({dtxt}, {stxt});".ljust(48) + f"/* {c} */"); continue
        if m == "lqd" and len(o) == 2 and rr[0] in qcopy_regs.get(pc, ()):
            continue
        if m == "shlqbyi" and len(o) == 3 and imm(o[2]) == 0:
            s = f"r{rr[0]} = r{rr[1]};"
        elif m in ("il", "ila") and len(o) == 2:
            v = imm(o[1]); s = f"r{rr[0]} = 0x{v & 0xFFFFFFFF:X};"
        elif m == "ilhu":
            s = f"r{rr[0]} = 0x{(imm(o[1]) & 0xFFFF) << 16:X};"
        elif m == "iohl":
            s = f"r{rr[0]} |= 0x{imm(o[1]) & 0xFFFF:X};"
        elif m in IMMOP and len(o) == 3 and imm(o[2]) is not None:
            v = imm(o[2])
            if m == "ori" and v == 0:
                s = f"r{rr[0]} = r{rr[1]};"
            elif m in ("ceqi", "cgti", "clgti"):
                s = f"r{rr[0]} = (r{rr[1]} {IMMOP[m]} {v}) ? ~0u : 0;" + ("  /* unsigned */" if m == "clgti" else "")
            elif m == "sfi":
                s = f"r{rr[0]} = {v} - r{rr[1]};"
            else:
                s = f"r{rr[0]} = r{rr[1]} {IMMOP[m]} {v};"
        elif m in BIN and len(rr) == 3:
            if m == "sf":
                s = f"r{rr[0]} = r{rr[2]} - r{rr[1]};"
            elif m in ("ceq", "cgt", "clgt"):
                s = f"r{rr[0]} = (r{rr[1]} {BIN[m]} r{rr[2]}) ? ~0u : 0;" + ("  /* unsigned */" if m == "clgt" else "")
            else:
                s = f"r{rr[0]} = r{rr[1]} {BIN[m]} r{rr[2]};"
        elif m in ("brz", "brnz", "brhz", "brhnz"):
            cv = cond_txt(pc, rr[0])
            s = f"if ({'!' if m in ('brz', 'brhz') else ''}{cv}) goto L_{imm(o[-1]):05X};"
        elif m in ("br", "bra"):
            s = f"goto L_{imm(o[-1]):05X};"
        elif m in ("brsl", "brasl"):
            t = imm(o[-1])
            n_args = callee_args(t)
            k0 = code.index(pc)
            prev = next((code[j] for j in range(k0 - 1, -1, -1) if by[code[j]].mnemonic in ("brsl", "brasl", "bisl")), None)
            written = set()
            for x in code[(code.index(prev) + 1 if prev is not None else 0):k0]:
                rx = [r(t) for t in ops(by[x])]
                if rx and rx[0] is not None and by[x].mnemonic not in ("stqd", "stqx", "wrch") and by[x].mnemonic not in BR:
                    written.add(rx[0])
            if prev is None:
                written |= {3, 4}             # the method's own arguments
            if n_args is None:
                n_args = max([k for k in range(3, 11) if k in written] or [3])
            args = [val_txt(pc, k) for k in range(3, n_args + 1)]
            nm_ = NAMES.get(t, f'fn_{t:05X}')
            ret_ = {0x5110: "slot"}.get(t, nm_ + "_ret")
            s = f"{ret_} = {nm_}({', '.join(a_.replace('0xBC90', 'pool') for a_ in args)});"
        elif m == "bi" and o and o[-1] == "$r0":
            s = f"return {val_txt(pc, 3)};"
        elif m in ("biz", "binz") and o and o[-1] == "$r0":
            s = f"if ({'!' if m == 'biz' else ''}{cond_txt(pc, rr[0])}) return {val_txt(pc, 3)};"
        elif m in ("bi", "bisl"):
            s = f"INDIRECT_{m.upper()}(r{rr[-1]});"
        elif m == "wrch":
            s = f"WRCH({o[0]}, r{rr[-1]});"
        elif m == "rdch":
            s = f"r{rr[0]} = RDCH({o[-1]});"
        elif m in ("stop", "stopd"):
            s = f"STOP({o[0] if o else ''});"
        else:
            vec += 1
            s = f"r{rr[0] if rr and rr[0] is not None else '?'} = VEC_{m.upper()}({', '.join(o[1:])});  /* VEC */"
        lines.append(f"    {s:<44}/* {c} */")
    lines.append("}")
    lines = structure(lines)
    if frame_ops:
        lines.insert(3, f"    /* {len(frame_ops)} save/restore(s) of the link and callee-saved registers on the stack left out */")
    lines.insert(1, f"/* {len(code)} instructions, {len(ld_of)} scalar loads, {len(st_of)} scalar stores, {vec} vector ops left */")
    txt = "\n".join(lines) + "\n"
    if a.out:
        open(a.out, "w").write(txt)
    else:
        sys.stdout.write(txt)


if __name__ == "__main__":
    main()
