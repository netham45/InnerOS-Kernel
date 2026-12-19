#!/usr/bin/env python3
"""A thread's FS base across entries, sleeps, signals, migration, TLS-page faults under swap, fork and arch_prctl(ARCH_SET_FS) switches, in the LKL VM with the real guest kernel.

`fixtures/fsbase_stress.c`: glibc threads (CLONE_SETTLS) verify `%fs:0` and static-TLS slots (negative offsets from FS: the shape of Borderlands 4's first fault, a read at 0xffffffffffffffe8 with FS = 0)
between random operations; raw-syscall threads move their FS to a private TCB with arch_prctl and verify it after every operation; a hog keeps a region of 1.5x the RAM swapping (zswap + a swap disk) and
MADV_PAGEOUT takes the TLS page itself away; a kicker signals random workers; workers change CPU (sched_setaffinity) and fork.

  fb-ops   (FB_OPS=1) each operation alone, 12 s: the fork run (op 10) and every other
  fb-run   {zswap 1, 0}: every operation but fork at once; ok (no `mismatch` row, exit 0), really swapping, signals delivered
  fb-soak  one long run (FB_SECS, default 600)

NOT console evidence (a VM).  Boots like scripts/core-swapint.py (disks: root, scratch, data, swap = /dev/vdd).

  FB_SECS=N  python3 scripts/core-fsbase.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1024 --smp 4 --ncpus 4 --output artifacts/fsbase-<tier>.jsonl
"""
import importlib.util
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_swapint_base', ROOT / 'scripts/core-swapint.py')
si = importlib.util.module_from_spec(spec)
sys.modules['core_swapint_base'] = si
spec.loader.exec_module(si)
base, common = si.base, si.common

FIXTURE = '/mnt/fixtures/fsbase_stress-linux'
SECS = int(os.environ.get('FB_SECS', '600'))
BAD_KERNEL = si.BAD_KERNEL
MIXED = 'bff'      # every operation but fork (op 10): a fork of a process with a hundred MiB resident stalls every thread of it for seconds in this VM; fork has its own op10 run


class Fs(si.Swap):
    def __init__(self):
        common.Qualification.__init__(self, 'fsbase')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def probe(self, label, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('fb-' + label, FIXTURE, *argv)
        row = self.long_wait('fb-' + label + '-wait', pid, seconds)
        return row, self.console_text[mark:]


def events(text, event):
    return [r for r in common.objects(text) if r.get('fixture') == 'fsbase_stress' and r.get('event') == event]


def run_one(q, label, secs, na, nb, hog, zswap, mask=None):
    args = ['run', str(secs), str(na), str(nb), str(hog), '/dev/vdd', str(zswap)] + ([mask] if mask else [])
    row, out = q.probe(label, *args, seconds=secs + 300)
    res, bad = events(out, 'result'), events(out, 'mismatch')
    r = res[-1] if res else None
    ok = row.get('status') == 0 and r is not None and r.get('ok') is True and not bad
    stats = events(out, 'opstats')
    q.emit(dict(kind='fsbase-run', label=label, secs=secs, a=na, b=nb, hog=hog, zswap=zswap, mask=mask, status=row.get('status'), result=r, opstats=stats[-1] if stats else None, mismatches=bad[:6]))
    q.check('fb-' + label, ok, dict(status=row.get('status'), result=r, mismatches=bad[:4], out=out[-500:]))
    if mask:
        return r
    q.check('fb-' + label + '-exercised', bool(r) and r.get('pswpout', 0) > 1000 and r.get('signals', 0) > 1000 and r.get('ops_a', 0) > 1000 and r.get('ops_b', 0) > 1000, r)
    return r


def suite(q):
    hog = max(256, int(q.args.ram_mib * 1.15))

    def ops():
        for n in range(12):
            run_one(q, f'op{n}', 12, 4, 4, 64, 1, '%x' % (1 << n))
    if os.environ.get('FB_OPS'):
        q.gate('fb-ops', ops)

    def runs():
        for zswap in (1, 0):
            run_one(q, f'z{zswap}', 90, 6, 6, hog, zswap, MIXED)
        log = q.logs('fb-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('fb-kernel-log-clean', not bad, bad[:12])
    q.gate('fb-run', runs)

    def soak():
        run_one(q, 'soak', SECS, 8, 8, hog, 1, MIXED)
        log = q.logs('fb-soak-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('fb-soak-kernel-log-clean', not bad, bad[:12])
    q.gate('fb-soak', soak)


def main():
    q = Fs()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader'] + (['fb-ops'] if os.environ.get('FB_OPS') else []) + ['fb-run', 'fb-soak']
    return base.run_guarded(q, suite)


if __name__ == '__main__':
    sys.exit(main())
