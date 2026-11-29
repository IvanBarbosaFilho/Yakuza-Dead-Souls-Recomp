#!/usr/bin/env python3
"""Compare the frames two runs dumped (tools/bench.sh -f <dir>: fNNNNN.ppm every 60 frames).

    framediff.py <reference dir> <test dir> [--out <dir for diff images>] [--thresh 8]

Frames are paired by number. For each pair: the mean absolute difference per channel, the share of
pixels that differ by more than --thresh in any channel, and PSNR. With --out, a PNG per pair: the
test frame on the left, the differences (amplified x4) on the right. Needs numpy and pillow:
    nix-shell -p "python3.withPackages(p: [p.numpy p.pillow])" --run "python3 tools/framediff.py a b"
A run is not frame-exact with another (timing differs), so compare the menu or a static screen and
read the numbers as "same picture" (a few % of pixels, small mean) vs "different picture"."""
import argparse, os, re, sys
import numpy as np

def read_ppm(path):
    with open(path, 'rb') as f:
        data = f.read()
    m = re.match(rb'P6\s+(\d+)\s+(\d+)\s+(\d+)\s', data)
    if not m:
        raise ValueError(f'{path}: not a P6 PPM')
    w, h = int(m.group(1)), int(m.group(2))
    return np.frombuffer(data, np.uint8, w * h * 3, m.end()).reshape(h, w, 3)

def frames(d):
    out = {}
    for n in os.listdir(d):
        m = re.match(r'f(\d+)\.ppm$', n)
        if m:
            out[int(m.group(1))] = os.path.join(d, n)
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ref'); ap.add_argument('test')
    ap.add_argument('--out'); ap.add_argument('--thresh', type=int, default=8)
    a = ap.parse_args()
    fa, fb = frames(a.ref), frames(a.test)
    common = sorted(set(fa) & set(fb))
    if not common:
        sys.exit(f'no frames with the same number ({len(fa)} vs {len(fb)} frames)')
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        from PIL import Image
    print(f'{"frame":>6} {"mean":>6} {"changed%":>9} {"psnr":>6}')
    tot = []
    for n in common:
        x, y = read_ppm(fa[n]).astype(np.int16), read_ppm(fb[n]).astype(np.int16)
        if x.shape != y.shape:
            print(f'{n:6d} size differs {x.shape} vs {y.shape}'); continue
        d = np.abs(x - y)
        mean = float(d.mean())
        changed = float((d.max(axis=2) > a.thresh).mean() * 100)
        mse = float((d.astype(np.float64) ** 2).mean())
        psnr = 99.0 if mse == 0 else 10 * np.log10(255 * 255 / mse)
        tot.append((mean, changed, psnr))
        print(f'{n:6d} {mean:6.2f} {changed:8.2f}% {psnr:6.1f}')
        if a.out:
            vis = np.concatenate([y.astype(np.uint8), np.clip(d * 4, 0, 255).astype(np.uint8)], axis=1)
            Image.fromarray(vis).save(os.path.join(a.out, f'diff{n:05d}.png'))
    m = np.array(tot)
    print(f'all {len(tot)} pair(s): mean {m[:,0].mean():.2f}, changed {m[:,1].mean():.2f}%, psnr {m[:,2].mean():.1f} dB')

main()
