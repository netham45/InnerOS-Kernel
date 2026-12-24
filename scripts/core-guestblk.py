#!/usr/bin/env python3
"""The guest kernel's disk and swap behaviour, on a native FreeBSD tier with the REAL guest kernel and the core's file backend.

`fixtures/guestblk_probe.c` gets an ext4 data disk and a swap disk (--disk-swap) and prints one JSON line per check: the virtio-blk driver's defaults (no write throttle on swap, 64 KiB swap
requests, chains that fit the queue), swap read-ahead by slot, the 64 KiB aligned fault window, a changed page taking a new slot, and where zero pages go.  With GUESTBLK_FSYNC=S it instead runs
S seconds of saturating writers against an fsync and a create probe on the data disk, with its write throttle and without (GUESTBLK_CMDLINE models a stalling host: blk_stall_ms ...).

  python3 scripts/core-guestblk.py --slot 2 --tier 14 --blob build/<private>/core-test/lkl-core.bin --ram-mib 768 --smp 4 --ncpus 4 --output artifacts/guestblk.jsonl
"""
import importlib.util
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_blkprobe', ROOT / 'scripts/core-blkprobe.py')
bp = importlib.util.module_from_spec(spec)
sys.modules['core_blkprobe'] = bp
spec.loader.exec_module(bp)
base, common = bp.base, bp.common

FIXTURE = '/mnt/fixtures/guestblk_probe-linux'
DATA_MIB = 600
SWAP_MIB = 770                      # its live-page bitmap is not a whole number of sectors: the driver rounds it up
FSYNC = int(os.environ.get('GUESTBLK_FSYNC', '0'))


class Guestblk(bp.Blkprobe):
    def __init__(self):
        common.Qualification.__init__(self, 'guestblk')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def boot_fixture_init(self):
        w = self.work
        self.run('guestblk-images', f'rm -f {w}/data.img {w}/swap.img && truncate -s {DATA_MIB}m {w}/data.img && mke2fs -q -t ext4 -F {w}/data.img && truncate -s {SWAP_MIB}m {w}/swap.img', 300)
        boot = ['boot', '--ram-mib', str(self.args.ram_mib), '--cmdline', self.args.cmdline, '--mount-root', '--early-mounts', '--root-disk', '0', '--root-fstype', 'ext4', '--mount', '1:ext4:/mnt',
                '--disk-ro', self.args.root_image, '--disk-rw', self.scratch, '--disk-rw', w + '/data.img', '--disk-rw', w + '/swap.img', '--disk-swap',
                '--init', self.args.init, '--init-arg', self.args.init,
                '--init-arg', '--service', '--init-arg', self.fixture_dir_linux + '/systemd_service_proof-linux']
        self.control('boot', *boot)
        self.booted = True
        rows = self.control('boot-state', 'state')
        self.check('core-running', any(row.get('operation') == 'state' and row.get('state') == 2 for row in rows), rows)
        self.assert_no_helpers('process-tree-before')


def matrix(q):
    def probe(label, argv, seconds):
        mark = len(q.console_text)
        pid = q.spawn('gb-' + label, FIXTURE, *argv)
        row = q.long_wait('gb-' + label + '-wait', pid, seconds)
        rows = [r for r in common.objects(q.console_text[mark:]) if r.get('fixture') == 'guestblk_probe']
        for r in rows:
            q.emit(dict(kind='guestblk', label=label, **{k: v for k, v in r.items() if k != 'fixture'}))
        q.check(f'gb-{label}-completed', row.get('status') == 0 and any(r.get('event') == 'done' for r in rows), dict(status=row.get('status'), out=q.console_text[mark:][-1200:]))
        return rows

    def run():
        if FSYNC:
            for wbt in ('1', '0'):
                probe('fsync-wbt' + wbt, ('fsync', str(DATA_MIB * 2048), str(FSYNC), wbt), FSYNC + 600)
        else:
            bad = [r['check'] for r in probe('run', ('run', str(SWAP_MIB * 2048), str(DATA_MIB * 2048)), 600) if r.get('ok') is False]
            q.check('gb-all-checks', not bad, bad)
        log = q.logs('gb-log')
        oops = [line for line in log.splitlines() if bp.BAD_KERNEL.search(line)]
        q.check('gb-kernel-log-clean', not oops, oops[:12])
    q.gate('gb-run', run)


def main():
    if os.environ.get('GUESTBLK_CMDLINE'):
        sys.argv += ['--cmdline', 'loglevel=7 ' + os.environ['GUESTBLK_CMDLINE']]
    q = Guestblk()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'gb-run']
    return base.run_guarded(q, matrix)


if __name__ == '__main__':
    sys.exit(main())
