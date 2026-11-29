"""groupcheck.py plain.c merged.c prefix groups.txt: every --merge-chunks group must equal its plain
chunks concatenated, with SPU_DIRECT(target) read as goto target and fall-throughs dropped."""
import re, sys
def funcs(path, pfx):
    out = {}; cur = None
    for ln in open(path):
        m = re.match(r'void ' + pfx + r'_spu_func_([0-9A-F]{8})\(', ln)
        if m: cur = int(m.group(1), 16); out[cur] = []; continue
        if cur is not None:
            if ln.startswith('}'): cur = None; continue
            out[cur].append(ln.strip())
    return out
plain, merged, pfx, gfile = sys.argv[1:5]
P = funcs(plain, pfx); M = funcs(merged, pfx)
D = re.compile(r'\{ SPU_DIRECT\(ctx, 0x([0-9A-F]+), \w+\); \}')
SPEC = re.compile(r'spu_spec_(fail\[|done_)\d+|float run \d+')
ok = bad = 0
for ln in open(gfile):
    s, e = (int(x, 16) for x in ln.split())
    chunks = [a for a in sorted(P) if s <= a < e]
    mb = M[s]
    labels = {int(l[4:-1], 16) for l in mb if re.match(r'loc_[0-9A-F]{8}:$', l)}
    exp = []
    for k, a in enumerate(chunks):
        if a in labels: exp.append(f'loc_{a:08X}:')
        body = P[a]
        for j, l in enumerate(body):
            m = D.search(l)
            if m:
                t = int(m.group(1), 16)
                if s <= t < e and t in chunks:
                    nxt = chunks[k + 1] if k + 1 < len(chunks) else None
                    if l == m.group(0) and j == len(body) - 1 and t == nxt:
                        continue                      # fall-through into the next chunk
                    l = D.sub(f'goto loc_{t:08X};', l)
            exp.append(l)
    def norm(xs):
        out = []
        for x in xs:
            if x.startswith('u128 L') or x in ('/* nop */;', '/* branch hint (ignored) */;'): continue
            x = SPEC.sub('spu_spec_N', re.sub(r'\{ (goto loc_[0-9A-F]+;) \}', r'\1', x))
            if out and x == out[-1] and x.endswith(':'): continue
            out.append(x)
        return out
    a_, b_ = norm(exp), norm(mb)
    # DSE locals are renumbered across the group: compare with local names folded
    fold = lambda xs: [re.sub(r'\bL(\d+)_\d+\b', r'L\1_n', x) for x in xs]
    if fold(a_) == fold(b_): ok += 1
    else:
        bad += 1
        fa, fb = fold(a_), fold(b_)
        k = next((i for i in range(min(len(fa), len(fb))) if fa[i] != fb[i]), min(len(fa), len(fb)))
        print(f'group {s:X}-{e:X} ({len(chunks)} chunks) differs at line {k}:')
        for x in range(max(0, k - 2), k + 2):
            print(f'   plain : {fa[x][:170] if x < len(fa) else "<end>"}')
        for x in range(max(0, k - 2), k + 2):
            print(f'   merged: {fb[x][:170] if x < len(fb) else "<end>"}')
print(f'{ok} group(s) equal to their chunks, {bad} different')
