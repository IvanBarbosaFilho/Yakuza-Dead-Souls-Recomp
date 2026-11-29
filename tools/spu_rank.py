#!/usr/bin/env python3
"""Rank the hot lifted SPU functions of a profile by what their code does -- "worth rewriting by hand?".

    spu_rank.py <perf.data> [--images DIR] [--top 25] [--perf perf]

For every lifted SPU symbol in the profile (spu_NNNN_at_<EA>_spu_func_<ADDR>, dsjX_spu_func_<ADDR>,
libsre_*_spu_func_<ADDR>) it disassembles the original SPU code of that chunk (from ADDR to the next
lifted chunk of the same image) and sorts the instructions into:
    fvec   floating-point vector math (fa fm fma fms fnms frest frsqest fi, conversions)
    ivec   integer / byte vector math (absdb avgb sumb mpy* a sf ah sfh and or xor cg bg clgt* cgt* ceq* selb ...)
    perm   shuffles and shifts that move data around (shufb rotq* shlq* rot* shl* fsm* gb*)
    mem    local-store loads and stores (lqd lqx lqa lqr stqd stqx stqa stqr)
    dma    channel I/O (rdch wrch rchcnt) -- the SPU talking to the outside
    br     branches, calls and hints
The score is (fvec + ivec + perm/2) / all, minus dma and branches: arithmetic-heavy straight-line code
(a pixel or vertex kernel) scores high; control code, DMA loops and dispatchers score low. It is a
first sort, not a verdict: read the top ones before rewriting anything.
SPU images: --images (default: the Dead Souls lift's spu/images). Firmware (libsre) and relocatable
jobs are classified by name only (their code is not in those ELFs)."""
import argparse, collections, os, re, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'engine', 'tools'))
from spu_disasm import spu_decode   # noqa: E402

FVEC = set('fa fs fm fma fms fnms frest frsqest fi fcgt fceq fcmgt fcmeq csflt cuflt cflts cfltu fesd frds dfa dfs dfm dfma'.split())
PERM = set('shufb rotqby rotqbyi rotqbii rotqbi rotqmby rotqmbyi rotqmbi rotqmbii shlqby shlqbyi shlqbi shlqbii '
           'rot roti rotm rotmi rotma rotmai roth rothi rothm rothmi rotmah rotmahi shl shli shlh shlhi '
           'fsm fsmb fsmh fsmbi gb gbb gbh cbd cbx chd chx cwd cwx cdd cdx'.split())
MEM = set('lqd lqx lqa lqr stqd stqx stqa stqr'.split())
DMA = set('rdch wrch rchcnt'.split())
BR = set('br bra brsl brasl bi bisl biz binz bihz bihnz brz brnz brhz brhnz hbr hbra hbrr iret bisled'.split())
NONIVEC = FVEC | PERM | MEM | DMA | BR | set('nop lnop stop stopd il ilh ilhu ila iohl sync dsync mfspr mtspr fscrrd fscrwr'.split())

def load_images(d):
    imgs = {}
    for fn in os.listdir(d):
        if not fn.endswith('.elf'): continue
        data = open(os.path.join(d, fn), 'rb').read()
        phoff = struct.unpack('>I', data[0x1c:0x20])[0]; n = struct.unpack('>H', data[0x2c:0x2e])[0]
        segs = []
        for i in range(n):
            o = phoff + i * 32
            t, off, va, pa, fs, ms, fl, al = struct.unpack('>8I', data[o:o + 32])
            if t == 1 and fs: segs.append((va, off, fs, fl))
        imgs[fn[:-4]] = (data, segs)
    return imgs

def word(img, a):
    data, segs = img
    for va, off, fs, fl in segs:
        if va <= a < va + fs:
            return struct.unpack('>I', data[off + a - va: off + a - va + 4])[0]
    return None

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('data'); ap.add_argument('--images', default='/mnt/SSD/PS3/deadsouls/lift/spu/images')
    ap.add_argument('--top', type=int, default=25); ap.add_argument('--perf', default='perf')
    a = ap.parse_args()
    rep = subprocess.run([a.perf, 'report', '-i', a.data, '--no-children', '--sort', 'sym', '--stdio'],
                         capture_output=True, text=True, errors='replace').stdout
    hot = []
    for line in rep.splitlines():
        m = re.match(r'\s*([\d.]+)%\s+\[\.\]\s+(\S+)', line)
        if m: hot.append((float(m.group(1)), m.group(2)))
    imgs = load_images(a.images)
    # every lifted chunk start per image, to bound each chunk
    starts = collections.defaultdict(set)
    for pct, sym in hot:
        m = re.match(r'(spu_\d{4}_at_[0-9A-F]+)_spu_func_([0-9A-F]+)', sym)
        if m: starts[m.group(1)].add(int(m.group(2), 16))
    for img in list(starts):
        src = os.path.join(os.path.dirname(a.images), img, 'spu_recomp.c')
        if os.path.exists(src):
            for m in re.finditer(r'^void ' + img + r'_spu_func_([0-9A-F]+)\(', open(src, errors='replace').read(), re.M):
                starts[img].add(int(m.group(1), 16))
    rows = []
    for pct, sym in hot:
        m = re.match(r'(spu_\d{4}_at_[0-9A-F]+)_spu_func_([0-9A-F]+)', sym)
        if not m:
            if re.match(r'(dsj[a-f]|libsre_\w+)_spu_func_', sym):
                rows.append((pct, sym, None, 'firmware / relocatable job (code not in the images)'))
            continue
        img, addr = m.group(1), int(m.group(2), 16)
        if img not in imgs: continue
        nxt = min([s for s in starts[img] if s > addr] + [addr + 0x400])
        c = collections.Counter(); n = 0
        for x in range(addr, min(nxt, addr + 0x2000), 4):
            w = word(imgs[img], x)
            if w is None: break
            mn = (getattr(spu_decode(w, x), 'mnemonic', None) or '?').split()[0]
            n += 1
            if mn in FVEC: c['fvec'] += 1
            elif mn in PERM: c['perm'] += 1
            elif mn in MEM: c['mem'] += 1
            elif mn in DMA: c['dma'] += 1
            elif mn in BR: c['br'] += 1
            elif mn not in NONIVEC: c['ivec'] += 1
            else: c['other'] += 1
        if not n: continue
        sh = {k: c[k] * 100 // n for k in ('fvec', 'ivec', 'perm', 'mem', 'dma', 'br')}
        score = int((c['fvec'] + c['ivec'] + c['perm'] / 2 - 2 * c['dma'] - c['br']) * 100 // n)
        rows.append((pct, sym, (n, sh, score), None))
    print(f'{"%":>6} {"score":>5} {"insns":>5}  fvec ivec perm  mem  dma   br  symbol')
    shown = 0
    for pct, sym, info, note in rows:
        if shown >= a.top: break
        shown += 1
        if info is None:
            print(f'{pct:6.2f} {"-":>5} {"-":>5}  {note:40s}  {sym}'); continue
        n, sh, score = info
        print(f'{pct:6.2f} {score:5d} {n:5d}  {sh["fvec"]:4d} {sh["ivec"]:4d} {sh["perm"]:4d} {sh["mem"]:4d} '
              f'{sh["dma"]:4d} {sh["br"]:4d}  {sym}')

main()
