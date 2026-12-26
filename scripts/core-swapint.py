#!/usr/bin/env python3
"""Anonymous memory through swap, exactly: zswap in front of a block swap device under a region several times the guest's RAM, in the LKL VM with the real guest kernel.

`fixtures/swap_integrity.c`: threads own disjoint pages of an anonymous region (generation number + a half-random, half-zero page pattern that zswap really compresses), verify them at random,
rewrite them, and a part of the time write a page and ask for its reclaim at once (MADV_PAGEOUT).  A mismatch is classified: a ZERO page where data was, a STALE (older generation) page, or
other corruption.  Why: Borderlands 4's first fault is a read at -0x18 of a NULL pointer and 12 ms later a call through a NULL function pointer, in a guest that had 5 GB of its memory in swap.

  si-run   {zswap 1, 0} x {4, 8 threads}; every run must verify (bad == 0), actually swap (pswpout and, with zswap, zswpout > 0) and the guest must not be OOM-killed
  si-soak  one long run (SI_SECS seconds, default 600, zswap 1, 8 threads, pageout 25 %)

NOT console evidence (a VM, a sparse swap disk).  Boots like scripts/core-thrash.py (the same disks: root, scratch, data, swap = /dev/vdd).

  SI_SECS=N  python3 scripts/core-swapint.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1024 --smp 4 --ncpus 4 --output artifacts/swapint-<tier>.jsonl
"""
import importlib.util
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_thrash_base', ROOT / 'scripts/core-thrash.py')
th = importlib.util.module_from_spec(spec)
sys.modules['core_thrash_base'] = th
spec.loader.exec_module(th)
base, common = th.base, th.common

FIXTURE = '/mnt/fixtures/swap_integrity-linux'
SECS = int(os.environ.get('SI_SECS', '600'))
BAD_KERNEL = re.compile(r'(?i)(Out of memory|oom-kill|\bOops\b|BUG:|WARNING: CPU|Kernel panic|Killed process|rcu.*stall|soft lockup|hung task|blk hosterr|(Read|Write)-error on swap)')


class Swap(th.Thrash):
    def __init__(self):
        common.Qualification.__init__(self, 'swapint')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def k0(self):
        """The K0 loader rejection cases are scripts/core-k0.py's business; this test needs the loaded core."""

    def probe(self, label, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('si-' + label, FIXTURE, *argv)
        row = self.long_wait('si-' + label + '-wait', pid, seconds)
        return row, self.console_text[mark:]


def events(text, event):
    return [r for r in common.objects(text) if r.get('fixture') == 'swap_integrity' and r.get('event') == event]


def run_one(q, label, secs, threads, mib, zswap, pageout):
    row, out = q.probe(label, 'run', str(secs), str(threads), str(mib), '/dev/vdd', str(zswap), str(pageout), seconds=secs + 300)
    res, bad = events(out, 'result'), events(out, 'mismatch')
    r = res[-1] if res else None
    swapped = bool(r) and r.get('pswpout', 0) > 1000 and (not zswap or r.get('zswpout', 0) > 1000)
    ok = row.get('status') == 0 and r is not None and r.get('ok') is True and r.get('bad') == 0 and not bad
    q.emit(dict(kind='swapint-run', label=label, secs=secs, threads=threads, mib=mib, zswap=zswap, pageout=pageout, status=row.get('status'), result=r, mismatches=[b.get('what') for b in bad[:12]]))
    q.check('si-' + label, ok, dict(status=row.get('status'), result=r, mismatches=[b.get('what') for b in bad[:8]], out=out[-500:]))
    q.check('si-' + label + '-swapped', swapped, r)
    return r


def suite(q):
    mib = max(256, int(q.args.ram_mib * 1.5))

    def runs():
        for zswap in (1, 0):
            for threads in (4, 8):
                run_one(q, f'z{zswap}t{threads}', 60, threads, mib, zswap, 12)
        log = q.logs('si-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('si-kernel-log-clean', not bad, bad[:12])
    q.gate('si-run', runs)

    def soak():
        run_one(q, 'soak', SECS, 8, mib, 1, 25)
        log = q.logs('si-soak-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('si-soak-kernel-log-clean', not bad, bad[:12])
    q.gate('si-soak', soak)


def main():
    q = Swap()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'si-run', 'si-soak']
    return base.run_guarded(q, suite)


if __name__ == '__main__':
    sys.exit(main())
