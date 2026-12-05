#!/usr/bin/env python3
"""patch_allocmap.py -- DS_ALLOCMAP: wrap the game's innermost allocator bodies in the (private) lift.

Each wrapped body is renamed func_X__amap (static) and a func_X wrapper is added after it: it runs the body,
then reports (kind, the first three arguments, the result, the return address, the stack pointer) to the
engine through ps3_hle_call(0xD5A1A11C) (ppu_hle.cpp -> ds_allocmap_event in ppu_loader.cpp) and restores
every register it touched. With DS_ALLOCMAP unset the engine returns at once.

  python tools/patch_allocmap.py <lift recompiled dir>            # patch (idempotent; backups *.bak-allocmap)
  python tools/patch_allocmap.py <lift recompiled dir> --revert   # restore the backups

Then rebuild the module (tools/build_module.py; only the touched files recompile).
Targets (Dead Souls BLUS30826, EBOOT_60): heap alloc 0x71AA4 / 0x7216C, heap free 0x71BEC,
mspace memalign 0xFC32DC, mspace free 0xFC0670, mspace malloc 0xFC1494.
"""
import os, re, shutil, sys

TARGETS = [  # (address, kind)
    ("00071AA4", 1),
    ("0007216C", 2),
    ("00071BEC", 3),
    ("00FC32DC", 4),
    ("00FC0670", 5),
    ("00FC1494", 6),
]

# Pointer checks (kind 7, before the body): the engine says when r3 / r4 are not in a live block (a stale
# pointer) and prints the address's history. The battle crash: mt_task_thread (tid 4) keeps updating a grid
# object freed by tid 1 (destructor 0xFCEAD8); this is its call chain, entity update down to the grid.
CHECKS = ["0003F518", "000246D0", "000302B0", "0002D6A0", "00022BA4"]

# Probes (kind 8 before the body, kind 9 after, with the entry r3): the cloth_mesh destructors (0x31188, deleting
# 0x31310) unregister the mesh from the task manager's list (inlined 0xC70A64); 0xC70D90 is the manager's update
# on mt_task_thread, which calls 0x3F518 for each mesh in that list.
PROBES = ["00031188", "00031310", "00C70D90", "00068EDC", "00E54A08", "0006A174", "0006A1A8", "00E53CA8", "00E5801C", "00E669C0", "00E6561C", "00E65DF4", "00E65EC0", "00E66114"]

WRAP = """
/* DS_ALLOCMAP wrapper (tools/patch_allocmap.py) */
void func_{a}(ppu_context* ctx) {{
    const uint64_t a3 = ctx->gpr[3], a4 = ctx->gpr[4], a5 = ctx->gpr[5], lr = ctx->lr, sp = ctx->gpr[1];
    func_{a}__amap(ctx);
    const uint64_t s3 = ctx->gpr[3], s4 = ctx->gpr[4], s5 = ctx->gpr[5], s6 = ctx->gpr[6], s7 = ctx->gpr[7], s8 = ctx->gpr[8], s9 = ctx->gpr[9], slr = ctx->lr;
    ctx->gpr[3] = {k}; ctx->gpr[4] = a3; ctx->gpr[5] = a4; ctx->gpr[6] = a5; ctx->gpr[7] = s3; ctx->gpr[8] = lr; ctx->gpr[9] = sp;
    ps3_hle_call(0xD5A1A11Cu, ctx);
    ctx->gpr[3] = s3; ctx->gpr[4] = s4; ctx->gpr[5] = s5; ctx->gpr[6] = s6; ctx->gpr[7] = s7; ctx->gpr[8] = s8; ctx->gpr[9] = s9; ctx->lr = slr;
}}
"""

CHECK = """
/* DS_ALLOCMAP pointer check (tools/patch_allocmap.py) */
void func_{a}(ppu_context* ctx) {{
    {{
        const uint64_t s3 = ctx->gpr[3], s4 = ctx->gpr[4], s5 = ctx->gpr[5], s6 = ctx->gpr[6], s7 = ctx->gpr[7], s8 = ctx->gpr[8], s9 = ctx->gpr[9];
        ctx->gpr[3] = 7; ctx->gpr[4] = s3; ctx->gpr[5] = s4; ctx->gpr[6] = s5; ctx->gpr[7] = 0x{a}u; ctx->gpr[8] = ctx->lr; ctx->gpr[9] = ctx->gpr[1];
        ps3_hle_call(0xD5A1A11Cu, ctx);
        ctx->gpr[3] = s3; ctx->gpr[4] = s4; ctx->gpr[5] = s5; ctx->gpr[6] = s6; ctx->gpr[7] = s7; ctx->gpr[8] = s8; ctx->gpr[9] = s9;
    }}
    PPU_TAIL(func_{a}__amap);
}}
"""

