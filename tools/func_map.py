#!/usr/bin/env python3
"""A rough map of a title's code: what each function is for, and how sure the map is.

    func_map.py --eboot EBOOT.elf --functions EBOOT.functions.json --imports EBOOT.imports.json
                [--spu-images DIR] [--toc 0x...] --out funcmap.tsv

Reads the PPU code itself (the EBOOT, not the lifted C): for every function its calls (bl), the
firmware imports it calls (import stubs, by library and NID), and the strings it points to
(lis+addi/ori pairs and TOC loads). Categories come from evidence, and the evidence sets the
confidence:

    high    calls a firmware library whose purpose is clear (cellGcmSys = render, cellAudio = audio,
            cellFs = files, cellPad = input, ...), or an SPU program with a telling name
    medium  1 call away from high evidence (all its classified callees, or all its callers, agree),
            or a string that names a subsystem ("effect/", "motion/", ".snd", "collision")
    weak    2 calls away, or one weaker string hint
    -       nothing to go on ("unknown"; most of a big title ends here, and that is fine)

Labels are a subsystem, not a name: "render" says the function is on the drawing side, not what
it draws. Output: one line per function (TSV: name, start, end, category, confidence, reason),
plus a summary on stdout. tools/perf_by_category.py sums a perf report by these categories."""
import argparse, collections, json, os, re, struct, sys

# ---- evidence tables --------------------------------------------------------------------------
LIB_CAT = {
    'cellGcmSys': 'render', 'cellResc': 'render', 'cellVideoOut': 'render', 'cellSysutilAvconfExt': 'render',
    'cellAudio': 'audio', 'cellMSAudio': 'audio', 'cellSnd3': 'audio', 'cellSoundSynth2': 'audio', 'cellAdec': 'audio',
    'cellSail': 'video playback', 'cellPamf': 'video playback', 'cellVdec': 'video playback', 'cellVpost': 'video playback',
    'cellDmux': 'video playback',
    'sys_fs': 'files', 'cellFs': 'files', 'cellGame': 'files', 'cellSysCache': 'files',
    'sys_io': 'input', 'cellPad': 'input', 'cellKb': 'input', 'cellMouse': 'input',
    'cellSpurs': 'SPU jobs', 'cellSpursJq': 'SPU jobs', 'cellSync': 'threads/sync',
    'sysPrxForUser': 'threads/sync', 'cellSysmodule': 'system',
    'cellSysutil': 'system', 'cellSaveData': 'save data',
    'cellHttp': 'network', 'cellHttpUtil': 'network', 'cellSsl': 'network', 'sys_net': 'network',
    'cellNetCtl': 'network', 'sceNp': 'network', 'sceNpTrophy': 'trophies',
    'cellFont': 'text/fonts', 'cellFontFT': 'text/fonts', 'cellL10n': 'text/fonts',
}
# sysPrxForUser is a grab bag: these of its functions say more than "threads"
NAME_CAT = [
    (r'^sys_spu_|^sys_raw_spu', 'SPU jobs'), (r'printf|_puts|console', 'debug output'),
    (r'^cellSysutil.*SaveData|^cellSaveData', 'save data'), (r'^cellSysutil.*(Msg|Dialog|Osk)', 'system UI'),
    (r'^cellGcm', 'render'),
]
# strings: (regex, category, confidence)
STR_CAT = [
    (r'(?i)\.(snd|at3|mp3|wav|sxd|vag|msf|bnk|adx|aix|acb|awb|hca)\b|sound|\bse_|voice|bgm|audio|ahx|adxsj|criatom|criaudio', 'audio', 'medium'),
    (r'(?i)effect|particle|\.mep\b|\.par\b.*(ptc|eff)', 'effects', 'medium'),
    (r'(?i)motion|anim|\.mot\b|skeleton|bone', 'animation', 'medium'),
    (r'(?i)collision|\bhit\b|havok|physics|rigid|ragdoll', 'physics', 'medium'),
    (r'(?i)shader|texture|\.dds\b|\.gtf\b|render|draw|light|shadow|camera', 'render', 'weak'),
    (r'(?i)\b(ai|enemy|zombie|npc|boss)\b', 'AI/characters', 'weak'),
    (r'(?i)script|event|mission|scenario|stage|quest', 'game logic', 'weak'),
    (r'(?i)\bui\b|menu|hud|2d|sprite|font|text', 'UI', 'weak'),
    (r'(?i)save|load|install|\.bin\b|\.par\b|dev_hdd|dev_bdvd|/data/', 'files', 'weak'),
    (r'(?i)assert|error|failed|warning|%s|%d', 'debug output', 'weak'),
]
SPU_NAME_CAT = [
    (r'(?i)\bgs_|geom|edge|skin|vertex|cull', 'render (SPU geometry)'),
    (r'(?i)snd|sound|audio|mixer|multistream|fmod|cri', 'audio (SPU)'),
    (r'(?i)havok|phys|collide|rigid', 'physics (SPU)'),
    (r'(?i)anim|motion', 'animation (SPU)'),
    (r'(?i)decode|vdec|adec|sail|pamf|movie|bink|sofdec', 'video playback (SPU)'),
    (r'(?i)spurs|kernel|policy|taskset|jobchain|jm2', 'SPU runtime'),
]

