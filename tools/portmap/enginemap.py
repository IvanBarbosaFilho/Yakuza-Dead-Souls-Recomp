"""enginemap.py -- a whole-program map of a lifted game: every function classified by subsystem, from the
evidence the executable carries, and weighed by a CPU profile.

Evidence, strongest first:
  file     the source paths the game's asserts keep (".../src/action/foo.cpp") referenced by the function
  class    "Name::member" strings it references
  topic    keywords of the other strings it references (asset paths, log messages, identifiers)
  system   the system libraries it calls (classify.py's areas)
then spread to the functions without evidence:
  range    the compiler lays a source file's functions out together: a function between two of the same file
  vtable   methods of one virtual table share a class
  graph    a majority of its labelled callers and callees (hubs excluded)

usage: enginemap.py --elf EBOOT.elf --lift <recompiled dir> --graph graph.json [--classes classes.json]
                    [--perf samples.txt ...] --out <dir>
  samples.txt: `perf script -F tid,sym` style lines; with call chains (blank-line separated), inclusive time
  too. The out dir holds game strings: keep it out of git.
"""
import argparse, bisect, collections, glob, json, os, re, struct, sys

# ---------------------------------------------------------------- the executable
def load_elf(path):
    b = open(path, 'rb').read()
    phoff = struct.unpack_from('>Q', b, 0x20)[0]; n = struct.unpack_from('>H', b, 0x38)[0]
    segs = []
    for i in range(n):
        t, fl, off, va, _, fsz, msz = struct.unpack_from('>IIQQQQQ', b, phoff + i * 56)
        if t == 1 and fsz: segs.append((va, off, fsz, fl))
    return b, segs

def strings_of(b, segs, minlen=4):
    """VA -> string, for NUL-terminated printable runs (ASCII, plus Shift-JIS bytes kept as-is)"""
    out = {}
    pat = re.compile(rb'[\x20-\x7e\x80-\xfc\t\n]{%d,}\x00' % minlen)
    for va, off, fsz, _ in segs:
        for m in pat.finditer(b, off, off + fsz):
            s = m.group()[:-1]
            if sum(32 <= c < 127 for c in s) < 0.6 * len(s): continue
            out[va + m.start() - off] = s.decode('latin-1')
    return out

def words(b, segs, flag_w=True):
    """(va, u32) of the writable segments' words"""
    for va, off, fsz, fl in segs:
        if flag_w and not (fl & 2): continue
        for o in range(0, fsz - 3, 4):
            yield va + o, struct.unpack_from('>I', b, off + o)[0]

# ---------------------------------------------------------------- the lift: constants each function builds
DEF = re.compile(r'^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{')
HI = re.compile(r'\b(r\d+|ctx->gpr\[\d+\]) = \(int64_t\)\(int32_t\)\(\(uint32_t\)0x([0-9A-F]+) << 16\);')
NUM = r'(-?(?:0x[0-9A-Fa-f]+|\d+))'
LO = [re.compile(r'_a = (r\d+|ctx->gpr\[\d+\]); uint64_t _r = _a \+ \(uint64_t\)\(int64_t\)\(' + NUM + r'\)'),
      re.compile(r'\b(r\d+|ctx->gpr\[\d+\]) \| (0x[0-9A-Fa-f]+)\b'),
      re.compile(r'\b(r\d+|ctx->gpr\[\d+\]) \+ ' + NUM + r'\b')]
TOCLD = re.compile(r'vm_read(?:32|64)\((?:r2|ctx->gpr\[2\]) \+ ' + NUM + r'\)')

def scan_lift(d):
    refs = collections.defaultdict(set)
    for path in sorted(glob.glob(os.path.join(d, 'ppu_recomp_*.cpp'))):
        cur = None; his = {}
        for line in open(path, errors='replace'):
            m = DEF.match(line)
            if m: cur = m.group(1); his = {}; continue
            if cur is None: continue
            if line.startswith('}'): cur = None; continue
            if 'r2 + ' in line or 'gpr[2] + ' in line:
                for m in TOCLD.finditer(line): refs[cur].add(('T', int(m.group(1), 0)))
            if '<< 16)' in line:
                m = HI.search(line)
                if m: his[m.group(1)] = int(m.group(2), 16) << 16; continue
            if not his: continue
            for p in LO:
                for m in p.finditer(line):
                    h = his.get(m.group(1))
                    if h is None: continue
                    v = int(m.group(2), 0)
                    refs[cur].add(((h | v) if p is LO[1] else (h + v)) & 0xFFFFFFFF)
    return refs

