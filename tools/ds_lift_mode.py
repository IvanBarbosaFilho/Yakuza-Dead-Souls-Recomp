#!/usr/bin/env python3
"""(Dead Souls) Build another frame-rate mode's lift from the 60 FPS lift, keeping its hand edits.

The 60 FPS lift (lift/recompiled60) carries many hand edits (spin wait, job waits, gfx census, native
draw emitter, allocmap, the Windows port...). Another mode (the 30 FPS game as shipped) differs from it
only in the few functions the 60 FPS patch changes. So:

    raw60  = the 60 FPS EBOOT lifted now, no edits        (same lifter, same switches as raw30)
    raw30  = the other mode's EBOOT lifted now, no edits
    D      = the functions whose lifted text differs between raw60 and raw30 (the patch's functions,
             and any caller that inlined one)
    out    = recompiled60, with every function in D replaced by raw30's version

A function of D that has a hand edit in recompiled60 (its text there is not raw60's) is reported and
NOT replaced: port that edit by hand. Text outside functions (file heads, helpers) is kept from
recompiled60 (raw60 and raw30 differ there only in blank lines); the function table and ppu_recomp.h are
raw30's (recompiled60's are raw60's); the patch's caves (only in raw60) are removed, the functions only
in raw30 (entries the lifter splits off when no cave takes the branch) are added. Both raw lifts need
tools/fix_r1_return.py first, as every lift here.

    ds_lift_mode.py <raw60> <raw30> <recompiled60> <out>     (out must not exist)
"""
import os, re, sys, shutil

FN = re.compile(r'^(?:static |extern "C" )?(?:inline )?void (func_[0-9A-Fa-f]{8}\w*)\(ppu_context\* ctx\)\s*\{\s*$')


def parse(path):
    """-> (lines, {name: (first, last)}) ; a function runs from its header to the first '}' line."""
    lines = open(path, encoding='utf-8', errors='surrogateescape').read().split('\n')
    funcs, i = {}, 0
    while i < len(lines):
        m = FN.match(lines[i])
        if m:
            j = i + 1
            while j < len(lines) and lines[j] != '}':
                j += 1
            funcs[m.group(1)] = (i, j)
            i = j + 1
        else:
            i += 1
    return lines, funcs


def load(d):
    """-> {name: (file, text)}, {file: residue text (everything outside functions)}"""
    out, residue = {}, {}
    for f in sorted(os.listdir(d)):
        if not f.endswith('.cpp'):
            continue
        lines, funcs = parse(os.path.join(d, f))
        keep = [True] * len(lines)
        for n, (a, b) in funcs.items():
            out[n] = (f, '\n'.join(lines[a:b + 1]))
            for k in range(a, b + 1):
                keep[k] = False
        residue[f] = '\n'.join(l for l, k in zip(lines, keep) if k)
    return out, residue


def main():
    raw60, raw30, rec60, out = sys.argv[1:5]
    if os.path.exists(out):
        sys.exit(f'{out} exists')
    f60, r60 = load(raw60)
    f30, r30 = load(raw30)
    fre, _ = load(rec60)
    only60 = sorted(set(f60) - set(f30))
    only30 = sorted(set(f30) - set(f60))
    D = sorted(n for n in set(f60) & set(f30) if f60[n][1] != f30[n][1])
    print(f'functions: raw60 {len(f60)}, raw30 {len(f30)}, recompiled60 {len(fre)}')
    print(f'only in raw60 (the patch caves, left in place, never reached at 30): {len(only60)}')
    print(f'only in raw30: {len(only30)} {" ".join(only30[:20])}')
    print(f'differ between raw60 and raw30: {len(D)}')
    res_diff = [f for f in r60 if f in r30 and r60[f] != r30[f]]
    print(f'files whose text outside functions differs raw60/raw30: {res_diff}')
    replace, manual, missing = {}, [], []
    for n in D:
        if n not in fre:
            missing.append(n)
        elif fre[n][1] != f60[n][1]:
            manual.append(n)
        else:
            replace[n] = f30[n][1]
    print(f'to replace: {len(replace)}; hand-edited in recompiled60 (NOT replaced): {manual}; '
          f'not in recompiled60: {missing}')
    shutil.copytree(rec60, out, ignore=shutil.ignore_patterns('*.before_*', 'backup*'))
    done = 0
    by_file = {}
    for n in replace:
        by_file.setdefault(fre[n][0], []).append(n)
    for f, names in by_file.items():
        p = os.path.join(out, f)
        lines, funcs = parse(p)
        for n in sorted(names, key=lambda n: -funcs[n][0]):   # bottom-up: line numbers stay valid
            a, b = funcs[n]
            lines[a:b + 1] = replace[n].split('\n')
            done += 1
        open(p, 'w', encoding='utf-8', errors='surrogateescape').write('\n'.join(lines))
    print(f'replaced {done} functions in {len(by_file)} files -> {out}')
    # the 60 FPS patch's caves: not in the other EBOOT -> out (with their table entries, below)
    gone = 0
    for f in sorted(os.listdir(out)):
        if not f.endswith('.cpp'):
            continue
        p = os.path.join(out, f)
        lines, funcs = parse(p)
        drop = sorted((funcs[n] for n in only60 if n in funcs), reverse=True)
        for a, b in drop:
            del lines[a:b + 2 if b + 1 < len(lines) and lines[b + 1] == '' else b + 1]
            gone += 1
        if drop:
            open(p, 'w', encoding='utf-8', errors='surrogateescape').write('\n'.join(lines))
    print(f'removed {gone} functions only in raw60')
    # the other mode's own functions (entries the lifter splits off there), its table and its header
    tf = [f for f in sorted(os.listdir(out)) if f.endswith('.cpp') and
          'const func_entry function_table[] = {' in open(os.path.join(out, f), errors='surrogateescape').read()]
    assert len(tf) == 1, tf
    tp = os.path.join(out, tf[0])
    text = open(tp, encoding='utf-8', errors='surrogateescape').read()
    t30 = open(os.path.join(raw30, tf[0]), encoding='utf-8', errors='surrogateescape').read()
    def table(t):
        a = t.index('/* Function table */'); b = t.index('const uint64_t function_table_count')
        return a, t.index('\n', b) + 1
    a, b = table(text); a3, b3 = table(t30)
    add = ''.join(f30[n][1] + '\n\n' for n in only30)
    text = text[:a] + add + t30[a3:b3] + text[b:]
    open(tp, 'w', encoding='utf-8', errors='surrogateescape').write(text)
    shutil.copy(os.path.join(raw30, 'ppu_recomp.h'), os.path.join(out, 'ppu_recomp.h'))
    print(f'added {len(only30)} functions only in raw30 and raw30\'s function table to {tf[0]}; header from raw30')
    for n in D:
        if n not in replace:
            print(f'  {n} {"MANUAL" if n in manual else "missing"} ({fre[n][0] if n in fre else "-"})')
    return 1 if manual or missing else 0


if __name__ == '__main__':
    sys.exit(main())