# ---- ELF reading ------------------------------------------------------------------------------
class Elf:
    def __init__(self, path):
        self.d = open(path, 'rb').read()
        d = self.d
        phoff = struct.unpack('>Q', d[0x20:0x28])[0]; n = struct.unpack('>H', d[0x38:0x3A])[0]
        self.segs = []
        for i in range(n):
            o = phoff + i * 0x38
            t, fl, off, va, pa, fs, ms, al = struct.unpack('>IIQQQQQQ', d[o:o + 0x38])
            if t == 1 and fs:
                self.segs.append((va, va + fs, off, fl))
        self.entry = struct.unpack('>Q', d[0x18:0x20])[0]
    def off(self, ea):
        for va, end, off, fl in self.segs:
            if va <= ea < end: return off + ea - va
        return None
    def u32(self, ea):
        o = self.off(ea)
        return struct.unpack('>I', self.d[o:o + 4])[0] if o is not None and o + 4 <= len(self.d) else None
    def cstr(self, ea, maxlen=96):
        o = self.off(ea)
        if o is None: return None
        s = self.d[o:o + maxlen]
        z = s.find(b'\0')
        if z < 4: return None
        s = s[:z]
        if not all(32 <= c < 127 or c in (9, 10) for c in s): return None
        if sum(c.isalpha() for c in s.decode('latin1')) < 3: return None
        return s.decode('latin1')

def sext16(v): return v - 0x10000 if v & 0x8000 else v

