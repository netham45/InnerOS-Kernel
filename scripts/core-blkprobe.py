#!/usr/bin/env python3
"""Guest block-device read path of the LKL virtio-blk device, measured from inside the guest on a native FreeBSD tier with the REAL guest kernel and the core's file backend.

`fixtures/blk_probe.c` reads the guest's data disk (/dev/vdc, a file image on the FreeBSD VM) and prints one JSON line per measurement: random reads at queue depth 1..32 (O_DIRECT, 4 KiB / 16 KiB /
128 KiB), sequential reads (4 KiB .. 1 MiB, queue depth 1 and 4), page-fault latency of a mapped device (1 and 4 threads, random and with kernel read-around) and buffered sequential reads at
read_ahead_kb 128 / 512 / 2048 / 4096.  The same binary run on kvmhost against a file gives the native baseline (see docs/PS5_BLK_GUEST_PATH.md).

NOT console evidence: the tier's data image is a sparse file on a VM disk; what it measures is the cost the guest path adds on top of a host read, and how that scales with queue depth.

  python3 scripts/core-blkprobe.py --slot N --tier 14 --blob build/<private>/core/lkl-core.bin --ram-mib 1024 --output artifacts/blkprobe-<tier>.jsonl
"""
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_smoke_base', ROOT / 'scripts/core-smoke.py')
base = importlib.util.module_from_spec(spec)
sys.modules['core_smoke_base'] = base
spec.loader.exec_module(base)
common = base.common

BAD_KERNEL = re.compile(r'(?i)(Out of memory|oom-kill|Oops|BUG:|WARNING: CPU|Kernel panic|general protection|Killed process)')
DATA_MIB = 1100
SPAN_MIB = 1024
SECS = os.environ.get('BLKPROBE_SECS', '4')
DATA = '/dev/vdc'
FIXTURE = '/mnt/fixtures/blk_probe-linux'


class Blkprobe(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'blkprobe')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def boot_fixture_init(self):
        w = self.work
        self.run('blkprobe-images', f'rm -f {w}/data.img && truncate -s {DATA_MIB}m {w}/data.img', 120)
        boot = ['boot', '--ram-mib', str(self.args.ram_mib), '--cmdline', self.args.cmdline, '--mount-root', '--early-mounts', '--root-disk', '0', '--root-fstype', 'ext4', '--mount', '1:ext4:/mnt',
                '--disk-ro', self.args.root_image, '--disk-rw', self.scratch, '--disk-rw', w + '/data.img',
                '--init', self.args.init, '--init-arg', self.args.init,
                '--init-arg', '--service', '--init-arg', self.fixture_dir_linux + '/systemd_service_proof-linux']
        self.control('boot', *boot)
        self.booted = True
        rows = self.control('boot-state', 'state')
        self.check('core-running', any(row.get('operation') == 'state' and row.get('state') == 2 for row in rows), rows)
        deadline = time.monotonic() + 30
        while True:
            console = self.logs('pid1-ready-console')
            ready = [row for row in common.objects(console) if row.get('fixture') == 'kmod_init' and row.get('event') == 'ready']
            if ready:
                self.check('linux-pid1-ready', ready[-1].get('ok') is True and ready[-1].get('linux_pid') == 1, ready[-1])
                break
            if time.monotonic() >= deadline:
                self.check('linux-pid1-ready', False, 'PID 1 readiness marker missing: ' + console[-4000:], blocked=True)
            time.sleep(0.2)
        self.assert_no_helpers('process-tree-before')

    def long_wait(self, step, pid, seconds):
        deadline = time.monotonic() + seconds
        while True:
            self.logs(step + '-console')
            rows = self.control(step, 'wait', '--nohang', str(pid))
            row = next((v for v in reversed(rows) if v.get('operation') == 'wait'), None)
            self.check(step + '-result', row is not None, rows, blocked=True)
            if row.get('pid') != 0:
                self.logs(step + '-final-console')
                return row
            if time.monotonic() >= deadline:
                self.any_timeout = True
                raise common.Failure(step + ': Linux WAIT deadline exceeded')
            time.sleep(0.5)

    def probe(self, label, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('bp-' + label, FIXTURE, *argv)
        row = self.long_wait('bp-' + label + '-wait', pid, seconds)
        return row, self.console_text[mark:]


def lines(text, event):
    return [r for r in common.objects(text) if r.get('fixture') == 'blk_probe' and r.get('event') == event]


# (label, argv) in the order they run.  Every run reads the first SPAN_MIB of the disk.
def plan():
    s, span = SECS, str(SPAN_MIB)
    runs = []
    for qd in (1, 2, 4, 8, 16, 32):
        runs.append((f'rand4k-qd{qd}', ('rand', DATA, '4096', str(qd), s, span)))
    for bs, qds in (('16384', (1, 8)), ('131072', (1, 4)), ('1048576', (1, 4))):
        for qd in qds:
            runs.append((f'rand{int(bs) // 1024}k-qd{qd}', ('rand', DATA, bs, str(qd), s, span)))
    for bs, qds in (('4096', (1,)), ('65536', (1, 4)), ('1048576', (1, 4))):
        for qd in qds:
            runs.append((f'seq{int(bs) // 1024}k-qd{qd}', ('seq', DATA, bs, str(qd), s, span)))
    runs.append(('fault-rand-t1', ('fault', DATA, '1', s, span, '1')))
    runs.append(('fault-rand-t4', ('fault', DATA, '4', s, span, '1')))
    runs.append(('fault-readaround-t1', ('fault', DATA, '1', s, span, '0')))
    for ra in (128, 512, 2048, 4096):
        runs.append((f'buf-seq-ra{ra}', ('buf', DATA, span, str(ra))))
    return runs


def matrix(q):
    global DATA
    got = []

    def fill():
        row, out = q.probe('devs', 'devs', seconds=60)
        devs = lines(out, 'dev')
        q.emit(dict(kind='blkprobe-devs', devs=devs, status=row.get('status')))
        want = str(DATA_MIB * 2048)                       # sectors of the data image: it is the only disk of that size
        match = [d['name'] for d in devs if d.get('sectors') == want]
        q.check('bp-data-disk', len(match) == 1, dict(devs=devs, want=want), blocked=True)
        DATA = '/dev/' + match[0]
        row, out = q.probe('fill', 'fill', DATA, str(SPAN_MIB), seconds=600)
        q.check('bp-fill', row.get('status') == 0 and lines(out, 'filled'), dict(status=row.get('status'), out=out[-400:]))
    q.gate('bp-fill', fill)

    def runs():
        for label, argv in plan():
            row, out = q.probe(label, *argv, seconds=120)
            res = lines(out, 'result')
            q.emit(dict(kind='blkprobe-run', label=label, status=row.get('status'), errors=lines(out, 'error'), result=res[-1] if res else None))
            q.check('bp-run-' + label, row.get('status') == 0 and res, dict(status=row.get('status'), out=out[-400:]))
            if res:
                got.append((label, res[-1]))
        log = q.logs('bp-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('bp-kernel-log-clean', not bad, bad[:12])
    q.gate('bp-runs', runs)

    def summary():
        q.emit(dict(kind='blkprobe-summary', rows={label: {k: r.get(k) for k in ('iops', 'mbps', 'mean_us', 'p50_us', 'p99_us', 'max_us')} for label, r in got}))
        q.check('bp-have-all', len(got) == len(plan()), len(got))
    q.gate('bp-summary', summary)


def main():
    q = Blkprobe()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'bp-fill', 'bp-runs', 'bp-summary']
    return base.run_guarded(q, matrix)


if __name__ == '__main__':
    sys.exit(main())
