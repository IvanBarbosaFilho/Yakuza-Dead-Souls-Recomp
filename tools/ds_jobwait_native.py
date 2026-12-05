#!/usr/bin/env python3
"""(Dead Souls, 2026-12-04) the PPU's job wait, native, in the private lift.

The game waits for an SPU job by rereading the job's busy word: at 0xC647C (ppu_recomp_001.cpp, the hand
patch of tools/ds_spin_patch.md) and in 24 inlined copies (ds_spin_wait_ext). Every copy already reports the
busy word's EA to the job-wait meter (ds_jobwait_done(n, site, busy_ea)) just before its wait label. This
script passes that EA to the wait: ds_spin_wait_ext_ea(n, busy_ea), which on Windows sleeps in the engine's
ds_job_wait (engine runtime/spu/spu_jobrec.c: WaitOnAddress until a job of the native chain ends) and
otherwise spins as before (ds_spin_wait).

    python -I tools/ds_jobwait_native.py <lift>/recompiled60            apply
    python -I tools/ds_jobwait_native.py <lift>/recompiled60 --revert   restore the files it changed

Originals go to <lift>/backup_before_jobwait_native/ the first time. A relift drops this: re-apply after
ds_spin_patch and the 24-copy patch.
"""
import os
import re
import shutil
import sys

CALL = re.compile(r"^(\s*)ds_spin_wait(_ext)?\(\(uint32_t\)r3\);(.*)$")
DONE = re.compile(r"ds_jobwait_done\(\(uint32_t\)r3, 0x[0-9A-F]+U, \(uint32_t\)(r\d+)\)")
EXT_DECL = 'extern "C" void ds_spin_wait_ext(uint32_t n);'
NEW_DECL = 'extern "C" void ds_spin_wait_ext_ea(uint32_t n, uint32_t ea);'
HELPER_AFTER = 'extern "C" void ds_spin_wait_ext(uint32_t n) { ds_spin_wait(n); }'
HELPER = '''
/* (Dead Souls 2026-12-04, tools/ds_jobwait_native.py) the job wait with the busy word's EA: past the first
 * 64 checks (pauses), the engine's ds_job_wait sleeps until a job of the native chain ends (Windows); 0 from
 * it (the chain emulated, DS_JOBWAIT_NATIVE=0, Linux) and the wait spins as before. */
extern "C" int ds_job_wait(uint32_t ea);
extern "C" void ds_spin_wait_ext_ea(uint32_t n, uint32_t ea)
{
#ifdef _WIN32
    if (n >= 64u && ds_job_wait(ea)) return;
#endif
    ds_spin_wait(n);
}'''
MARK = "/* (Dead Souls) native job wait: tools/ds_jobwait_native.py */"


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    d = sys.argv[1]
    bak = os.path.join(os.path.dirname(os.path.abspath(d)), "backup_before_jobwait_native")
    if "--revert" in sys.argv:
        if not os.path.isdir(bak):
            sys.exit("no backup at " + bak)
        for f in sorted(os.listdir(bak)):
            shutil.copy2(os.path.join(bak, f), os.path.join(d, f))
            print("restored", f)
        return
    sites = 0
    for f in sorted(os.listdir(d)):
        if not f.endswith(".cpp"):
            continue
        p = os.path.join(d, f)
        with open(p, encoding="utf-8", newline="") as fh:
            text = fh.read()
        if "ds_spin_wait" not in text or MARK in text:
            if MARK in text:
                print(f, "already patched")
            continue
        lines = text.split("\n")
        n = 0
        for i, line in enumerate(lines):
            m = CALL.match(line)
            if not m:
                continue
            reg = None
            for j in range(i - 1, max(0, i - 40), -1):
                md = DONE.search(lines[j])
                if md:
                    reg = md.group(1)
                    break
            if not reg:
                sys.exit("%s:%d: a job wait with no ds_jobwait_done before it" % (f, i + 1))
            lines[i] = "%sds_spin_wait_ext_ea((uint32_t)r3, (uint32_t)%s);   %s" % (m.group(1), reg, MARK)
            n += 1
        if not n:
            continue
        text = "\n".join(lines)
        if HELPER_AFTER in text:
            text = text.replace(HELPER_AFTER, HELPER_AFTER + HELPER, 1)
        elif EXT_DECL in text:
            text = text.replace(EXT_DECL, EXT_DECL + "\n" + NEW_DECL, 1)
        else:
            sys.exit(f + ": no ds_spin_wait_ext declaration or definition to put the new one after")
        os.makedirs(bak, exist_ok=True)
        if not os.path.exists(os.path.join(bak, f)):
            shutil.copy2(p, os.path.join(bak, f))
        tmp = p + ".new"
        with open(tmp, "w", encoding="utf-8", newline="") as fh:
            fh.write(text)
        os.replace(tmp, p)
        print("%s: %d job wait(s)" % (f, n))
        sites += n
    print("job waits made native:", sites)


if __name__ == "__main__":
    main()
