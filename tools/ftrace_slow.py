#!/usr/bin/env python3
"""ftrace_slow.py <trace> [--slow-ms 20]: frames (guest flip requests) split into fast and slow;
for each group the mean ms per frame of what the RSX thread, the SPUs and the main PPU thread did --
the difference is what makes a frame slow."""
import sys, collections, bisect, argparse
ap = argparse.ArgumentParser(); ap.add_argument('trace'); ap.add_argument('--slow-ms', type=float, default=20.0)
a = ap.parse_args()
spans = []
for ln in open(a.trace):
    if ln[0] in '#T': continue
    k, who, x, y, t0, t1 = ln.split()
    spans.append((int(k), int(who), int(x, 16), int(y, 16), float(t0) / 1e3, float(t1) / 1e3))
flips = sorted(s[4] for s in spans if s[0] == 9)
frames = list(zip(flips, flips[1:]))
NAMES = {1: 'ppu syscall', 2: 'ppu usleep', 3: 'spu wait', 4: 'spu busy', 5: 'rsx acquire', 6: 'rsx acquire gaveup',
         7: 'rsx drain', 10: 'present', 16: 'compile', 17: 'texture upload', 19: 'spu wake'}
def key(s):
    k, who, x, y = s[:4]
    if k in (1, 2):
        if who != 1: return None
        return 'main: ' + ('game spin wait' if x == 0xFFFF else 'usleep' if k == 2 else f'syscall {x}')
    if k == 4: return 'spu busy (all SPUs)'
    if k in (3, 19): return None
    return NAMES.get(k, f'kind {k}')
# the RSX thread's CPU inside its drain (7) and present (10) spans: b = CPU us (wall vs work)
cpu = collections.defaultdict(list)
for s_ in spans:
    if s_[0] in (7, 10) and s_[3]: cpu['rsx drain' if s_[0] == 7 else 'present'].append((s_[4], s_[5], s_[3] / 1000.0))
by = collections.defaultdict(list)
for s in spans:
    kk = key(s)
    if kk: by[kk].append((s[4], s[5]))
for kk in by: by[kk].sort()
def total(kk, f0, f1):
    v = by[kk]; i = bisect.bisect_left(v, (f0 - 1000, 0)); t = 0.0
    while i < len(v) and v[i][0] < f1:
        t += max(0.0, min(v[i][1], f1) - max(v[i][0], f0)); i += 1
    return t
groups = {'fast': [], 'slow': []}
for f0, f1 in frames: groups['slow' if f1 - f0 > a.slow_ms else 'fast'].append((f0, f1))
print(f'{len(frames)} frames: {len(groups["fast"])} fast (<= {a.slow_ms} ms), {len(groups["slow"])} slow')
for g in ('fast', 'slow'):
    fr = groups[g]
    if not fr: continue
    print(f'\n{g}: mean frame {sum(f1-f0 for f0,f1 in fr)/len(fr):.1f} ms')
    for kk in sorted(by):
        m = sum(total(kk, f0, f1) for f0, f1 in fr) / len(fr)
        if m >= 0.05:
            extra = ''
            if kk in cpu:
                c = sum(x[2] for x in cpu[kk] for f0, f1 in fr if f0 <= x[0] < f1) / len(fr)
                extra = f'   (of which CPU work {c:5.2f} ms)'
            print(f'   {kk:28s} {m:6.2f} ms{extra}')
# the slowest frames, one line each
print('\nslowest 12 frames:')
for f0, f1 in sorted(frames, key=lambda f: f[0] - f[1])[:12]:
    parts = ', '.join(f'{kk} {total(kk, f0, f1):.1f}' for kk in ('rsx drain', 'present', 'rsx acquire', 'compile', 'texture upload', 'main: game spin wait', 'main: usleep') if kk in by)
    print(f'   t={f0/1000:8.3f}s {f1-f0:5.1f} ms: {parts}')