# ---------------------------------------------------------------- classification rules
# the game's source folders (OgreZ_oe/src/<folder>/...) -> area
DIR_AREA = {
    'action': 'game: scene tasks (action_*)', 'fighter': 'game: combat (fighter)', 'entity': 'game: entities',
    'camera': 'game: camera', 'file': 'game: data files', 'motion': 'game: animation', 'msg': 'game: talk/messages',
    'ptc': 'game: particles', 'wanderer': 'game: crowd (wanderer)', 'mission': 'game: missions',
    'reactive_object': 'game: props/breakables', 'effect': 'game: effect scripts', 'pause': 'game: pause menu',
    'minigame': 'game: minigames', 'save_data': 'game: save', 'ranking': 'game: network/ranking', 'map': 'game: map',
    'snd': 'game: sound', 'physics': 'game: physics', 'zact': 'game: zombies (zact)', 'under_ground': 'game: underground',
    'cse': 'game: cutscenes', 'otl': 'game: other',
}
ROOT_RULES = [
    (r'^stage_parts', 'game: stage parts'), (r'^auth_', 'game: cutscenes'), (r'cam', 'game: camera'),
    (r'draw|mesh|light|shader|render|conditional_rendering|texture|model', 'game: render'),
    (r'sofdec|movie', 'game: video'), (r'^item', 'game: items'), (r'scenario|mission', 'game: missions'),
    (r'alloc|main|file_manager|system|task', 'core: system'), (r'sixaxis|pad|input', 'game: input'),
    (r'human|chara|player', 'game: entities'),
]
def area_of_file(path):
    p = path.lstrip('./').replace('../src/', '').replace('src/', '')
    if '/' in p:
        d = p.split('/')[0]
        return DIR_AREA.get(d, 'game: ' + d)
    return rule(ROOT_RULES, p) or 'game: misc'
# strings without a source path: keyword -> area (the first rule matching wins, per string)
TOPIC_RULES = [
    (r'^(Cri|cri[A-Z]|CRI |CRI_|CRIFS|CRILAYLA|ADX)|criAtom|Sofdec|\.(acb|awb|aix|adx|usm)\b', 'middleware: CRI (sound/video)'),
    (r'https?:|CERTIFICATE|\bssl\b|cellHttp|\bnp_|trophy|ranking', 'network/trophy'),
    (r'^mng_|bowling|poker|blackjack|bakara|mahjong|shogi|darts|karaoke|casino|chips|payout|pachi|ufo', 'game: minigames'),
    (r'\.(dds|gtf|txb)\b|shader|texture|vertex|fragment|\bgcm|light|shadow|bloom|glare|\bmodel\b', 'engine: render (pxd/gcm)'),
    (r'\.(gmt|bep|cmt|mot)\b|motion|MotionModule|\bbone', 'game: animation'),
    (r'physics|collision|rigid|ragdoll|cloth|hair', 'game: physics'),
    (r'zombie|\bzom|zact|enemy', 'game: zombies (zact)'),
    (r'wanderer|crowd|walker|pedestrian|\bwdr', 'game: crowd (wanderer)'),
    (r'auth_|\bcse\b|subtitle|movie', 'game: cutscenes'),
    (r'menu|font|hud|pause|cursor|dialog|kigou|hankaku|zenkaku', 'game: UI/menus'),
    (r'save|memcard|\.par\b|archive|data/|/dev_|x-cell-fs|hdd0|sllz', 'core: files/streaming'),
    (r'alloc|heap|thread|mutex|sema|spurs|\bjob\b', 'core: system'),
]
SYS_AREA = {'gfx': 'engine: render (pxd/gcm)', 'spu': 'core: SPU jobs (SPURS)', 'os': 'core: system', 'fs': 'core: files/streaming',
            'audio': 'middleware: CRI (sound/video)', 'input': 'game: input', 'sysutil': 'core: system', 'net': 'network/trophy',
            'video': 'middleware: CRI (sound/video)', 'codec': 'middleware: CRI (sound/video)', 'libc': 'core: libc'}
SRC = re.compile(r'/src/([\w/.\-]+\.(?:cpp|cc|c|h|hpp|inl))|^([\w./\-]+\.(?:cpp|cc))$')
CLS = re.compile(r'^([A-Za-z_]\w{2,}(?:::[A-Za-z_]\w*)*)::[A-Za-z_~]')