def scan_function(elf, start, end, toc):
    """calls (bl targets), strings referenced. Register values are followed through lis, TOC loads
    (lwz/ld off(r2): the pointer stored there) and addi/ori on a known value, so a string reached as
    <base from the TOC> + offset is found too; a bl or a branch forgets them (calls clobber)."""
    calls, strs = set(), set()
    val = {}
    gcm = [0]
    def note(v):
        if v and 0x10000 <= v < 0xF0000000:
            st = elf.cstr(v)
            if st: strs.add(st)
    for ea in range(start, end, 4):
        w = elf.u32(ea)
        if w is None: break
        op = w >> 26
        if op == 18:                                           # b / bl
            if w & 1:
                li = w & 0x03FFFFFC
                if li & 0x02000000: li -= 0x04000000
                calls.add((li if w & 2 else ea + li) & 0xFFFFFFFF)
                for r in (3, 4, 5, 6, 7, 8, 9, 10, 11, 12): val.pop(r, None)
            continue
        rt, ra, imm = (w >> 21) & 31, (w >> 16) & 31, w & 0xFFFF
        if op == 15:                                           # addis rt, ra, imm (lis when ra = 0)
            v = (imm << 16) if ra == 0 else (val[ra] + (sext16(imm) << 16) if ra in val else None)
            if v is None: val.pop(rt, None)
            else: val[rt] = v & 0xFFFFFFFF
            continue
        if op == 14:                                           # addi rt, ra, imm (li when ra = 0)
            if ra == 0:
                val[rt] = sext16(imm) & 0xFFFFFFFF; continue
            if ra in val:
                v = (val[ra] + sext16(imm)) & 0xFFFFFFFF; val[rt] = v; note(v)
            elif ra == 2 and toc:
                note((toc + sext16(imm)) & 0xFFFFFFFF); val.pop(rt, None)
            else: val.pop(rt, None)
            continue
        if op == 24:                                           # ori ra, rs, imm
            rs = rt
            if rs in val:
                v = val[rs] | imm; val[ra] = v; note(v)
            else: val.pop(ra, None)
            continue
        if op in (32, 58):                                     # lwz / ld rt, off(ra)
            off = sext16(imm & ~3) if op == 58 else sext16(imm)
            base = toc if ra == 2 else val.get(ra)
            if base:
                p = elf.u32((base + off + (4 if op == 58 else 0)) & 0xFFFFFFFF)   # ld: the low word
                if p: val[rt] = p; note(p)
                else: val.pop(rt, None)
            else: val.pop(rt, None)
            continue
        if op == 31 and ((w >> 1) & 0x3FF) == 444 and rt == ((w >> 11) & 31):   # mr ra, rs
            if rt in val: val[ra] = val[rt]
            else: val.pop(ra, None)
            continue
        if op in (36, 37) and rt in val:                       # stw / stwu of a known value
            v = val[rt]
            # an RSX command header: count << 18 | subchannel << 13 | method, count 1..32, a
            # method of the 3D engine (NV4097, 0x0100..0x1FFC) -- what libgcm_cmd's inlined
            # cellGcmSet* write into the command buffer
            n, m = (v >> 18) & 0x7FF, v & 0x1FFC
            if not (v & 0xE0000003) and 1 <= n <= 32 and 0x100 <= m and not (v & 0xE000) and (v & 0xFFFF) == m:
                gcm[0] += 1
        if op not in (36, 37, 38, 39, 44, 45, 52, 53, 54, 55, 62):            # stores keep registers
            val.pop(rt, None)
    return calls, strs, gcm[0]

