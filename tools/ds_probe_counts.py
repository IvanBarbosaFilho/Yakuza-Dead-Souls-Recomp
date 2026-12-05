#!/usr/bin/env python3
"""(Dead Souls) Probe session with the instrumented module: which functions RUN in each mark's window (block counters, cheap ones included).

    ds_probe_counts.py <session dir> <llvm-profdata> --qte 3,4,5 [--normal 1,2] [--top N]

The session dir has mark<N>_a.profraw / mark<N>_b.profraw (cheats.cpp profile_snap: the counters at the
mark and 3 s later). For each mark, b - a = the calls in its window. Ranks the functions called in every
--qte window and in no --normal window (then: in most QTE windows, few normal calls).
"""
import collections, os, re, subprocess, sys


def counts(profdata, raw):
    out = subprocess.run([profdata, 'show', '--all-functions', '--counts', raw], capture_output=True, text=True).stdout
    res, name = {}, None
    for ln in out.splitlines():
        m = re.match(r'^  (\S.*):$', ln)
        if m:
            name = m.group(1).split(';')[-1]
            fm = re.search(r'func_[0-9A-Fa-f]{8}', name) if 'ppu_context' in name else None   # PPU only (SPU names have func_ too)
            name = fm.group(0) if fm else name
            continue
        m = re.match(r'^\s+Block counts: \[(.*)\]', ln)
        if m and name:   # raw IR profiles: the sum of the block counters (work done), not calls
            res[name] = res.get(name, 0) + sum(int(x) for x in m.group(1).split(',') if x.strip())
    return res


def main():
    a = sys.argv[1:]
    d, prof = a[0], a[1]
    opt = {'--qte': '', '--normal': '', '--top': '50'}
    i = 2
    while i < len(a):
        opt[a[i]] = a[i + 1]; i += 2
    qte = [int(x) for x in opt['--qte'].split(',') if x]
    norm = [int(x) for x in opt['--normal'].split(',') if x]
    win = {}
    for n in qte + norm:
        A = os.path.join(d, f'mark{n}_a.profraw'); B = os.path.join(d, f'mark{n}_b.profraw')
        if not (os.path.exists(A) and os.path.exists(B)):
            print(f'mark {n}: missing {A} or {B}'); continue
        ca, cb = counts(prof, A), counts(prof, B)
        win[n] = {f: cb[f] - ca.get(f, 0) for f in cb if cb[f] - ca.get(f, 0) > 0}
        print(f'mark {n}: {len(win[n])} functions called in the window')
    q = [n for n in qte if n in win]; nm = [n for n in norm if n in win]
    rows = []
    for f in set().union(*[win[n].keys() for n in q]) if q else []:
        inq = sum(1 for n in q if f in win[n])
        innorm = sum(1 for n in nm if f in win[n])
        ncalls = sum(win[n].get(f, 0) for n in nm)
        rows.append((-(inq - innorm * 2), ncalls, f, [win[n].get(f, 0) for n in q], [win[n].get(f, 0) for n in nm]))
    rows.sort()
    print(f'\nfunction          calls per QTE window {q}   per normal window {nm}')
    for r in rows[:int(opt['--top'])]:
        print(f'  {r[2]:16s}  {str(r[3]):30s}  {r[4]}')


if __name__ == '__main__':
    main()
