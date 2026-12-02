"""Classify a lifted module's system imports by area and mark the functions at the hardware boundary.
   usage: classify.py <graph.json> <engine dir> <out dir>
   Areas: what a PC port must REPLACE (gfx = the RSX through libgcm, spu = the SPUs/SPURS) versus what the engine
   already implements natively on the PC (os, fs, input, audio, sysutil, codec, libc, net)."""
import collections, json, os, re, sys
sys.path.insert(0, os.path.dirname(__file__))
import nids, elf_imports

LIB_AREA = {  # the import table's library -> area
    'cellGcmSys': 'gfx', 'cellSysutilAvconfExt': 'gfx',
    'cellSpurs': 'spu', 'cellSpursJq': 'spu', 'cellSync': 'spu',
    'sys_fs': 'fs', 'cellAudio': 'audio', 'sys_io': 'input',
    'cellSysutil': 'sysutil', 'cellGame': 'sysutil', 'cellSysmodule': 'sysutil', 'sceNpTrophy': 'sysutil',
    'sceNp': 'net', 'cellHttp': 'net', 'cellHttpUtil': 'net', 'sys_net': 'net', 'cellNetCtl': 'net', 'cellSsl': 'net',
    'cellSail': 'video', 'cellPamf': 'video', 'cellVpost': 'video',
    'sysPrxForUser': 'os',
}

AREAS = [  # (area, replace?, name regex)
    ('gfx',     True,  r'^_?cellGcm|^cellResc|^cellVideoOut|^_cellGcm'),
    ('video',   False, r'^cellSail|^cellPamf|^cellVpost'),
    ('spu',     True,  r'^cellSpurs|^_cellSpurs|^sys_spu|^sys_raw_spu|^_sys_spu|^cellSync|^_cellSync'),
    ('fs',      False, r'^cellFs|^sys_fs'),
    ('audio',   False, r'^cellAudio|^cellSurMixer|^cellMSAudio|^cellSnd|^cellMic|^cellAdec'),
    ('input',   False, r'^cellPad|^cellKb|^cellMouse|^cellGem|^cellCamera'),
    ('sysutil', False, r'^cellSysutil|^cellSaveData|^cellMsgDialog|^cellGame|^cellUserInfo|^cellOskDialog|^cellWebBrowser|^cellScreenShot|^cellVideoUpload|^cellPhotoDecode|^cellSysmodule|^cellSearch|^cellRtc|^cellSysCache|^cellDiscGame|^cellHddGame|^cellNetCtl|^cellSubDisplay'),
    ('net',     False, r'^sceNp|^cellNet|^cellHttp|^cellSsl|^sys_net|^socket|^cellNetCtl'),
    ('codec',   False, r'^cellPngDec|^cellJpgDec|^cellGifDec|^cellVdec|^cellPamf|^cellDmux|^cellFont|^cellL10n|^cellSail|^cellAtrac'),
    ('os',      False, r'^sys_|^_sys_(ppu|process|lwmutex|lwcond|mutex|cond|event|semaphore|timer|time|memory|mmapper|prx|tty|interrupt|heap|spinlock|rwlock|initialize|game|lv2)'),
    ('libc',    False, r'^_sys_|^std|^__|^_'),
]

def area_of(name):
    for a, _, rx in AREAS:
        if re.search(rx, name): return a
    return 'other'

def main(graph, engine, out, eboot=None):
    g = json.load(open(graph))
    t = nids.table([engine])
    stubs = {a: f['stub_nid'] for a, f in g.items() if 'stub_nid' in f}
    sname = {a: t.get(n, 'NID_%08X' % n) for a, n in stubs.items()}
    libs = elf_imports.load(eboot) if eboot else {}
    slib = {a: libs.get(n, '?') for a, n in stubs.items()}
    sarea = {a: LIB_AREA.get(slib[a]) or area_of(sname[a]) for a in stubs}
    for a in stubs:
        if sname[a].startswith('NID_'): sname[a] = slib[a] + ':' + sname[a]
    callers = collections.defaultdict(set)
    for a, f in g.items():
        for c in f['callees']: callers[c].add(a)
    # per function: the areas it calls directly
    direct = {}
    for a, f in g.items():
        if a in stubs: continue
        ar = sorted({sarea[c] for c in f['callees'] if c in stubs})
        if ar: direct[a] = ar
    replace = {a for a, r, _ in AREAS if r}
    boundary = {a: ar for a, ar in direct.items() if set(ar) & replace}
    # report
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'imports.tsv'), 'w') as f:
        f.write('stub\tnid\tlibrary\tname\tarea\tcallers\n')
        for a in sorted(stubs, key=lambda a: (sarea[a], sname[a])):
            f.write('%s\t%08X\t%s\t%s\t%s\t%d\n' % (a, stubs[a], slib[a], sname[a], sarea[a], len(callers[a])))
    with open(os.path.join(out, 'boundary.tsv'), 'w') as f:
        f.write('func\tareas\tlines\tcallers\tsys_calls\n')
        for a in sorted(boundary, key=lambda a: (-len(callers[a]), a)):
            fs = g[a]
            f.write('%s\t%s\t%d\t%d\t%s\n' % (a, ','.join(boundary[a]), fs['lines'], len(callers[a]),
                    ' '.join(sorted({sname[c] for c in fs['callees'] if c in stubs and sarea[c] in replace}))))
    json.dump({'direct': direct, 'sname': sname, 'sarea': sarea}, open(os.path.join(out, 'classes.json'), 'w'))
    # summary
    by_area = collections.Counter(sarea.values())
    named = sum(1 for n in sname.values() if not n.startswith('NID_'))
    print(f'{len(stubs)} system functions imported ({named} named):', ', '.join(f'{a} {n}' for a, n in by_area.most_common()))
    fa = collections.Counter(a for ar in direct.values() for a in ar)
    print(f'{len(g) - len(stubs)} game functions; {len(direct)} call the system directly:', ', '.join(f'{a} {n}' for a, n in fa.most_common()))
    print(f'hardware boundary (gfx/spu): {len(boundary)} functions, {sum(g[a]["lines"] for a in boundary)} lifted lines')
    unk = sorted(n for n in sname.values() if 'NID_' in n)
    if unk: print('unnamed:', ' '.join(unk[:40]), '...' if len(unk) > 40 else '')

if __name__ == '__main__':
    main(*sys.argv[1:5])
