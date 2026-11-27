#!/usr/bin/env python3
"""rt-diff.py NATIVE_DIR LKL_DIR   (each = the gfx-out directory of an rt.sh run).
Diffs the per-workload pass/fail sets (NAME/results.txt = sorted `<test> <status>` lines) and prints the LKL-only failures, the native-only failures (a flaky/slow test), the tests missing on one side and
the timing lines of result.txt.  Exit 0 always: this is a report, the judgement (root cause) is a human step."""
import sys
from pathlib import Path

def load(d, name):
    f = Path(d) / name / 'results.txt'
    out = {}
    if f.exists():
        for line in f.read_text().splitlines():
            if not line.strip():
                continue
            key, _, st = line.rpartition(' ')
            out[key] = st
    return out

def timings(d, name):
    f = Path(d) / name / 'result.txt'
    return [l for l in f.read_text().splitlines() if 'seconds=' in l or 'tps' in l or 'cpus=' in l] if f.exists() else []

def main():
    nat, lkl = sys.argv[1], sys.argv[2]
    names = sorted({p.parent.name for d in (nat, lkl) for p in Path(d).glob('*/results.txt')})
    for n in names:
        a, b = load(nat, n), load(lkl, n)
        lo = sorted(k for k in b if b[k] == 'FAIL' and a.get(k) not in ('FAIL',))
        no = sorted(k for k in a if a[k] == 'FAIL' and b.get(k) not in ('FAIL',))
        miss_l = sorted(k for k in a if k not in b)
        miss_n = sorted(k for k in b if k not in a)
        print(f'== {n}: native {len(a)} tests ({sum(v == "FAIL" for v in a.values())} FAIL), LKL {len(b)} tests ({sum(v == "FAIL" for v in b.values())} FAIL)')
        for lbl, items in (('LKL-only FAIL', lo), ('native-only FAIL', no), ('missing on LKL', miss_l), ('missing on native', miss_n)):
            if items:
                print(f'  {lbl} ({len(items)}):')
                for k in items[:60]:
                    print(f'    {k}  [native={a.get(k)} lkl={b.get(k)}]')
                if len(items) > 60:
                    print(f'    ... {len(items) - 60} more')
        for lbl, d in (('native', nat), ('LKL', lkl)):
            for t in timings(d, n):
                print(f'  {lbl}: {t}')

if __name__ == '__main__':
    main()
