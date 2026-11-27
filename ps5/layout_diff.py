#!/usr/bin/env python3
"""Offline: how the per-page leaf permissions of an installed blob's layout (A) change into another blob's (B) -- what p3_reinit's layout gate (PHASE3_LOCAL_SYNC) and the pad rule
(PHASE3_LAYOUT_PAD) decide.  Mirrors loader_segment_final_leaf: segment X -> RX, segment W -> RW+NX, segment R -> R+NX, page covered by no segment -> R+NX.  Pages are IMAGE pages
(journal index = image page + 1).  Usage: layout_diff.py A.blob B.blob"""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import loader_blob  # noqa: E402

X, W, R = 1, 2, 3


def classes(blob):
    code, view = loader_blob.validate(blob)
    assert code == 0, code
    pages = view['image_size'] // 4096
    cls = [R] * pages          # R+NX: no segment
    for s in view['segments']:
        c = X if s['permissions'] & 4 else W if s['permissions'] & 2 else R
        for p in range(s['image_offset'] // 4096, (s['image_offset'] + s['memory_size'] + 4095) // 4096):
            cls[p] = c
    return view, cls


def page_zero(blob, view, p):
    for s in view['segments']:
        a, b = s['image_offset'], s['image_offset'] + s['memory_size']
        if b <= p * 4096 or a >= (p + 1) * 4096 or s['file_size'] == 0 and True:
            if a < (p + 1) * 4096 and b > p * 4096 and s['file_size'] == 0:
                continue                       # bss: zero
            continue
        lo, hi = max(a, p * 4096), min(b, (p + 1) * 4096)
        fo = s['file_offset'] + (lo - a)
        if s['file_size'] and any(blob[fo:fo + (hi - lo)]):
            return False
    return True


def main():
    a = Path(sys.argv[1]).read_bytes()
    b = Path(sys.argv[2]).read_bytes()
    va, ca = classes(a)
    vb, cb = classes(b)
    names = {X: 'X', W: 'RW+NX', R: 'R+NX'}
    trans = {}
    for p, (x, y) in enumerate(zip(ca, cb)):
        if x != y:
            trans.setdefault((x, y), []).append(p)
    nxx = trans.get((W, X), []) + trans.get((R, X), [])
    real = [p for p in nxx if not page_zero(b, vb, p)]
    for (x, y), ps in sorted(trans.items()):
        print(f'{names[x]} -> {names[y]}: {len(ps)} pages, image pages {ps[0]}..{ps[-1]}')
    print(f'NX->X pages: {len(nxx)}; of them with non-zero content in B: {len(real)} {real[:8]}')
    print('X->NX pages:', len(trans.get((X, W), [])) + len(trans.get((X, R), [])))
    return 0 if not real else 1


if __name__ == '__main__':
    sys.exit(main())
