#!/usr/bin/env python3
"""Anonymous memory through swap, exactly: zswap in front of a block swap device, or Bazzite's zram with that device behind it, under a region several times the guest's RAM, in the LKL VM with the real guest kernel.

`fixtures/swap_integrity.c`: every page of an anonymous region belongs to two threads, a half each (generation number + a half-random, half-zero pattern that really compresses).  They verify
their halves at random, rewrite them, and a part of the time write and ask for the page's reclaim at once (MADV_PAGEOUT), while the other thread uses it.  A mismatch is classified: ZERO where
data was, STALE (an older generation), or other corruption.  Why: Borderlands 4's first fault is a read at -0x18 of a NULL pointer and 12 ms later a call through a NULL function pointer, in a guest that had 5 GB of its memory in swap.

  si-zram  zram as big as the region (zstd), whose cold pages go on to the swap disk: 8 threads, SI_ZRAM_SECS seconds (default 90); every page right, and pages did go both ways
  si-game  what one thread of a game waits for its swapped memory: a world of twice the RAM on zram, SI_GAME_SECS seconds (default 60); faults a second and the time they took; then the same while the game computes on other memory
           between two pages and four threads do beside it, so that the kernel's code and data are in no cache when a fault comes
  si-fill  programs of 6 threads that fill twice the RAM as fast as they can, one after the other, SI_FILL_SECS seconds (default 60): none is killed, no page takes FILL_PAGE_MS
  si-run   {zswap 1, 0} x {4, 8 threads}; every run must verify (bad == 0), actually swap (pswpout and, with zswap, zswpout > 0) and the guest must not be OOM-killed
  si-soak  one long run (SI_SECS seconds, default 600, zswap 1, 8 threads, pageout 25 %)

SI_GATES=si-zram[,si-game,si-fill,si-run,si-soak] runs only these.  NOT console evidence (a VM, a sparse swap disk).  Boots like scripts/core-thrash.py (the same disks: root, scratch, data, swap = /dev/vdd).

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
ZRAM_SECS = int(os.environ.get('SI_ZRAM_SECS', '90'))
GAME_SECS = int(os.environ.get('SI_GAME_SECS', '60'))
FILL_SECS = int(os.environ.get('SI_FILL_SECS', '60'))
FILL_PAGE_MS = 500
GATES = os.environ.get('SI_GATES', 'si-zram,si-game,si-fill,si-run,si-soak').split(',')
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


def run_one(q, label, secs, threads, mib, zswap, pageout, swap='/dev/vdd'):
    row, out = q.probe(label, 'run', str(secs), str(threads), str(mib), swap, str(zswap), str(pageout), seconds=secs + 300)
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

    def zram():
        r = run_one(q, 'zram', ZRAM_SECS, 8, mib, 0, 12, '/dev/zram0,/dev/vdd')
        q.check('si-zram-came-back', bool(r) and r.get('pswpin', 0) > 1000, r)
        bad = [line for line in q.logs('si-zram-log').splitlines() if BAD_KERNEL.search(line)]
        q.check('si-zram-kernel-log-clean', not bad, bad[:12])

    def game():
        for busy in ([], ['busy']):
            row, out = q.probe('-'.join(['game'] + busy), 'game', str(GAME_SECS), '1', str(q.args.ram_mib * 2), '/dev/zram0,/dev/vdd', '0', *busy, seconds=GAME_SECS + 300)
            r = (events(out, 'game') or [None])[-1]
            q.emit(dict(kind='swapint-game', busy=bool(busy), status=row.get('status'), result=r))
            q.check('-'.join(['si-game'] + busy), row.get('status') == 0 and r is not None and r.get('ok') is True and r.get('pages_back', 0) > 1000,
                    dict(status=row.get('status'), result=r, out=out[-500:]))
        bad = [line for line in q.logs('si-game-log').splitlines() if BAD_KERNEL.search(line)]
        q.check('si-game-kernel-log-clean', not bad, bad[:12])

    def fill():
        row, out = q.probe('fill', 'fill', str(FILL_SECS), '6', str(q.args.ram_mib * 2), '/dev/zram0,/dev/vdd', '0', seconds=FILL_SECS + 300)
        r = (events(out, 'fill') or [None])[-1]
        q.emit(dict(kind='swapint-fill', status=row.get('status'), result=r))
        q.check('si-fill', row.get('status') == 0 and r is not None and r.get('ok') is True and r.get('longest_page_ms', 1e9) < FILL_PAGE_MS, dict(status=row.get('status'), result=r, out=out[-500:]))
        bad = [line for line in q.logs('si-fill-log').splitlines() if BAD_KERNEL.search(line)]
        q.check('si-fill-kernel-log-clean', not bad, bad[:12])

    def soak():
        run_one(q, 'soak', SECS, 8, mib, 1, 25)
        log = q.logs('si-soak-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('si-soak-kernel-log-clean', not bad, bad[:12])
    for name, gate in (('si-zram', zram), ('si-game', game), ('si-fill', fill), ('si-run', runs), ('si-soak', soak)):
        if name in GATES:
            q.gate(name, gate)


def main():
    q = Swap()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', *GATES]
    return base.run_guarded(q, suite)


if __name__ == '__main__':
    sys.exit(main())
