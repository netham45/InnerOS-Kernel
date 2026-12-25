#!/usr/bin/env python3
"""How fast programs are swapped out, and that no page stays mapped after it was given away, in the LKL VM with the real guest kernel, core and page tables of the host kernel.

`fixtures/swapout_probe.c`:
  so-speed  one program's memory goes to swap from 1 and from 4 threads while other threads keep every CPU in the program: MiB/s and the longest wait of a thread that touches fresh pages.
            The swap disk is memory of the FreeBSD VM, so the time is the unmapping's, not a disk's.
  so-stale  threads count in every page while the same pages are swapped out and moved, and a second program takes each freed page at once: no count may be lost, no page of the other
            program may change.

SWAPOUT_MIN_MIB_S=N fails so-speed below N MiB/s (default 0: only measure).  Not console speed: a VM's CPUs take longer to tell each other to forget a mapping.

  python3 scripts/core-swapout.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1536 --smp 6 --ncpus 6 --output artifacts/swapout.jsonl
"""
import importlib.util
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_swapint_base', ROOT / 'scripts/core-swapint.py')
si = importlib.util.module_from_spec(spec)
sys.modules['core_swapint_base'] = si
spec.loader.exec_module(si)
base, common = si.base, si.common

FLOOR = int(os.environ.get('SWAPOUT_MIN_MIB_S', '0'))
SECS = int(os.environ.get('SWAPOUT_STALE_SECS', '30'))
SWAP = '/dev/vdd'


class Swapout(si.Swap):
    swap_dir = 'mem/'

    def __init__(self):
        super().__init__()
        common.Qualification.__init__(self, 'swapout')

    def boot_fixture_init(self):
        self.run('swapout-memory-disk', f'mkdir -p {self.work}/mem && mount -t tmpfs -o size=1000m tmpfs {self.work}/mem', 60)
        super().boot_fixture_init()

    def probe(self, label, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('so-' + label, '/mnt/fixtures/swapout_probe-linux', *argv)
        row = self.long_wait('so-' + label + '-wait', pid, seconds)
        return row, [r for r in common.objects(self.console_text[mark:]) if r.get('fixture') == 'swapout_probe']


def clean_log(q, step):
    bad = [line for line in q.logs(step).splitlines() if si.BAD_KERNEL.search(line)]
    q.check(step + '-clean', not bad, bad[:12])


def suite(q):
    def speed():
        for threads in (1, 4):
            row, out = q.probe(f'speed-t{threads}', 'speed', SWAP, '512', str(threads), str(q.args.ncpus), seconds=300)
            res = [r for r in out if r.get('event') == 'result']
            q.emit(dict(kind='swapout-speed', threads=threads, status=row.get('status'), result=res[-1] if res else None))
            q.check(f'so-speed-t{threads}', row.get('status') == 0 and res and res[-1]['mib_per_s'] >= FLOOR, dict(status=row.get('status'), floor=FLOOR, out=out[-3:]))
        clean_log(q, 'so-speed-log')
    q.gate('so-speed', speed)

    def stale():
        row, out = q.probe('stale', 'stale', SWAP, '64', '6', str(SECS), seconds=SECS + 200)
        q.emit(dict(kind='swapout-stale', status=row.get('status'), rows=out[-3:]))
        q.check('so-stale-none', row.get('status') == 0 and any(r.get('event') == 'result' for r in out), dict(status=row.get('status'), out=out[-4:]))
        clean_log(q, 'so-stale-log')
    q.gate('so-stale', stale)


def main():
    q = Swapout()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'so-speed', 'so-stale']
    return base.run_guarded(q, suite)


if __name__ == '__main__':
    sys.exit(main())
