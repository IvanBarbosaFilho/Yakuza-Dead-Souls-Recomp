#!/usr/bin/env python3
"""extract.py -- copy lifted PPU functions out of the recompiled sources, renamed lifted_<ADDR>.

    extract.py <recompiled dir> <out.inc> 0xE1CDAC [0x...]

Each becomes `static void lifted_XXXXXXXX(ppu_context* ctx)`; calls to other func_ stay as they are."""
import glob, os, re, sys

src_dir, out, addrs = sys.argv[1], sys.argv[2], [int(a, 0) for a in sys.argv[3:]]
files = sorted(glob.glob(os.path.join(src_dir, "ppu_recomp_*.cpp")))
parts = []
for a in addrs:
    name = f"func_{a:08X}"
    pat = re.compile(rf"^void {name}\(ppu_context\* ctx\) \{{\n.*?^\}}\n", re.M | re.S)
    for f in files:
        t = open(f).read()
        m = pat.search(t)
        if m:
            if not parts:   # the file's prologue (its helpers and the PPU_* switches), up to its first function
                first = re.search(r"^void func_[0-9A-F]{8}\(ppu_context\* ctx\)", t, re.M)
                pro = t[:first.start()]
                pro = re.sub(r"^(extern |)void func_[0-9A-F]{8}\(ppu_context\* ctx\);\n", "", pro, flags=re.M)
                parts.append(pro)
            parts.append(m.group(0).replace(f"void {name}(", f"static void lifted_{a:08X}(", 1))
            print(f"{name}: {m.group(0).count(chr(10))} lines from {os.path.basename(f)}")
            break
    else:
        sys.exit(f"{name} not found")
open(out, "w").write("/* extract.py -- lifted functions, renamed */\n" + "\n".join(parts))