PROBE = """
/* DS_ALLOCMAP probe (tools/patch_allocmap.py) */
void func_{a}(ppu_context* ctx) {{
    const uint64_t e3 = ctx->gpr[3], elr = ctx->lr, esp = ctx->gpr[1];
    {{
        const uint64_t s3 = ctx->gpr[3], s4 = ctx->gpr[4], s5 = ctx->gpr[5], s6 = ctx->gpr[6], s7 = ctx->gpr[7], s8 = ctx->gpr[8], s9 = ctx->gpr[9];
        ctx->gpr[3] = 8; ctx->gpr[4] = e3; ctx->gpr[5] = s4; ctx->gpr[6] = s5; ctx->gpr[7] = 0x{a}u; ctx->gpr[8] = elr; ctx->gpr[9] = esp;
        ps3_hle_call(0xD5A1A11Cu, ctx);
        ctx->gpr[3] = s3; ctx->gpr[4] = s4; ctx->gpr[5] = s5; ctx->gpr[6] = s6; ctx->gpr[7] = s7; ctx->gpr[8] = s8; ctx->gpr[9] = s9;
    }}
    func_{a}__amap(ctx);
    {{
        const uint64_t s3 = ctx->gpr[3], s4 = ctx->gpr[4], s5 = ctx->gpr[5], s6 = ctx->gpr[6], s7 = ctx->gpr[7], s8 = ctx->gpr[8], s9 = ctx->gpr[9], slr = ctx->lr;
        ctx->gpr[3] = 9; ctx->gpr[4] = e3; ctx->gpr[5] = s3; ctx->gpr[6] = 0; ctx->gpr[7] = 0x{a}u; ctx->gpr[8] = elr; ctx->gpr[9] = esp;
        ps3_hle_call(0xD5A1A11Cu, ctx);
        ctx->gpr[3] = s3; ctx->gpr[4] = s4; ctx->gpr[5] = s5; ctx->gpr[6] = s6; ctx->gpr[7] = s7; ctx->gpr[8] = s8; ctx->gpr[9] = s9; ctx->lr = slr;
    }}
}}
"""


def main():
    if len(sys.argv) < 2:
        print(__doc__); return 2
    d = sys.argv[1]
    files = sorted(f for f in os.listdir(d) if re.fullmatch(r"ppu_recomp_\d+\.cpp", f))
    if "--revert" in sys.argv:
        for f in files:
            b = os.path.join(d, f + ".bak-allocmap")
            if os.path.exists(b):
                shutil.copyfile(b, os.path.join(d, f)); os.remove(b); print("restored", f)
        return 0
    todo = {a: k for a, k in TARGETS}
    todo.update({a: 7 for a in CHECKS})
    todo.update({a: 8 for a in PROBES})
    for f in files:
        p = os.path.join(d, f)
        src = open(p, encoding="utf-8", newline="").read()
        changed = False
        for a, k in list(todo.items()):
            head = "void func_%s(ppu_context* ctx) {" % a
            i = src.find("\n" + head)
            if i < 0:
                continue
            if ("func_%s__amap" % a) in src:
                print(f, a, "already patched"); todo.pop(a); continue
            i += 1
            end = src.find("\n}", i)
            if end < 0:
                print(f, a, "no end?"); continue
            end += 2
            body = src[i:end].replace(head, "static void func_%s__amap(ppu_context* ctx) {" % a, 1)
            src = src[:i] + body + (CHECK.format(a=a) if k == 7 else PROBE.format(a=a) if k == 8 else WRAP.format(a=a, k=k)) + src[end:]
            changed = True
            todo.pop(a)
            print(f, a, "wrapped (kind %d)" % k)
        if changed:
            b = p + ".bak-allocmap"
            if not os.path.exists(b):
                shutil.copyfile(p, b)
            tmp = p + ".new"
            open(tmp, "w", encoding="utf-8", newline="").write(src)
            os.replace(tmp, p)
    if todo:
        print("NOT FOUND:", ", ".join(todo)); return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