# ---- the map ----------------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--eboot', required=True); ap.add_argument('--functions', required=True)
    ap.add_argument('--imports', required=True); ap.add_argument('--spu-images')
    ap.add_argument('--toc', type=lambda x: int(x, 0)); ap.add_argument('--out', required=True)
    ap.add_argument('--prefix', default='func_', help='lifted symbol prefix (func_%%08X)')
    a = ap.parse_args()
    elf = Elf(a.eboot)
    funcs = []
    for f in json.load(open(a.functions)):
        s, e = int(f['start'], 16), int(f['end'], 16)
        if e > s: funcs.append((s, e))
    funcs.sort()
    toc = a.toc
    if toc is None:
        j = json.load(open(a.functions))
        t = [x.get('toc') for x in j if x.get('toc')]
        toc = int(collections.Counter(t).most_common(1)[0][0], 16) if t else 0

    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'engine', 'tools'))
    try:
        import nid_database
        db = nid_database.get_default_db()
    except Exception:
        db = None
    stub = {}                                                  # stub EA -> (library, name)
    for x in json.load(open(a.imports)):
        nid = int(x['nid'], 16)
        nm = (db.lookup_nid(nid) or (None, None))[1] if db else None
        stub[int(x['stub'], 16)] = (x['library'], nm or f"nid_{nid:08X}")

    info = {}                                                  # start -> dict
    for s, e in funcs:
        calls, strs, gcm = scan_function(elf, s, e, toc)
        info[s] = {'end': e, 'calls': calls, 'strs': strs, 'gcm': gcm, 'cat': None, 'conf': None, 'why': ''}
    starts = set(info)
    callers = collections.defaultdict(set)
    for s, f in info.items():
        for c in f['calls']:
            if c in starts: callers[c].add(s)

    RANK = {'high': 3, 'medium': 2, 'weak': 1}
    def setc(s, cat, conf, why):
        f = info[s]
        if f['conf'] is None or RANK[conf] > RANK[f['conf']]:
            f['cat'], f['conf'], f['why'] = cat, conf, why

    # 1. firmware imports (high)
    for s, f in info.items():
        if s in stub:                                          # the stub itself
            lib, nm = stub[s]; setc(s, 'firmware stub', 'high', f'{lib}.{nm}')
            continue
        hits = collections.Counter(); names = {}
        for c in f['calls']:
            if c in stub:
                lib, nm = stub[c]
                cat = next((ct for rx, ct in NAME_CAT if re.search(rx, nm)), LIB_CAT.get(lib))
                if cat:
                    hits[cat] += 1; names.setdefault(cat, f'{lib}.{nm}')
        if hits:
            cat, n = hits.most_common(1)[0]
            setc(s, cat, 'high', f'calls {names[cat]}' + (f' (+{sum(hits.values()) - 1} more)' if sum(hits.values()) > 1 else ''))
    # 1b. RSX command headers written inline (high with 3+, medium with 1-2)
    for s, f in info.items():
        if f['gcm'] >= 3: setc(s, 'render', 'high', f"writes {f['gcm']} RSX command headers")
        elif f['gcm']: setc(s, 'render', 'medium', f"writes {f['gcm']} RSX command header(s)")
    # 2. strings (medium / weak)
    for s, f in info.items():
        for st in sorted(f['strs']):
            for rx, cat, conf in STR_CAT:
                if re.search(rx, st):
                    setc(s, cat, conf, f'string "{st[:48]}"'); break
    # 3. the call graph, majority vote, three rounds of falling confidence. Generic labels (every
    # function locks a mutex and prints) do not spread.
    NOSPREAD = {'firmware stub', 'debug output', 'threads/sync', 'system'}
    for rnd, conf in ((1, 'medium'), (2, 'weak'), (3, 'weak')):
        known = {s: f['cat'] for s, f in info.items() if f['cat'] and f['cat'] not in NOSPREAD}
        for s, f in info.items():
            if f['conf'] is not None and f['cat'] not in NOSPREAD: continue
            votes = collections.Counter()
            ce = [known[c] for c in f['calls'] if c in known and c != s]
            cr = [known[c] for c in callers.get(s, ()) if c in known and c != s]
            for c in ce: votes[c] += 1
            for c in cr: votes[c] += 1
            n = len(ce) + len(cr)
            if not n: continue
            cat, k = votes.most_common(1)[0]
            if k * 10 >= n * 7 and (n >= 2 or conf == 'weak'):
                setc(s, cat, conf, f'{k} of {n} classified neighbours (callees {len(ce)}, callers {len(cr)}) are {cat}')

    # SPU programs: one category per image, from the names inside it
    spu_rows = []
    if a.spu_images and os.path.isdir(a.spu_images):
        for fn in sorted(os.listdir(a.spu_images)):
            if not fn.endswith('.elf'): continue
            data = open(os.path.join(a.spu_images, fn), 'rb').read()
            names = [m.decode() for m in re.findall(rb'[\w./-]{4,}\.elf|[A-Za-z_]{6,}', data)][:400]
            elfname = next((n for n in names if n.endswith('.elf')), '')
            cat, conf, why = 'unknown', '-', ''
            for rx, c in SPU_NAME_CAT:
                hit = next((n for n in ([elfname] if elfname else []) + names if re.search(rx, n)), None)
                if hit:
                    cat, conf, why = c, ('high' if hit == elfname else 'medium'), f'name "{hit[:48]}"'; break
            spu_rows.append((fn[:-4], cat, conf, why or (f'"{elfname}"' if elfname else '')))

    with open(a.out, 'w') as o:
        o.write('name\tstart\tend\tcategory\tconfidence\treason\n')
        for s in sorted(info):
            f = info[s]
            o.write(f"{a.prefix}{s:08X}\t0x{s:08X}\t0x{f['end']:08X}\t{f['cat'] or 'unknown'}\t{f['conf'] or '-'}\t{f['why']}\n")
        for img, cat, conf, why in spu_rows:
            o.write(f"{img}_*\t-\t-\t{cat}\t{conf}\t{why}\n")
    # summary
    by = collections.Counter((f['cat'] or 'unknown', f['conf'] or '-') for f in info.values())
    tot = len(info)
    print(f'{tot} PPU functions -> {a.out}')
    cats = collections.Counter(f['cat'] or 'unknown' for f in info.values())
    for c, n in cats.most_common():
        parts = ' '.join(f"{k}:{by[(c, k)]}" for k in ('high', 'medium', 'weak') if by[(c, k)])
        print(f'  {c:22s} {n:6d}  {parts}')
    for img, cat, conf, why in spu_rows:
        print(f'  SPU {img}: {cat} ({conf}) {why}')

main()
