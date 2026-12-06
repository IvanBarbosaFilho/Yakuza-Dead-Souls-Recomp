"""costmap.py -- who asks for the CPU time and what it is, from a profile with call chains and enginemap.py's
functions.tsv.

For every sample (perf script -F tid,ip,sym with call chains, blank-line separated):
  owner  the innermost frame of the game's own code ("game: ..." areas) -- the subsystem that asked for the work
         (else the innermost lifted frame's area, else "host only")
  what   the leaf: a lifted function's area, or the kind of host code (SPU jobs, coherence, GPU driver, ...)
usage: costmap.py <functions.tsv> <chains.txt> [--threads tid=name ...] > report.txt
"""
import collections, re, sys

SYM = re.compile(r'(?<!spu_)func_([0-9A-F]{8})')

def host_kind(s):
    s = s.strip()
    if s.startswith('spu_') and '_spu_func_' in s: return 'SPU code (emulated)'
    if re.match(r'(gs_|t5_|cmd\d|gsh_|dsj|nj_|nc_|spu_nj|pxn_|region)', s): return 'SPU jobs native / GS'
    if re.search(r'coh|notify_|lockline|resv|reservation|snoop', s): return 'coherence (PPU<->SPU memory)'
    if re.search(r'radv|amdgpu|^vk[A-Z]|^ac_|^si_|_drm|libvulkan', s): return 'GPU driver'
    if re.search(r'^(vk_|eng_|sink_|rsx_|sp_|tq_|dl_|gcm|cellGcm)', s): return 'renderer (RSX->Vulkan)'
    if re.search(r'^(__|mem|str|malloc|free|pthread|_int_|futex|clock|nanosleep|sched)', s): return 'libc/kernel'
    if s.startswith('[') or s == '[unknown]': return 'kernel/unknown'
    if re.search(r'^(ppu_|ps3_|hle|vm_|sys_|lv2|cell)', s): return 'PPU runtime / syscalls'
    return 'host other: ' + s.split('(')[0][:24]

def main():
    area = {}
    for i, line in enumerate(open(sys.argv[1])):
        if i == 0: continue
        f = line.split('\t')
        if len(f) < 2 or not re.fullmatch(r'[0-9A-F]{8}', f[0]): continue
        area[f[0]] = f[1]
    names = {}
    for a in sys.argv[3:]:
        if '=' in a: t, n = a.split('=', 1); names[t] = n
    cross = collections.Counter(); own = collections.Counter(); what = collections.Counter(); thr = collections.Counter()
    tot = 0
    def flush(tid, ch):
        nonlocal tot
        if not ch: return
        tot += 1
        m = SYM.search(ch[0])
        w = ('lifted: ' + area.get(m.group(1), '?')) if m else host_kind(ch[0])
        o = None; lifted = None
        for s in ch:
            m = SYM.search(s)
            if not m: continue
            ar = area.get(m.group(1), '?')
            if lifted is None: lifted = ar
            if ar.startswith('game:'): o = ar; break
        o = o or (('(no game frame) ' + lifted) if lifted else 'host only')
        t = names.get(tid, 'tid ' + tid)
        cross[(o, w)] += 1; own[o] += 1; what[w] += 1; thr[(t, o)] += 1
    tid = None; ch = []
    for line in open(sys.argv[2], errors='replace'):
        t = line.rstrip('\n')
        if not t.strip():
            flush(tid, ch); ch = []; tid = None; continue
        if t.startswith('\t'):
            p = t.split(None, 1)
            if len(p) == 2: ch.append(p[1])
            continue
        flush(tid, ch); ch = []
        p = t.split()
        tid = p[0]
    flush(tid, ch)
    pc = lambda n: 100.0 * n / max(1, tot)
    print(f'{tot} samples\n\n== who asks (innermost game subsystem on the stack), % of all samples')
    for o, n in own.most_common(40): print(f'{pc(n):6.1f}%  {o}')
    print('\n== what runs (the leaf)')
    for w, n in what.most_common(30): print(f'{pc(n):6.1f}%  {w}')
    print('\n== threads (share of all samples; top owners)')
    per = collections.defaultdict(collections.Counter)
    for (t, o), n in thr.items(): per[t][o] += n
    for t, c in sorted(per.items(), key=lambda kv: -sum(kv[1].values()))[:14]:
        n = sum(c.values())
        print(f'{pc(n):6.1f}%  {t:12s} ' + '; '.join(f'{o} {100.0 * k / n:.0f}%' for o, k in c.most_common(5)))
    print('\n== who x what (top cells)')
    for (o, w), n in cross.most_common(60): print(f'{pc(n):6.1f}%  {o:42s} -> {w}')

if __name__ == '__main__':
    main()
