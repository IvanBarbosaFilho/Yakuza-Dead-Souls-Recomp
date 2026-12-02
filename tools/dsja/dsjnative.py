#!/usr/bin/env python3
"""dsjnative.py (from gs_task/gsnative.py, 2026-12-01) -- the same generator for a RELOCATABLE raw job (dsja, image 161):
link values and return switches are code_base-relative; registers as C locals; registered for image 161.
Original doc:
gsnative.py -- generates the native gs_task region: the dispatcher, the method call, every method and every
helper they reach, as ONE C function (tools/gs_task/REWRITE_PLAN.md).

    gsnative.py <spu.elf> --dyn <gstrace out> --out <file.c> [--root 0x4F00] [--method-call 0x3C78]

Why one function: the methods use the dispatcher's callee-saved registers (r80 = the object) as implicit
inputs, so per-function C with ABI arguments would be wrong. Instead the region keeps the SPU's exact
semantics -- every instruction is translated by the lifter itself (spu_lifter.py _translate), registers
become C locals R0..R127 (loaded from ctx at entry, stored back at exit), the SPU stack in the local store is
written and read exactly as before -- and only the control transfers change:
  brsl t        -> R0 = link; goto L_t;                       (t inside the region)
  bi $r0        -> switch on R0: every return address of the region; the root's caller -> exit
  bi/bisl rX    -> switch on rX: the methods (dynamic trace) and every region label; else exit
  branches      -> if (cond) goto L_t;
Exit = store R0..R127 to ctx and return 1 (spu_native_entry: the root returns as its own bi $r0). An
instruction the region cannot run (a stop, a transfer outside it) aborts generation: the region must be closed.
"""
import argparse
import os
import re
import sys

HERE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gs_task")
TOOLS = os.path.join(HERE, "..", "..", "engine", "tools")
sys.path.insert(0, TOOLS)
import spu_lifter as L                         # noqa: E402
from spu_disasm import disassemble_spu          # noqa: E402
from find_spu_functions import parse_elf        # noqa: E402

BR = {"br", "bra", "brz", "brnz", "brhz", "brhnz"}
CALL = {"brsl", "brasl"}
IND = {"bi", "bisl", "biz", "binz", "bihz", "bihnz"}
SKIP = {"hbr", "hbra", "hbrr", "nop", "lnop"}


def ops(i):
    return [t.strip() for t in i.operands.split(",")] if i.operands else []


def reg(t):
    m = re.search(r"\$r(\d+)", t)
    return int(m.group(1)) if m else None


