#!/usr/bin/env python3
"""(Dead Souls) Probe session report: which of the game's functions run around each F7 mark.

    ds_probe_report.py <perf.data> <game err log> <probe_funcmap.txt> [--window S] [--top N] [--before S]

perf.data from tools/ds_probe_session.sh (samples stamped CLOCK_MONOTONIC); the log has the marks
("[mark] n t=<sec>"); the map (written by the first mark) is "<host address> <guest address>" per lifted
function. A sample inside the game module counts for the lifted function with the highest host address
at or below it. For each mark: the functions sampled in [t - before, t + window], with how much more
often than over the whole session (per second) -- the ones that run only around the mark come first.
"""
import bisect, collections, re, subprocess, sys


def main():
    a = sys.argv[1:]
    opt = {'--window': 8.0, '--top': 40, '--before': 1.0}
    pos = []
    i = 0
    while i < len(a):
        if a[i] in opt:
            opt[a[i]] = type(opt[a[i]])(a[i + 1]); i += 2
        else:
            pos.append(a[i]); i += 1
    data, log, fmap = pos
    host, guest = [], []
    for ln in open(fmap):
        h, g = ln.split()
        host.append(int(h, 16)); guest.append(int(g, 16))
    order = sorted(range(len(host)), key=lambda k: host[k])
    host = [host[k] for k in order]; guest = [guest[k] for k in order]
    lo, hi = host[0], host[-1] + 0x100000
    marks = [(int(m.group(1)), float(m.group(2)))
             for m in re.finditer(r'\[mark\] (\d+) t=([\d.]+)', open(log, errors='replace').read())]
    print(f'{len(host)} functions, {len(marks)} marks')
    out = subprocess.run(['perf', 'script', '-i', data, '-F', 'tid,time,ip'], capture_output=True, text=True).stdout
    samples = []   # (time, tid, guest func)
    for ln in out.splitlines():
        p = ln.replace(':', ' ').split()
        if len(p) < 3:
            continue
        try:
            tid, t, ip = int(p[0]), float(p[1]), int(p[2], 16)
        except ValueError:
            continue
        if not lo <= ip < hi:
            continue
        k = bisect.bisect_right(host, ip) - 1
        if k >= 0:
            samples.append((t, tid, guest[k]))
    if not samples:
        sys.exit('no samples in the game module')
    t0, t1 = samples[0][0], samples[-1][0]
    span = max(t1 - t0, 1e-3)
    total = collections.Counter(s[2] for s in samples)
    print(f'{len(samples)} samples in the game module over {span:.0f} s')
    for n, t in marks:
        a0, a1 = t - opt['--before'], t + opt['--window']
        win = collections.Counter(s[2] for s in samples if a0 <= s[0] <= a1)
        w = a1 - a0
        rows = []
        for f, c in win.items():
            rate_all = total[f] / span
            ratio = (c / w) / rate_all if rate_all else 0.0
            rows.append((ratio, c, f))
        rows.sort(key=lambda r: (-r[0], -r[1]))
        print(f'\n== mark {n} at {t:.2f} (session +{t - t0:.1f} s): {sum(win.values())} samples in {w:.0f} s')
        print('  ratio  samples  function   (ratio = samples/s here vs over the session)')
        for ratio, c, f in [r for r in rows if r[1] >= 3][:int(opt['--top'])]:
            print(f'  {ratio:5.1f}  {c:7d}  func_{f:08X}  ({total[f]} in the session)')


if __name__ == '__main__':
    main()
