#!/usr/bin/env python3
"""spujob2c.py -- an SPU job binary as ONE native C function (the zero-emulation port of SPU jobs).

    spujob2c.py <job.elf> --out <file.c> --symbol <name> [--root 0x0]

Everything reachable from the job's entry (its runtime included) becomes one closed C function
    int <name>(spu_context* ctx, uint8_t* vm)
with the exact semantics of every instruction (the lifter's own translations, engine/tools/spu_lifter.py),
registers as C locals, and the job's local store as a plain array (ctx->ls) -- spu_context is only the
container of that array and of the code base; no SPU, no MFC, no SPURS run it. What changes is the I/O:
  wrch MFC_LSA/EAH/EAL/Size/TagID   -> locals
  wrch MFC_Cmd                      -> nj_mfc(): the transfer done at once, local store <-> guest memory
                                       (GET/PUT and their list forms, GETLLAR/PUTLLC/PUTLLUC)
  rdch MFC_RdTagStat / RdAtomicStat -> the tag mask (everything is complete) / the last atomic's status
  wrch SPU_WrOutMbox / WrOutIntrMbox -> nj_out() (the host delivers the event)
  wrch MFC_WrTagMask/WrTagUpdate, SPU_WrDec, SPU_WrEventMask/Ack, MFC_WrListStallAck -> no effect needed
  rdch SPU_RdDec                    -> a free-running count down
  bi / bisl through a register      -> a switch over every label of the job (jump tables, function pointers)
  stop                              -> return its code (0x10000 | code); the job's normal end = return 0
Any other channel stops generation: nothing is guessed.
The output is derived from the game binary: write it OUTSIDE the repository."""
import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(HERE, "..", "..", "engine", "tools")
sys.path.insert(0, TOOLS)
import spu_lifter as L                         # noqa: E402
from spu_disasm import disassemble_spu          # noqa: E402
from find_spu_functions import parse_elf        # noqa: E402

BR = {"br", "bra", "brz", "brnz", "brhz", "brhnz"}
CALL = {"brsl", "brasl"}
SKIP = {"hbr", "hbra", "hbrr", "nop", "lnop", "sync", "dsync"}
CH = {"SPU_RdEventStat": 0, "SPU_WrEventMask": 1, "SPU_WrEventAck": 2, "SPU_RdSigNotify1": 3, "SPU_RdSigNotify2": 4,
      "SPU_WrDec": 7, "SPU_RdDec": 8, "SPU_RdEventMask": 11, "MFC_RdTagMask": 12, "SPU_RdMachStat": 13,
      "SPU_WrSRR0": 14, "SPU_RdSRR0": 15, "MFC_LSA": 16, "MFC_EAH": 17, "MFC_EAL": 18, "MFC_Size": 19,
      "MFC_TagID": 20, "MFC_Cmd": 21, "MFC_WrTagMask": 22, "MFC_WrTagUpdate": 23, "MFC_RdTagStat": 24,
      "MFC_RdListStallStat": 25, "MFC_WrListStallAck": 26, "MFC_RdAtomicStat": 27, "SPU_WrOutMbox": 28,
      "SPU_RdInMbox": 29, "SPU_WrOutIntrMbox": 30}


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


