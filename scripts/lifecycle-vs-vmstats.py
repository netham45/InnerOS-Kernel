#!/usr/bin/env python3
"""Correlate the PS5 kernel log's `VM Stats ... page table CPU X/8192` counter with the per-step lifecycle trace.

  lifecycle-vs-vmstats.py LOG [LOG ...]

For every pair of consecutive VM Stats lines (console time, ms) it counts, in that interval, each lifecycle step completion
(`LIFECYCLE ... ph=a|p step=NAME`, t_ns is CLOCK_MONOTONIC like the console's [ms] stamps), and regresses the counter's delta on
those counts (least squares, standard errors).  A step that moves the counter shows a stable non-zero coefficient (units per
event); steps that never occur or never move it are reported with their count.
"""
import collections
import re
import sys

import numpy as np

STATS = re.compile(r'\[(\d+) ms\].*page table CPU (\d+)/(\d+)')
LIFE = re.compile(r'LIFECYCLE seq=(\d+) side=(\w+) pid=(-?\d+) tid=(-?\d+) t_ns=(\d+) ph=([bap]) step=(\w+) '
                  r'a=(-?\d+) b=(-?\d+) c=(-?\d+)')


def signed(v):
    v = int(v)
    return v - 2 ** 32 if v >= 2 ** 31 else v


def load(path):
    stats, events = [], []
    for line in open(path, errors='replace'):
        m = STATS.search(line)
        if m:
            stats.append((int(m.group(1)), signed(m.group(2))))
            continue
        m = LIFE.search(line)
        if m and m.group(6) in 'ap':
            events.append((int(m.group(5)) / 1e6, m.group(2) + ':' + m.group(7)))
    return stats, events


def main():
    rows, names = [], set()
    for path in sys.argv[1:]:
        stats, events = load(path)
        if len(stats) < 3 or not events:
            print('%s: %d stats lines, %d lifecycle events: nothing to correlate' % (path, len(stats), len(events)))
            continue
        events.sort()
        times = [e[0] for e in events]
        offset = None
        # console [ms] and CLOCK_MONOTONIC ms differ only by the process's ps5log epoch, which is the same clock: use as is.
        for (t0, p0), (t1, p1) in zip(stats, stats[1:]):
            if t1 <= t0 or t1 - t0 > 6000:
                continue
            counts = collections.Counter(e[1] for e in events if t0 < e[0] <= t1)
            names.update(counts)
            rows.append((p1 - p0, counts, (t1 - t0) / 1000.0))
    if not rows:
        print('no usable intervals')
        return 1
    names = sorted(names)
    y = np.array([r[0] for r in rows], float)
    X = np.array([[r[1].get(n, 0) for n in names] for r in rows], float)
    keep = [i for i in range(len(names)) if X[:, i].sum() > 0 and X[:, i].std() > 0]
    Xk = np.c_[X[:, keep], np.ones(len(X))]
    coef, *_ = np.linalg.lstsq(Xk, y, rcond=None)
    resid = y - Xk @ coef
    dof = max(len(y) - Xk.shape[1], 1)
    cov = (resid @ resid) / dof * np.linalg.pinv(Xk.T @ Xk)
    print('intervals %d, mean delta %.1f, R2 %.3f' % (len(y), y.mean(), 1 - (resid @ resid) / ((y - y.mean()) @ (y - y.mean()))))
    print('%-34s %8s %10s %8s' % ('step (side:name)', 'events', 'coef', '+-'))
    for j, i in enumerate(keep):
        print('%-34s %8d %10.3f %8.3f' % (names[i], int(X[:, i].sum()), coef[j], np.sqrt(abs(cov[j, j]))))
    for i, n in enumerate(names):
        if i not in keep:
            print('%-34s %8d %10s' % (n, int(X[:, i].sum()), 'constant'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
