#!/usr/bin/env python3
"""Compare two heaven.sh result trees (native control vs LKL): per-run FPS/min/max/score lines, their spread, and the screenshots at the same benchmark second.

usage: heaven-diff.py NATIVE_DIR LKL_DIR     (each is the OUTDIR holding heaven/run*/ and heaven/summary.txt)
The screenshots are taken at the same number of seconds after the benchmark started (HEAVEN_SHOTS); the frame on screen then differs a little between any two runs
(the camera path is time based, the frame rate is ~1 fps), so every cross-platform pair is judged against the native run-to-run baseline: mean absolute
difference per channel (0-255) and PSNR on the full 1280x720 image.
"""
import re
import sys
from pathlib import Path

import numpy as np
from PIL import Image


def runs(root):
    out = {}
    for line in (Path(root) / 'heaven/summary.txt').read_text().splitlines():
        m = re.match(r'(run\d+) (.*)', line)
        if m:
            out[m.group(1)] = dict(kv.split('=') for kv in m.group(2).split())
    return out


def stats(rs, key):
    v = [float(r[key]) for r in rs.values() if r.get(key) not in (None, '')]
    return (min(v), sum(v) / len(v), max(v)) if v else (float('nan'),) * 3


def load(p):
    return np.asarray(Image.open(p).convert('RGB'), dtype=np.int16)


def cmp(a, b):
    d = np.abs(a - b)
    mse = float((d.astype(np.float64) ** 2).mean())
    return float(d.mean()), (99.0 if mse == 0 else 10 * np.log10(255.0 ** 2 / mse))


def dense(nat, lkl):
    """Frame-level comparison without a shared clock: every half-size screenshot of one tree is matched to its best (highest PSNR) screenshot of the other tree.
    Native-vs-native (different runs) is the baseline; the camera path is deterministic, so a rendering difference would show as a lower best-match PSNR."""
    def imgs(root):
        return [(r.name, p.name, load(p)) for r in sorted(Path(root).glob('heaven/run*')) for p in sorted((r / 'dense').glob('t*.png'))]
    a, b = imgs(nat), imgs(lkl)
    by_run = {}
    for n, f, im in a:
        by_run.setdefault(n, []).append((f, im))
    runs_n = sorted(by_run)
    print(f'dense: native {len(a)} shots in {len(runs_n)} runs, lkl {len(b)} shots')
    base, cross = [], []
    if len(runs_n) >= 2:
        for f, im in by_run[runs_n[0]]:
            base.append(max(cmp(im, x)[1] for r in runs_n[1:] for _, x in by_run[r]))
    pool = [im for r in runs_n[:1] for _, im in by_run[r]] if len(runs_n) >= 2 else [im for _, _, im in a]
    for _, f, im in b:
        cross.append(max(cmp(im, x)[1] for x in pool))
    q = lambda v: ' '.join(f'{np.percentile(v, p):5.1f}' for p in (0, 10, 50, 90, 100)) if v else 'n/a'
    print('best-match PSNR dB  min  p10  p50  p90  max')
    print('  native run1 -> other native runs :', q(base))
    print('  lkl shots   -> native run1        :', q(cross))


def main():
    if sys.argv[1] == '--dense':
        return dense(*sys.argv[2:4])
    nat, lkl = sys.argv[1:3]
    rn, rl = runs(nat), runs(lkl)
    print(f'{"":8s} {"fps min/avg/max across runs":34s} {"Min FPS (min/avg/max)":28s} {"Max FPS":28s} {"Score":28s} {"wall fps":28s}')
    for name, rs in (('native', rn), ('lkl', rl)):
        cols = [stats(rs, k) for k in ('fps', 'min_fps', 'max_fps', 'score', 'wall_fps')]
        print(f'{name:8s} ' + ' '.join(f'{c[0]:8.2f}/{c[1]:8.2f}/{c[2]:8.2f}  ' for c in cols), f'runs={len(rs)}')
    fr, sr = stats(rn, 'fps')[1], stats(rl, 'fps')[1]
    print(f'avg FPS lkl/native = {sr / fr:.3f}' if fr else '')
    shots = sorted({p.name for r in Path(nat).glob('heaven/run*/') for p in r.glob('*.png')} & {p.name for r in Path(lkl).glob('heaven/run*/') for p in r.glob('*.png')})
    print('\nscreenshot differences (mean abs diff per channel / PSNR dB):')
    print(f'{"shot":14s} {"native run-to-run":26s} {"native vs lkl":26s}')
    for s in shots:
        nat_imgs = [(r.name, load(r / s)) for r in sorted(Path(nat).glob('heaven/run*')) if (r / s).exists()]
        lkl_imgs = [(r.name, load(r / s)) for r in sorted(Path(lkl).glob('heaven/run*')) if (r / s).exists()]
        base = [cmp(a[1], b[1]) for i, a in enumerate(nat_imgs) for b in nat_imgs[i + 1:]]
        cross = [cmp(a[1], b[1]) for a in nat_imgs for b in lkl_imgs]
        fmt = lambda v: f'{min(x[0] for x in v):6.2f}..{max(x[0] for x in v):6.2f} / {min(x[1] for x in v):5.1f}..{max(x[1] for x in v):5.1f}' if v else 'n/a'
        print(f'{s:14s} {fmt(base):26s} {fmt(cross):26s}')


if __name__ == '__main__':
    main()