def rule(rules, s):
    for pat, sub in rules:
        if re.search(pat, s, re.I): return sub
    return None

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--elf', required=True); ap.add_argument('--lift', required=True)
    ap.add_argument('--graph', required=True); ap.add_argument('--classes')
    ap.add_argument('--perf', nargs='*', default=[]); ap.add_argument('--out', required=True)
    ap.add_argument('--layers'); ap.add_argument('--seeds')
    ap.add_argument('--lib-lo', type=lambda x: int(x, 16), default=0xDDC000)
    ap.add_argument('--lib-hi', type=lambda x: int(x, 16), default=0xFC0000)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    b, segs = load_elf(a.elf)
    strs = strings_of(b, segs)
    str_va = sorted(strs)
    g = json.load(open(a.graph)); funcs = g.get('funcs', g)
    addrs = sorted(int(k, 16) for k in funcs)
    fset = set(addrs)
    print(f'{len(strs)} strings, {len(funcs)} functions', file=sys.stderr)

    # function descriptors (.opd): {entry, toc} with entry a function; the most common toc is the game's
    pairs = collections.Counter()
    wl = list(words(b, segs))
    wmap = dict(wl)
    for va, w in wl:
        if w in fset: pairs[wmap.get(va + 4)] += 1
    toc = pairs.most_common(1)[0][0]
    opd = {va: w for va, w in wl if w in fset and wmap.get(va + 4) == toc}
    # virtual tables: runs of 2+ words pointing at descriptors
    vt_of = collections.defaultdict(set); vtables = []
    run = []
    for va, w in wl + [(0, 0)]:
        if w in opd and (not run or va == run[-1][0] + 4): run.append((va, w)); continue
        if len(run) >= 2:
            vid = run[0][0]; vtables.append((vid, [opd[x] for _, x in run]))
            for _, x in run: vt_of[opd[x]].add(vid)
        run = [(va, w)] if w in opd else []
    print(f'toc {toc:#x}, {len(opd)} descriptors, {len(vtables)} vtables', file=sys.stderr)

    refs = scan_lift(a.lift)
    # per function: the strings it uses, the descriptors it takes (function pointers), the vtables it installs
    fstr = collections.defaultdict(list); fptr = collections.defaultdict(set); fvt = collections.defaultdict(set)
    vt_start = {v for v, _ in vtables}
    # TOC loads (the engine library addresses its data through r2): the word at toc+off is the address
    for f in list(refs):
        cs = refs[f]
        for c in [c for c in cs if isinstance(c, tuple)]:
            cs.discard(c)
            v = wmap.get((toc + c[1]) & 0xFFFFFFFF)
            if v is not None: cs.add(v)
    for f, cs in refs.items():
        for c in cs:
            if c in strs: fstr[f].append(strs[c])
            elif c in opd: fptr[f].add('%08X' % opd[c])
            elif c in vt_start or c + 8 in vt_start: fvt[f].add(c if c in vt_start else c + 8)

    lab = {}   # addr -> (area, how, detail)
    ffile = {}
    keys = ['%08X' % x for x in addrs]
    kidx = {k: i for i, k in enumerate(keys)}
    lib_lo, lib_hi = a.lib_lo, a.lib_hi
    region = lambda k: 'game' if int(k, 16) < lib_lo else ('lib' if int(k, 16) < lib_hi else 'tmpl')
    # 1. evidence: the source file (asserts), class names, topics of the strings, system calls, known roles
    for f, ss in fstr.items():
        files = [m.group(1) or m.group(2) for s_ in ss for m in [SRC.search(s_)] if m]
        if files:
            cpp = [x for x in files if not x.endswith(('.h', '.hpp', '.inl'))]
            if cpp: ffile[f] = cpp[0]
            lab[f] = (area_of_file((cpp or files)[0]), 'file', (cpp or files)[0]); continue
        cls = [m.group(1) for s_ in ss for m in [CLS.match(s_)] if m]
        votes = collections.Counter(x for x in (rule(TOPIC_RULES, s_) for s_ in ss + cls) if x)
        if len(votes) > 1: votes.pop('core: system', None)
        if votes:
            sub = votes.most_common(1)[0][0]
            lab[f] = (sub, 'class' if cls else 'topic', (cls[0] if cls else next(x for x in ss if rule(TOPIC_RULES, x) == sub))[:60])
    if a.classes:
        cl = json.load(open(a.classes)).get('direct', {})
        for f, areas in cl.items():
            if f not in lab and areas: lab[f] = (SYS_AREA.get(areas[0], 'core: system'), 'system', ','.join(areas))
    if a.layers:
        for f in json.load(open(a.layers)).get('gfx', []):
            if f not in lab or lab[f][1] == 'system': lab[f] = ('engine: render (pxd/gcm)', 'gfx', 'writes RSX commands')
    seeds = {}
    if a.seeds:
        for line in open(a.seeds):
            if line.strip() and not line.startswith('#'):
                f, ar, note = (line.rstrip('\n').split('\t') + ['', ''])[:3]
                seeds[f.upper().zfill(8)] = (ar, 'known', note)
    lab.update(seeds)
    for f, info in funcs.items():
        if info.get('stub_nid') is not None: lab[f] = ('system import', 'stub', '')
    n_ev = len(lab)

    # 2. the game's own sources are linked folder by folder: between two .cpp anchors of the same area the
    #    functions are that area's ('range'); between different areas, the nearer anchor's ('between')
    anch = [(kidx[k], area_of_file(f)) for k, f in ffile.items() if region(k) == 'game']
    # headers whose asserts sit in one place of the game's code are anchors too (a header used all over the
    # program -- an inline helper -- says nothing about where it is)
    hdr = collections.defaultdict(list)
    for f, (ar, how, det) in list(lab.items()):
        if how == 'file' and det.endswith(('.h', '.hpp', '.inl')) and region(f) == 'game' and f not in ffile: hdr[det].append(kidx[f])
    for h, ix in hdr.items():
        ix.sort(); lo = ix[len(ix) // 10]; hi = ix[-1 - len(ix) // 10]
        if int(keys[hi], 16) - int(keys[lo], 16) > 0x180000: continue
        anch += [(i, area_of_file(h)) for i in ix if lo <= i <= hi]
    anch.sort()
    for (i0, a0), (i1, a1) in zip(anch, anch[1:]):
        for i in range(i0 + 1, i1):
            k = keys[i]
            if k in lab: continue
            if a0 == a1: lab[k] = (a0, 'range', '')
            else: lab[k] = ((a0 if i - i0 <= i1 - i else a1), 'between', a0 + ' | ' + a1)
    if anch:
        for i in range(0, anch[0][0]): lab.setdefault(keys[i], (anch[0][1], 'between', 'start'))
        for i in range(anch[-1][0] + 1, len(keys)):
            if region(keys[i]) == 'game': lab.setdefault(keys[i], (anch[-1][1], 'between', 'end'))

    # 3. engine library and shared templates: neighbours of the same area close by, then the call graph
    def near_fill(gap=16):
        labd = [(i, lab[k][0]) for i, k in enumerate(keys) if region(k) != 'game' and k in lab and lab[k][1] in ('file', 'class', 'topic', 'system', 'gfx', 'known')]
        for (i0, s0), (i1, s1) in zip(labd, labd[1:]):
            if s0 != s1 or i1 - i0 > gap: continue
            for i in range(i0 + 1, i1):
                if keys[i] not in lab: lab[keys[i]] = (s0, 'near', keys[i0])
    near_fill()
    callers = collections.defaultdict(set)
    for f, info in funcs.items():
        for c in info['callees']: callers[c].add(f)
    hub = {f for f, cs in callers.items() if len(cs) >= 40}
    for f in hub:
        if f not in lab: lab[f] = ('shared utility', 'hub', '%d callers' % len(callers[f]))
    for vid, meths in vtables:     # a class's methods share an area
        ms = ['%08X' % m for m in meths]
        v = collections.Counter(lab[m][0] for m in ms if m in lab and lab[m][1] not in ('stub', 'hub', 'between'))
        if v and v.most_common(1)[0][1] * 2 > sum(v.values()):
            sub = v.most_common(1)[0][0]
            for m in ms:
                if m not in lab: lab[m] = (sub, 'vtable', '%08X' % vid)
    for it in range(4):
        new = {}
        for f, info in funcs.items():
            if f in lab: continue
            # a template/inline function belongs to whoever uses it; library code also to what it calls
            nb = [c for c in callers.get(f, ()) if c not in hub]
            if region(f) == 'lib': nb += [c for c in info['callees'] if c not in hub] + list(fptr.get(f, ()))
            v = collections.Counter(lab[x][0] for x in nb if x in lab and lab[x][0] not in ('system import', 'shared utility'))
            if v:
                sub, n = v.most_common(1)[0]
                if n >= 2 and n * 3 >= sum(v.values()) * 2 or len(v) == 1: new[f] = (sub, 'graph', '%d/%d' % (n, sum(v.values())))
        if not new: break
        lab.update(new)
    for k in keys:
        if k not in lab: lab[k] = ({'lib': 'engine library (unclassified)', 'tmpl': 'templates/inline (unclassified)'}.get(region(k), 'unknown'), '-', '')

    # ---- profile
    self_s = collections.Counter(); incl_s = collections.Counter(); host_s = collections.Counter(); total = 0
    SYM = re.compile(r'func_([0-9A-F]{8})')
    for p in a.perf:
        chain = []
        def flush():
            nonlocal total
            if not chain: return
            total += 1
            m = SYM.search(chain[0])
            if m: self_s[m.group(1)] += 1
            else: host_s[host_kind(chain[0])] += 1
            for x in {m.group(1) for s in chain for m in [SYM.search(s)] if m}: incl_s[x] += 1
        for line in open(p, errors='replace'):
            t = line.rstrip('\n')
            if not t.strip():
                flush(); chain = []; continue
            if t.startswith(('\t', ' ' * 4)) and chain is not None and (t.startswith('\t') or t.startswith('     ')):
                parts = t.split(None, 1)
                if len(parts) == 2: chain.append(parts[1])
                continue
            # a header line: "tid sym" (no chain) or "tid" (chain follows)
            parts = t.split(None, 2)
            if len(parts) >= 2 and not parts[1].strip().isdigit() or len(parts) == 3:
                flush(); chain = [parts[-1]]; flush(); chain = []
            else:
                flush(); chain = []
        flush()

    # ---- outputs
    sub_n = collections.Counter(); sub_lines = collections.Counter(); sub_self = collections.Counter(); sub_incl = collections.Counter()
    how_n = collections.Counter()
    rows = []
    for k in keys:
        s, how, det = lab.get(k, ('unknown', '-', ''))
        ln = funcs[k].get('lines', 0)
        sub_n[s] += 1; sub_lines[s] += ln; sub_self[s] += self_s[k]; how_n[how] += 1
        rows.append((k, s, how, re.sub(r'[\t\n\r]', ' ', det), ffile.get(k, ''), ln, self_s[k], incl_s[k]))
    with open(os.path.join(a.out, 'functions.tsv'), 'w') as o:
        o.write('addr\tsubsystem\tevidence\tdetail\tsource_file\tlines\tself_samples\tincl_samples\n')
        for r in rows: o.write('\t'.join(map(str, r)) + '\n')
    files = collections.defaultdict(list)
    for k, f in ffile.items(): files[f].append(int(k, 16))
    with open(os.path.join(a.out, 'files.tsv'), 'w') as o:
        o.write('source_file\tsubsystem\tfunctions\tfirst\tlast\tself_samples\n')
        for f, xs in sorted(files.items(), key=lambda t: min(t[1])):
            ks = ['%08X' % x for x in xs]
            o.write('%s\t%s\t%d\t%08X\t%08X\t%d\n' % (f, area_of_file(f), len(xs), min(xs), max(xs), sum(self_s[k] for k in ks)))
    with open(os.path.join(a.out, 'vtables.tsv'), 'w') as o:
        for vid, ms in vtables:
            o.write('%08X\t%d\t%s\n' % (vid, len(ms), ' '.join('%08X' % m for m in ms)))
    rep = {'strings': len(strs), 'functions': len(keys), 'labelled_by_evidence': n_ev, 'vtables': len(vtables),
           'descriptors': len(opd), 'evidence': dict(how_n), 'samples_total': total,
           'samples_game': sum(self_s.values()), 'host': dict(host_s.most_common(30)),
           'subsystems': {s: {'functions': sub_n[s], 'lines': sub_lines[s], 'self_samples': sub_self[s]} for s in sub_n}}
    json.dump(rep, open(os.path.join(a.out, 'summary.json'), 'w'), indent=1)
    print(json.dumps({k: v for k, v in rep.items() if k != 'subsystems'}, indent=1))
    tot = max(1, total)
    for s in sorted(sub_n, key=lambda s: -sub_self[s]):
        print('%-20s %6d funcs %8d lines  self %5.1f%%' % (s, sub_n[s], sub_lines[s], 100.0 * sub_self[s] / tot))

def host_kind(sym):
    s = sym.strip()
    if s.startswith('spu_') or '_spu_func_' in s: return 'SPU code (lifted)'
    if s.startswith(('gs_', 't5_', 'cmd', 'gsh_', 'dsj', 'nj_', 'nc_', 'spu_nj', 'pxn_')): return 'native jobs/GS/chain'
    if s.startswith(('radv_', 'vk', 'ac_', 'si_', 'amdgpu', 'ws_')) or 'radv' in s: return 'GPU driver'
    if s.startswith('[') or s.startswith('0x') or s == '[unknown]': return 'unknown/kernel'
    if s.startswith(('__', 'mem', 'str', 'pthread', 'malloc', 'free')): return 'libc'
    return 'host engine'

if __name__ == '__main__':
    main()