def chan(t):
    t = t.strip()
    if t in CH:
        return CH[t]
    m = re.match(r"\$?ch(\d+)$", t)
    if m:
        return int(m.group(1))
    v = imm(t)
    if v is not None:
        return v
    sys.exit(f"unknown channel operand {t!r}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("--out", required=True)
    ap.add_argument("--symbol", required=True)
    ap.add_argument("--root", default="0x0")
    ap.add_argument("--io-prefix", default="nj_", help="names of the host I/O functions: <p>mfc <p>out <p>in <p>svc")
    ap.add_argument("--entry-param", action="store_true",
                    help="the function takes (ctx, vm, entry): it starts at `entry` (any label, e.g. a return point) "
                         "with the registers as they are in ctx; 0 = the root")
    ap.add_argument("--native-entries", default="",
                    help="addr,... : at these function entries the engine's registered natives are offered first "
                         "(spu_native_entry): the registers go to ctx, and if it ran, the function returns as from bi $r0")
    ap.add_argument("--regs", choices=["locals", "mem"], default="locals",
                    help="locals: 128 C locals (the compiler allocates them); mem: the register file in a frame struct")
    ap.add_argument("--svc-below", default="0",
                    help="hex: an indirect transfer to an absolute address below this (the SPURS kernel of a task) is a "
                         "kernel service: <p>svc(ctx, vm, r3) answers it (its result in r3) and the task goes on at r0")
    a = ap.parse_args()
    P = a.io_prefix
    native_entries = {int(x, 0) for x in a.native_entries.split(",") if x}
    svc_below = int(a.svc_below, 16) if a.svc_below else 0
    root = int(a.root, 0)

    buf = open(a.elf, "rb").read()
    elf = parse_elf(buf)
    ph = next(p for p in elf["phs"] if p["type"] == 1 and p["flags"] & 1)
    insns = disassemble_spu(buf[ph["off"]:ph["off"] + ph["filesz"]], ph["vaddr"])
    by = {i.addr: i for i in insns}
    lo_t, hi_t = ph["vaddr"], ph["vaddr"] + ph["filesz"]

    # ---- the job: everything reachable from the entry, entering calls; indirect targets are not known
    # statically, so every function start (brsl targets) and every instruction after a call or an indirect
    # branch is a label, and the indirect switch covers all labels
    region, work, labels, problems = set(), [root], {root}, []
    # code pointers in the data (jump tables, function pointer tables): any word that is a plausible
    # instruction address inside the image and starts a valid instruction is a candidate root
    data_roots = set()
    for off in range(0, ph["filesz"] - 3, 4):
        w = int.from_bytes(buf[ph["off"] + off: ph["off"] + off + 4], "big")
        if lo_t < w < hi_t and w % 4 == 0 and w in by:
            data_roots.add(w)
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
                labels.add(t); work.append(t); labels.add(pc + 4); pc += 4; continue
            if m in BR:
                t = imm(o[-1]); labels.add(t); work.append(t)
                if m in ("br", "bra"):
                    break
                labels.add(pc + 4); pc += 4; continue
            if m in ("bi", "iret"):
                break
            if m in ("biz", "binz", "bihz", "bihnz", "bisl", "bisled"):
                labels.add(pc + 4); pc += 4; continue
            if m in ("stop", "stopd", "heq", "heqi", "hgt", "hgti", "hlgt", "hlgti"):
                labels.add(pc + 4) if m not in ("stop", "stopd") else None
                if m in ("stop", "stopd"):
                    break
            pc += 4
    # jump-table targets: words in the image pointing at code inside the region's functions are added
    # lazily: a relative jump table holds offsets, not addresses, so the indirect switch simply covers every
    # instruction that is a label OR the start of a basic block (all labels) -- plus the data roots that are
    # already region code
    if problems:
        sys.exit("job not closed:\n  " + "\n  ".join(problems[:20]))
    # the code reached only through jump tables (relative offsets in the data, so not found above): the whole
    # text up to the last reachable instruction is the region (a linear sweep), and every instruction that
    # follows an unconditional transfer starts a block an indirect branch may target
    text_end = max(region) + 4
    for pc in range(lo_t, text_end, 4):
        if pc in by and pc not in region:
            region.add(pc)
    prev_uncond = True
    for pc in range(lo_t, text_end, 4):
        if pc not in by: prev_uncond = True; continue
        if prev_uncond: labels.add(pc)
        m = by[pc].mnemonic
        prev_uncond = m in ("br", "bra", "bi", "stop", "stopd")
        if m in CALL:
            labels.add(imm(ops(by[pc])[-1]))
        if m in BR:
            labels.add(imm(ops(by[pc])[-1])); labels.add(pc + 4)
        if m in ("bisl", "bisled", "biz", "binz", "bihz", "bihnz", "brsl", "brasl"):
            labels.add(pc + 4)
    labels |= {r for r in data_roots if r in region}
    labels |= {e for e in native_entries if e in region}
    # computed jumps into straight-line code (an unrolled loop entered part way, Duff's device): `brsl rX, <next>`
    # takes the code's own address, a few adds later `bi rX` jumps into the run of instructions after it; every
    # instruction of that run is a target
    for pc in range(lo_t, text_end, 4):
        i = by.get(pc)
        if not i or i.mnemonic != "brsl": continue
        o = ops(i)
        if imm(o[-1]) != pc + 4: continue
        rx = reg(o[0])
        for q in range(pc + 4, min(pc + 4 + 64, text_end), 4):
            j = by.get(q)
            if j and j.mnemonic == "bi" and reg(ops(j)[-1]) == rx:
                r = q + 4
                while r < text_end and r in by and by[r].mnemonic not in BR | CALL | {"bi", "bisl", "biz", "binz", "stop"}:
                    labels.add(r); r += 4
                labels.add(r)
                break
    code = sorted(region)

    lf = L.SPULifter(prefix="nj_", reg_locals=False, reloc=True)
    func = L.LiftedFunction(name="nj", start_addr=root)
    G = re.compile(r"ctx->gpr\[(\d+)\]")

    def body(i):
        txt = lf._translate(i, func)
        if txt is None:
            sys.exit(f"0x{i.addr:X}: the lifter has no translation for {i}")
        bad = re.search(r"SPU_DIRECT|SPU_RET|SPU_TAILCALL|spu_func_|spu_indirect_branch|spu_drain_call|spu_wrch|spu_rdch|spu_rchcnt|return\b", txt)
        if bad:
            sys.exit(f"0x{i.addr:X}: unexpected code from the lifter: {txt}")
        return G.sub(lambda mm: f"R{mm.group(1)}", txt)

    def go(t):
        return f"goto L_{t:05X};" if t in region else f"{{ nj_stop = 0x2000000u | 0x{t:X}u; goto EXIT; }}"

    all_targets = sorted(x for x in labels if x in region)

    def ind(r_, pc=0):
        # an indirect transfer (a return, a jump table, a function pointer): a code-base relative address;
        # the job's own return to its caller (the entry link) ends the job
        return (f"{{ const uint32_t _t = (R{r_}._u32[0] - ctx->code_base) & 0x3FFFCu; "
                f"if (_t == entry_link) goto EXIT; nj_t = _t; nj_from = 0x{pc:X}u; goto IND; }}")

    out = [f"/* GENERATED by tools/portmap/spujob2c.py from {os.path.basename(a.elf)} -- derived from the game: "
           f"keep out of the repository. {len(code)} instructions, {len(all_targets)} labels. */",
           '#include <stdint.h>', '#include <stdio.h>', '#include "spu_helpers.h"', "",
           f"uint32_t {P}mfc(spu_context* ctx, uint8_t* vm, uint32_t cmd, uint32_t lsa, uint32_t eah, uint32_t eal, uint32_t size, uint32_t tag);",
           f"void {P}out(spu_context* ctx, uint8_t* vm, uint32_t ch, uint32_t v);",
           f"uint32_t {P}in(spu_context* ctx, uint8_t* vm, uint32_t ch);",
           *([f"uint32_t {P}svc(spu_context* ctx, uint8_t* vm, uint32_t r3);"] if svc_below else []),
           *(["int spu_native_entry(spu_context* ctx, uint32_t addr);"] if native_entries else []),
           f"int {a.symbol}(spu_context* ctx, uint8_t* vm{', uint32_t entry' if a.entry_param else ''})", "{",
          ]
    if a.regs == "locals":
        out.append("    u128 " + ", ".join(f"R{k}" for k in range(128)) + ";")
        out += [f"    R{k} = ctx->gpr[{k}];" for k in range(128)]
    else:   # the register file in memory, as the classic lift keeps it (ctx->gpr): no 128 values live across every label
        out += [f"#define R{k} (rf[{k}])" for k in range(128)]
        out.append("    u128* const rf = ctx->gpr;")
    out.append("    uint32_t mfc_lsa = 0, mfc_eah = 0, mfc_eal = 0, mfc_size = 0, mfc_tag = 0, mfc_mask = 0, atom = 0, dec = 0xFFFFFFFFu;")
    if a.entry_param:   # started part way (a return point): no return ends it -- only the kernel's exit does
        out.append("    uint32_t nj_stop = 0, nj_t = 0, nj_from = 0; const uint32_t entry_link = entry ? 0xFFFFFFFFu : (R0._u32[0] - ctx->code_base) & 0x3FFFCu;")
    else:
        out.append("    uint32_t nj_stop = 0, nj_t = 0, nj_from = 0; const uint32_t entry_link = (R0._u32[0] - ctx->code_base) & 0x3FFFCu;")
    out.append("    (void)mfc_mask; (void)nj_t; (void)nj_from;")
    if a.entry_param:
        out.append(f"    if (entry) {{ nj_t = (entry - ctx->code_base) & 0x3FFFCu; nj_from = 0; goto IND; }}")
    out.append(f"    goto L_{root:05X};")
    for pc in code:
        i = by[pc]; m, o = i.mnemonic, ops(i)
        if pc in labels:
            out.append(f"L_{pc:05X}:")
        if pc in native_entries:
            sp = " ".join(f"ctx->gpr[{k}] = R{k};" for k in range(128)) if a.regs == "locals" else ""
            ld = " ".join(f"R{k} = ctx->gpr[{k}];" for k in range(128)) if a.regs == "locals" else ""
            out.append(f"    {{ {sp} if (spu_native_entry(ctx, 0x{pc:X}u)) {{ {ld} {ind(0, pc)} }} }}   /* 0x{pc:X}: the registered native */")
        if m in SKIP:
            continue
        tag = f"/* 0x{pc:X} {m} */"
        if m in ("stop", "stopd"):
            code_ = imm(o[0]) if o else 0
            out.append(f"    {{ nj_stop = 0x10000u | 0x{(code_ or 0) & 0x3FFF:X}u; goto EXIT; }}   {tag}"); continue
        if m == "wrch":
            c, r_ = chan(o[0]), reg(o[1]); v = f"R{r_}._u32[0]"
            if c == 16: out.append(f"    mfc_lsa = {v};   {tag}")
            elif c == 17: out.append(f"    mfc_eah = {v};   {tag}")
            elif c == 18: out.append(f"    mfc_eal = {v};   {tag}")
            elif c == 19: out.append(f"    mfc_size = {v};   {tag}")
            elif c == 20: out.append(f"    mfc_tag = {v} & 31u;   {tag}")
            elif c == 21: out.append(f"    atom = {P}mfc(ctx, vm, {v} & 0xFFFFu, mfc_lsa, mfc_eah, mfc_eal, mfc_size, mfc_tag);   {tag}")
            elif c == 22: out.append(f"    mfc_mask = {v};   {tag}")
            elif c in (23, 26, 1, 2, 14): out.append(f"    /* no effect needed */   {tag}")
            elif c == 7: out.append(f"    dec = {v};   {tag}")
            elif c in (28, 30): out.append(f"    {P}out(ctx, vm, {c}u, {v});   {tag}")
            else: sys.exit(f"0x{pc:X}: wrch to channel {c} not handled")
            continue
        if m == "rdch":
            r_, c = reg(o[0]), chan(o[1])
            if c == 24: val = "mfc_mask"
            elif c == 27: val = "atom"
            elif c == 8: val = "(dec -= 1000u)"
            elif c == 12: val = "mfc_mask"
            elif c == 0: val = "0u"
            elif c in (29, 3, 4): val = f"{P}in(ctx, vm, {c}u)"
            else: sys.exit(f"0x{pc:X}: rdch from channel {c} not handled")
            out.append(f"    R{r_} = spu_pref_u32({val});   {tag}"); continue
        if m == "rchcnt":
            r_, c = reg(o[0]), chan(o[1])
            out.append(f"    R{r_} = spu_pref_u32(1u);   {tag}"); continue
        if m in CALL:
            t = imm(o[-1])
            lr = reg(o[0]) if len(o) > 1 and reg(o[0]) is not None else 0   # brsl rt, target: the link goes to rt (not always $r0)
            out.append(f"    R{lr} = spu_link((ctx->code_base + 0x{pc + 4:X}u) & 0x3FFFCu); {go(t)}   {tag}"); continue
        if m in BR:
            t = imm(o[-1]); rt = reg(o[0]) if m not in ("br", "bra") else None
            cond = {"br": None, "bra": None, "brz": f"R{rt}._u32[0] == 0", "brnz": f"R{rt}._u32[0] != 0",
                    "brhz": f"(R{rt}._u32[0] & 0xFFFFu) == 0", "brhnz": f"(R{rt}._u32[0] & 0xFFFFu) != 0"}[m]
            out.append(f"    {'if (' + cond + ') ' if cond else ''}{go(t)}   {tag}"); continue
        if m == "bi":
            out.append(f"    {ind(reg(o[-1]), pc)}   {tag}"); continue
        if m in ("biz", "binz", "bihz", "bihnz"):
            rt, r_ = reg(o[0]), reg(o[-1])
            cond = {"biz": f"R{rt}._u32[0] == 0", "binz": f"R{rt}._u32[0] != 0",
                    "bihz": f"(R{rt}._u32[0] & 0xFFFFu) == 0", "bihnz": f"(R{rt}._u32[0] & 0xFFFFu) != 0"}[m]
            out.append(f"    if ({cond}) {ind(r_, pc)}   {tag}"); continue
        if m in ("bisl", "bisled"):
            rt, r_ = reg(o[0]), reg(o[-1])
            out.append(f"    {{ const u128 _tg = R{r_}; R{rt} = spu_link((ctx->code_base + 0x{pc + 4:X}u) & 0x3FFFCu); R{r_} = _tg; }} {ind(r_, pc)}   {tag}")
            continue
        if m in ("heq", "heqi", "hgt", "hgti", "hlgt", "hlgti"):   # the job assertions: a halt is an error end
            ra = reg(o[-2])   # the disassembler shows (rt, ra, rb/imm); rt is unused
            rb = f"R{reg(o[-1])}._u32[0]" if m in ("heq", "hgt", "hlgt") else f"(uint32_t)(int32_t)({imm(o[-1])})"
            cond = {"heq": "==", "heqi": "==", "hgt": ">", "hgti": ">", "hlgt": ">", "hlgti": ">"}[m]
            if m in ("hlgt", "hlgti"):
                c_ = f"R{ra}._u32[0] {cond} {rb}"
            else:
                c_ = f"(int32_t)R{ra}._u32[0] {cond} (int32_t){rb}"
            out.append(f"    if ({c_}) {{ nj_stop = 0x4000000u | 0x{pc:X}u; goto EXIT; }}   {tag}"); continue
        if m in ("iret",):
            sys.exit(f"0x{pc:X}: iret in a job")
        out.append(f"    {body(i)}   {tag}")
    out.append("IND:")
    out.append("    switch (nj_t) {" + "".join(f" case 0x{t:X}u: goto L_{t:05X};" for t in all_targets)
+ (f" default: if (((nj_t + ctx->code_base) & 0x3FFFCu) < 0x{svc_below:X}u) {{ R3 = spu_pref_u32({P}svc(ctx, vm, R3._u32[0])); nj_t = (R0._u32[0] - ctx->code_base) & 0x3FFFCu; if (nj_t == entry_link) goto EXIT; goto IND; }} " if svc_below else "")
               + (" " if svc_below else " default:") + " nj_stop = 0x3000000u | nj_t; { static int n_; if (n_++ < 4) fprintf(stderr, \"[nj] indirect branch at 0x%X to 0x%X (code-base relative): not a label\\n\", nj_from, nj_t); } goto EXIT; }")
    out.append("EXIT:")
    if a.regs == "locals":
        out += [f"    ctx->gpr[{k}] = R{k};" for k in range(128)]
    out.append("    return (int)nj_stop;")
    out.append("}")
    if a.regs == "mem":
        out += [f"#undef R{k}" for k in range(128)]
    open(a.out, "w").write("\n".join(out) + "\n")
    print(f"{a.symbol}: {len(code)} instructions, {len(all_targets)} labels -> {a.out}")


if __name__ == "__main__":
    main()
