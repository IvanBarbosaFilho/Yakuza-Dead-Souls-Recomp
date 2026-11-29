#!/usr/bin/env python3
"""Sum a perf profile by what the code is for (tools/func_map.py's categories).

    perf_by_category.py <funcmap.tsv> <perf.data> [--tid N] [--perf perf]

Game PPU code (func_XXXXXXXX, also the lift's mid-function pieces: the address is looked up in
the function that contains it), game SPU code (spu_NNNN_at_..., one category per program; the
lifted SPU jobs by name), and the port's own engine (by symbol prefix: SPU emulation, GPU
emulation, PPU runtime). Prints one table per thread (the 8 busiest, or --tid) and the total."""
import argparse, bisect, collections, re, subprocess, sys

ENGINE = [
    (r'^(spu_|mfc_|notify_spus|coh_|libsre_)', 'SPU emulation (engine)'),
    (r'^(gcm_|rsx_|vk_|eng_|sink_|burst_|cellGcm)', 'GPU emulation (engine)'),
    (r'^(ppu_|vm_|lean_|barrier_watch|ps3_hle|sys_)', 'PPU runtime (engine)'),
    (r'^(__memmove|__memcpy|__memset|__memcmp|memcpy|memset|memcmp)', 'memory copies (libc)'),
]
JOBS = {'dsja': 'game SPU job', 'dsjb': 'game SPU job', 'dsjc': 'game SPU job', 'dsjd': 'game SPU job',
        'dsje': 'game SPU job', 'dsjf': 'game SPU job'}

def load_map(path):
    starts, rows, spu = [], [], {}
    for line in open(path):
        p = line.rstrip('\n').split('\t')
        if len(p) < 6 or p[0] == 'name': continue
        if p[1] == '-':
            spu[p[0].rstrip('*').rstrip('_')] = (p[3], p[4])
            continue
        starts.append(int(p[1], 16)); rows.append((int(p[2], 16), p[3], p[4]))
    order = sorted(range(len(starts)), key=lambda i: starts[i])
    return [starts[i] for i in order], [rows[i] for i in order], spu

def classify(sym, starts, rows, spu):
    m = re.match(r'func_([0-9A-Fa-f]{8})', sym)
    if m:
        a = int(m.group(1), 16)
        i = bisect.bisect_right(starts, a) - 1
        if i >= 0 and a < rows[i][0]:
            cat, conf = rows[i][1], rows[i][2]
            return f'game: {cat}' + (f' ({conf})' if conf not in ('high', '-') else '')
        return 'game: unknown'
    m = re.match(r'(spu_\d{4}_at_[0-9A-F]+)_', sym)
    if m:
        cat, conf = spu.get(m.group(1), ('unknown', '-'))
        return f'game SPU: {cat}'
    m = re.match(r'(dsj[a-f])_', sym)
    if m: return 'game SPU: job ' + m.group(1)
    if sym.startswith('libsre_'): return 'SPURS kernel (firmware SPU code)'
    for rx, cat in ENGINE:
        if re.match(rx, sym): return cat
    return 'other (engine/libs)'

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('map'); ap.add_argument('data')
    ap.add_argument('--tid', type=int); ap.add_argument('--perf', default='perf')
    a = ap.parse_args()
    starts, rows, spu = load_map(a.map)
    # "tid ip sym" per sample: the first frame only, for a profile recorded with -g too
    out = subprocess.run([a.perf, 'script', '-i', a.data, '-F', 'tid,ip,sym', '-G'],
                         capture_output=True, text=True, errors='replace').stdout
    if not out.strip():
        out = subprocess.run([a.perf, 'script', '-i', a.data, '-F', 'tid,ip,sym'],
                             capture_output=True, text=True, errors='replace').stdout
    per = collections.defaultdict(collections.Counter)
    for line in out.splitlines():
        p = line.split(None, 2)
        if len(p) < 2 or not p[0].isdigit(): continue      # a callchain frame line: skip
        sym = p[2].split('(')[0].split('+0x')[0] if len(p) > 2 else ''
        per[int(p[0])][classify(sym, starts, rows, spu) if sym and sym != '[unknown]' else 'unknown symbol'] += 1
    if not per:
        sys.exit('no samples (perf script printed nothing)')
    total = collections.Counter()
    for t, c in per.items(): total.update(c)
    n_all = sum(total.values())
    tids = [a.tid] if a.tid else sorted(per, key=lambda t: -sum(per[t].values()))[:8]
    for t in tids:
        c = per[t]; n = sum(c.values())
        print(f'thread {t}: {n * 100 / n_all:.1f}% of all samples')
        for k, v in c.most_common(8):
            print(f'   {v * 100 / n:5.1f}%  {k}')
    print('all threads:')
    for k, v in total.most_common(14):
        print(f'   {v * 100 / n_all:5.1f}%  {k}')

main()
