#!/usr/bin/env python3
"""ibswitch.py -- direct dispatch of the gs_task methods in the lifted spu_0003.

The dispatcher calls every method through 0x03C78 (method_call): r6 = *(*(obj + 12) + 8), then `bi $r6`.
Lifted, that bi publishes the target and returns to the engine's drain loop, which looks the target up
(spu_indirect_branch) and calls it. This rewrites that one transfer as a switch over the task's known
methods (the +8 entries of its vtables, read from the image, plus every target the dynamic trace saw),
each a direct tail call guarded exactly like the lifter's constant-target branches (SPU_CONST_BI_OK: no
stop request, no armed interrupt, no stack-reset hint, PS3_SPU_CONST_BI / PS3_SPU_DIRECT on); anything
else -- an unknown target, a guard that fails -- takes the indirect branch as before.

DS_IBSW_CHECK=1 (runtime): every switched call first asks the engine which function it would dispatch
(spu_lookup) and reports a mismatch -- the mapping checked in the running game.

    ibswitch.py <spu_recomp.c> <spu elf> --dyn out/dyn_fight [--site-fn 0x3C78]
"""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "engine", "tools"))
from find_spu_functions import parse_elf   # noqa: E402
from spu_disasm import disassemble_spu       # noqa: E402

MARK = "/* ibswitch.py */"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("elf")
    ap.add_argument("--dyn", required=True)
    ap.add_argument("--site-fn", default="0x3C78")
    ap.add_argument("--prefix", default="spu_0003_at_0126A580_spu_func_")
    a = ap.parse_args()
    site = int(a.site_fn, 0)
    src = open(a.src).read()
    if MARK in src:
        sys.exit("already switched")

    buf = open(a.elf, "rb").read()
    elf = parse_elf(buf)
    ph = next(p for p in elf["phs"] if p["type"] == 1 and p["flags"] & 1)
    ins = disassemble_spu(buf[ph["off"]:ph["off"] + ph["filesz"]], ph["vaddr"])

    def word(addr):
        for p in elf["phs"]:
            if p["type"] == 1 and p["vaddr"] <= addr < p["vaddr"] + p["filesz"]:
                return struct.unpack_from(">I", buf, p["off"] + addr - p["vaddr"])[0]
        return None

    targets = set()
    for i in ins:                                    # vtables: addresses loaded with ila, +8 = the method
        if i.mnemonic == "ila":
            m = re.search(r"0x([0-9A-Fa-f]+)", i.operands)
            v = int(m.group(1), 16) if m else 0
            if 0xB800 <= v < 0xBC00 and v % 8 == 0:
                w = word(v + 8)
                if w and 0x3000 <= w < 0x30000 and w % 4 == 0:
                    targets.add(w)
    for line in open(os.path.join(a.dyn, "indirect.tsv")).read().splitlines()[1:]:
        s, d, _ = line.split("\t")
        if not s.startswith("0x04F00"):
            continue
        b, _, o = d.partition("+")
        targets.add(int(b, 16) + (int(o, 16) if o else 0))
    have = {t for t in targets if re.search(rf"^void {a.prefix}{t:08X}\(spu_context\* ctx\)", src, re.M)}
    missing = sorted(targets - have)

    fn_re = re.compile(rf"^void {a.prefix}{site:08X}\(spu_context\* ctx\) \{{\n(.*?)^\}}", re.M | re.S)
    m = fn_re.search(src)
    if not m:
        sys.exit("method_call function not found")
    body = m.group(1)
    old = "        ctx->pc = ctx->gpr[6]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;\n"
    if body.count(old) != 1:
        sys.exit("the bi $r6 line is not there as expected")
    cases = []
    for t in sorted(have):
        fn = f"{a.prefix}{t:08X}"
        cases.append(f"        case 0x{t:05X}u: if (ibsw_on && SPU_CONST_BI_OK(ctx, 0x{t:05X}u)) {{ "
                     f"if (__builtin_expect(ibsw_check, 0)) ibsw_verify(ctx, 0x{t:05X}u, {fn}); "
                     f"ctx->pc = 0x{t:05X}u; SPU_DIRECT_TAIL(ctx, {fn}); }} break;")
    new = (f"        {MARK} /* the method: a direct tail call when it is one of the {len(have)} known */\n"
           "        switch (ctx->gpr[6]._u32[0] & 0x3FFFCu) {\n" + "\n".join(cases) + "\n        default: break;\n        }\n" + old)
    src = src[:m.start(1)] + body.replace(old, new) + src[m.end(1):]
    # the check helper, before the function
    helper = (f"{MARK}\n"
              "typedef void (*ibsw_fn)(spu_context*);\n"
              "ibsw_fn spu_lookup(uint32_t addr, int image_id);\n"
              "static int ibsw_check = -1, ibsw_on = 1;   /* DS_IBSW=0: the switch off (the indirect branch, as before) */\n"
              "__attribute__((constructor)) static void ibsw_init(void) { const char* e = getenv(\"DS_IBSW_CHECK\"); ibsw_check = e && *e == '1'; e = getenv(\"DS_IBSW\"); ibsw_on = !(e && *e == '0'); }\n"
              "static __attribute__((noinline, cold)) void ibsw_verify(spu_context* ctx, uint32_t t, ibsw_fn want)\n"
              "{\n"
              "    static unsigned long n_ok, n_bad;\n"
              "    const ibsw_fn got = spu_lookup(t, 4);   /* the gs_task lift: image 4 (the task runs in the SPURS kernel context) */\n"
              "    if (got == want) { if ((++n_ok & 0xFFFFF) == 1) fprintf(stderr, \"[ibswitch] %lu method calls checked, %lu mismatches\\n\", n_ok, n_bad); return; }\n"
              "    if (n_bad++ < 16) fprintf(stderr, \"[ibswitch] MISMATCH: method 0x%05X -> the engine would call %p, the switch %p\\n\", t, (void*)got, (void*)want);\n"
              "}\n\n")
    src = src[:m.start()] + helper + src[m.start():]
    open(a.src, "w").write(src)
    print(f"method_call 0x{site:X}: {len(have)} methods switched; {len(missing)} without a lifted function: "
          + ", ".join(f"0x{t:X}" for t in missing[:10]))


if __name__ == "__main__":
    main()