def imm(t):
    try:
        return int(t, 0)
    except ValueError:
        return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--dyn", default="", help="gstrace out dir (indirect.tsv: the methods); none = a leaf function")
    ap.add_argument("--no-register", action="store_true", help="no constructor: a function the HLE calls itself")
    ap.add_argument("--include", default="../dsja/spu_recomp.h")
    ap.add_argument("--hooks", default="", help="addr:cfunc,... : a call to addr becomes cfunc(ctx) (the "
                    "registers stay in ctx->gpr; the call returns to the next instruction)")
    ap.add_argument("--sites", default="", help="only indirect targets from these site functions (0x04F00,...)")
    ap.add_argument("--entries", default="", help="addr,... : extra roots; the function then takes "
                    "(ctx, entry) and starts at that entry")
    ap.add_argument("--out", required=True)
    ap.add_argument("--root", default="0x4F00")
    ap.add_argument("--method-call", default="0x3C78")
    ap.add_argument("--symbol", default="dsja_native_region")
    ap.add_argument("--regs", choices=["locals", "ctx"], default="ctx",
                    help="ctx: the SPU registers stay in ctx->gpr (no copy at entry/exit); locals: C locals")
    ap.add_argument("--trace", action="store_true", help="print every label reached (first calls; debugging)")
    a = ap.parse_args()
    root, mcall = int(a.root, 0), int(a.method_call, 0)
    hooks = {int(k, 0): v for k, v in (x.split(":") for x in a.hooks.split(",") if x)}
    entries = [int(x, 0) for x in a.entries.split(",") if x and x != "methods"]
    want_methods_as_entries = "methods" in a.entries.split(",")

    buf = open(a.elf, "rb").read()
    elf = parse_elf(buf)
    ph = next(p for p in elf["phs"] if p["type"] == 1 and p["flags"] & 1)
    insns = disassemble_spu(buf[ph["off"]:ph["off"] + ph["filesz"]], ph["vaddr"])
    by = {i.addr: i for i in insns}
    lo_t, hi_t = ph["vaddr"], ph["vaddr"] + ph["filesz"]

    # the methods: dispatcher call targets (the bi through the method table in 0x3C78)
    methods = set()
    for line in (open(os.path.join(a.dyn, "indirect.tsv")).read().splitlines()[1:] if a.dyn else []):
        s, d, _ = line.split("\t")
        if a.sites and s.split("+")[0] not in a.sites.split(","):
            continue
        b, _, o = d.partition("+")
        if b != "outside":
            methods.add(int(b, 16) + (int(o, 16) if o else 0))
    methods = sorted(methods)
    if want_methods_as_entries:
        entries = sorted(set(entries) | set(methods))

    # ---- the region: everything reachable from the root and the methods, entering calls
    region, work = set(), [root] + methods + entries
    labels = {root} | set(methods) | set(entries)
    ret_addrs = set()
    problems = []
    while work:
        pc = work.pop()
        while True:
            if not (lo_t <= pc < hi_t) or pc not in by:
                problems.append(f"transfer outside the image to 0x{pc:X}"); break
            if pc in region:
                break
            region.add(pc)
            i = by[pc]; m, o = i.mnemonic, ops(i)
            if m in CALL:
                t = imm(o[-1])
                if t is None:
                    problems.append(f"0x{pc:X}: call to a non-constant"); break
                if t in hooks:                       # a native function instead: not part of the region
                    labels.add(pc + 4); pc += 4; continue
                labels.add(t); work.append(t); ret_addrs.add(pc + 4); labels.add(pc + 4)
                pc += 4; continue
            if m in BR:
                t = imm(o[-1])
                labels.add(t); work.append(t)
                if m in ("br", "bra"):
                    break
                labels.add(pc + 4); pc += 4; continue
            if m in ("bi", "iret"):
                break
            if m in ("biz", "binz", "bihz", "bihnz"):
                labels.add(pc + 4); pc += 4; continue
            if m == "bisl":
                ret_addrs.add(pc + 4); labels.add(pc + 4); pc += 4; continue
            if m in ("stop", "stopd"):
                break                                   # the task's abort: leaves the region (see below)
            pc += 4
    if problems:
        sys.exit("region not closed:\n  " + "\n  ".join(problems[:20]))
    code = sorted(region)

    # ---- the lifter, for the instruction semantics
    lf = L.SPULifter(prefix="dsjn_", reg_locals=False, reloc=True)
    func = L.LiftedFunction(name="gsn", start_addr=root)
    G = re.compile(r"ctx->gpr\[(\d+)\]")

    def body(i):
        txt = lf._translate(i, func)
        if txt is None:
            sys.exit(f"0x{i.addr:X}: the lifter has no translation for {i}")
        bad = re.search(r"SPU_DIRECT|SPU_RET|SPU_TAILCALL|spu_func_|spu_indirect_branch|spu_drain_call|spu_link|return\b", txt)
        if bad:
            sys.exit(f"0x{i.addr:X}: unexpected control code from the lifter: {txt}")
        return G.sub(lambda mm: f"R{mm.group(1)}", txt)

    def go(t, why=""):
        return f"goto L_{t:05X};" if t in region else f"/* {why} 0x{t:X} outside */ goto EXIT;"

    def ind_switch(r_, kind):
        # an indirect transfer: to a known label, else leave the region with ctx->pc = target
        # a return goes to a return point (an instruction after a call); an indirect call to a method
        cases = sorted(ret_addrs if kind == "ret" else set(methods))
        out = [f"{{ const uint32_t _t = (R{r_}._u32[0] - ctx->code_base) & 0x3FFFCu; "
               + ("if (_t == entry_link) { exit_pc = _t; goto EXIT; } " if kind == "ret" else "")
               + "switch (_t) {"]
        for c in cases:
            if c in region:
                out.append(f" case 0x{c:X}u: goto L_{c:05X};")
        out.append(f" default: exit_pc = _t; goto EXIT; }} }}")
        return "".join(out)

    out = [f"/* GENERATED by tools/dsja/dsjnative.py -- do not edit. The dsja region from 0x{root:X}: "
           f"{len(code)} instructions, {len(methods)} methods, {len(ret_addrs)} return points. */",
           f'#include "{a.include}"' if a.include else "", '#include "spu_helpers.h"', "",
           *[f"void {h}(spu_context* ctx);" for h in sorted(set(hooks.values()))],
           f"int {a.symbol}(spu_context* ctx{', uint32_t entry' if entries else ''})", "{"]
    if a.regs == "locals":
        out.append("    u128 " + ", ".join(f"R{k}" for k in range(128)) + ";")
        out += [f"    R{k} = ctx->gpr[{k}];" for k in range(128)]
    else:
        out += [f"#define R{k} (ctx->gpr[{k}])" for k in range(128)]
    out.append("    uint32_t exit_pc = 0; const uint32_t entry_link = (R0._u32[0] - ctx->code_base) & 0x3FFFCu;")
    if a.trace:
        out.append('    static int calls_; const int gsn_tr = calls_++ < 3; if (gsn_tr) fprintf(stderr, "\\n[gs-native] call %d:", calls_);')
    if entries:
        out.append("    switch (entry) {" + "".join(f" case 0x{e:X}u: goto L_{e:05X};" for e in [root] + entries) + " default: return 0; }")
    out.append(f"    goto L_{root:05X};")
    for pc in code:
        i = by[pc]; m, o = i.mnemonic, ops(i)
        if pc in labels:
            out.append(f"L_{pc:05X}:")
            if a.trace:
                out.append(f'    if (gsn_tr) fprintf(stderr, " %05X", 0x{pc:X});')
        if m in SKIP:
            continue
        if m in ("stop", "stopd"):
            out.append(f"    exit_pc = 0x{pc:X}u; goto EXIT;   /* 0x{pc:X} {m}: the task stops here */")
            continue
        if m in CALL:
            t = imm(o[-1])
            if t in hooks:
                out.append(f"    R0 = spu_link((ctx->code_base + 0x{pc + 4:X}u) & 0x3FFFCu); {hooks[t]}(ctx);   /* 0x{pc:X} brsl 0x{t:X}: native */")
                continue
            out.append(f"    R0 = spu_link((ctx->code_base + 0x{pc + 4:X}u) & 0x3FFFCu); {go(t, 'call')}   /* 0x{pc:X} brsl 0x{t:X} */")
            continue
        if m in BR:
            t = imm(o[-1]); rt = reg(o[0]) if m not in ("br", "bra") else None
            cond = {"br": None, "bra": None, "brz": f"R{rt}._u32[0] == 0", "brnz": f"R{rt}._u32[0] != 0",
                    "brhz": f"(R{rt}._u32[0] & 0xFFFFu) == 0", "brhnz": f"(R{rt}._u32[0] & 0xFFFFu) != 0"}[m]
            out.append(f"    {'if (' + cond + ') ' if cond else ''}{go(t, 'branch')}   /* 0x{pc:X} */")
            continue
        if m == "bi":
            r_ = reg(o[-1])
            out.append(f"    {ind_switch(r_, 'ret' if r_ == 0 else 'ind')}   /* 0x{pc:X} bi $r{r_} */")
            continue
        if m in ("biz", "binz", "bihz", "bihnz"):
            rt, r_ = reg(o[0]), reg(o[-1])
            cond = {"biz": f"R{rt}._u32[0] == 0", "binz": f"R{rt}._u32[0] != 0",
                    "bihz": f"(R{rt}._u32[0] & 0xFFFFu) == 0", "bihnz": f"(R{rt}._u32[0] & 0xFFFFu) != 0"}[m]
            out.append(f"    if ({cond}) {ind_switch(r_, 'ret' if r_ == 0 else 'ind')}   /* 0x{pc:X} {m} */")
            continue
        if m == "bisl":
            rt, r_ = reg(o[0]), reg(o[-1])
            out.append(f"    {{ const u128 _tg = R{r_}; R{rt} = spu_link((ctx->code_base + 0x{pc + 4:X}u) & 0x3FFFCu); R{r_} = _tg; }} "
                       f"{ind_switch(r_, 'ind')}   /* 0x{pc:X} bisl */")
            continue
        out.append(f"    {body(i)}   /* 0x{pc:X} {m} */")
    out.append("EXIT:")
    if a.regs == "locals":
        out += [f"    ctx->gpr[{k}] = R{k};" for k in range(128)]
    out.append("    if (exit_pc != entry_link) {   /* left anywhere but back to the root's caller: the region is not closed */")
    out.append("        static int n_; if (n_++ < 8) fprintf(stderr, \"[dsja-native] region left at 0x%05X (entry link 0x%05X)\\n\", exit_pc, entry_link);")
    out.append("    }")
    out.append("    return 1;")
    out.append("}")
    if a.regs == "ctx":
        out += [f"#undef R{k}" for k in range(128)]
    out.append("")
    if a.no_register:
        open(a.out, "w").write("\n".join(out) + "\n")
        print(f"leaf from 0x{root:X}: {len(code)} instructions, {len(labels)} labels -> {a.out}")
        return
    out.append("int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));")
    out.append("int spu_jobrec_fn_call(spu_context* ctx, int img, uint32_t addr);")
    out.append("static int gsn_rec = 0;   /* DS_GS_REC=1: record whole calls of the region's root (PS3_JOBREC + PS3_JOBREC_FN=4:<root>) */")
    out.append("static int gsn_entry(spu_context* ctx)")
    out.append("{")
    out.append(f"    if (gsn_rec) return 0;   /* 1 = it ran the call wrapped and recorded */")
    out.append(f"    return {a.symbol}(ctx);")
    out.append("}")
    out.append("__attribute__((constructor)) static void gsn_register(void)")
    out.append("{")
    out.append('    const char* r = 0; (void)r;')
    out.append('    const char* e = getenv("DS_DSJA_NATIVE"); if (e && *e == \'0\') return;')
    out.append(f"    spu_native_register(161, 0x{root:X}, gsn_entry);")
    out.append("}")
    open(a.out, "w").write("\n".join(out) + "\n")
    print(f"region from 0x{root:X}: {len(code)} instructions, {len(labels)} labels, {len(methods)} methods, "
          f"{len(ret_addrs)} return points -> {a.out}")


if __name__ == "__main__":
    main()
