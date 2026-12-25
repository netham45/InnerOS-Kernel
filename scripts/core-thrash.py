#!/usr/bin/env python3
"""Guest page-cache and swap behaviour under a game-load-shaped squeeze, on a native FreeBSD tier with the REAL guest kernel.

The guest kernel is built with the virtio-blk overlay that honours the device's non-rotational bit, and (for the MGLRU half, THRASH_LRU=0,1) with CONFIG_LRU_GEN=y, which the shipped
config does NOT set: the measured result is in docs/PS5_BLK_WRITEBACK.md.  This driver compares what those two change.  Two knobs, both runtime-switchable in the same guest, so one boot and one kernel answer the "before" and the "after":

  /sys/kernel/mm/lru_gen/enabled   n = the classic active/inactive LRU (what the guest ran before), y = MGLRU
  /sys/block/vdd/queue/rotational  1 = what a stock virtio-blk reports (and what the guest reported before), 0 = what the device now says (DEV_BLK_F_NONROT)

`fixtures/thrash_probe.c` (docs there): a loader thread streams a block device through a read mapping while a game thread makes a fixed number of random accesses, 70 % to a hot mapped
region and 30 % to anonymous memory, in a guest whose RAM is smaller than the two together; the swap disk is a dedicated device (the production layout: zswap in front of it).
Per configuration the ledger gets one row with the elapsed time of the fixed work and the /proc/vmstat deltas (majflt, workingset_refault_file/anon, pswpin/pswpout, zswpin/zswpout,
swap_ra / swap_ra_hit, pgscan/pgsteal, allocstall) and the PSI memory stall.

  th-info       the guest has /sys/kernel/mm/lru_gen and the device's disks report rotational=0 when the bit was negotiated
  th-matrix     {LRU_GEN 0,1} x {rotational 1,0}, each --repeats times, interleaved; every run completes its work, the guest is not OOM-killed
  th-compare    the comparison rows: MGLRU against the classic LRU (refaults, swap-ins, elapsed), non-rotational against rotational (swap read-ahead, swap-ins)

NOT release evidence on its own: the tier is a VM and the data disk is sparse (a miss costs the guest's fault path, not a real SSD read).

  THRASH_REPEATS=N (default 2, the order of the rotational runs alternates) THRASH_LRU=0,1 (the LRU modes to run)
  python3 scripts/core-thrash.py --slot N --tier 14 --blob build/<private>/core/lkl-core.bin --ram-mib 1024 --output artifacts/thrash-<tier>.jsonl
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
DATA_MIB = 1536
SWAP_MIB = 1536
# (hot MiB, cold MiB, anon MiB, ops) for a 1024 MiB guest: about 800 MiB are usable, the three together want ~1.5 GiB
SHAPE = (300, 900, 600, 4_000_000)


class Thrash(base.Smoke):
    swap_dir = ''                   # a directory below the run's for the swap image

    def __init__(self):
        common.Qualification.__init__(self, 'thrash')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def boot_fixture_init(self):
        w = self.work
        swap = f'{w}/{self.swap_dir}swap.img'
        self.run('thrash-images', f'rm -f {w}/data.img {swap} && truncate -s {DATA_MIB}m {w}/data.img && truncate -s {SWAP_MIB}m {swap}', 120)
        self.args.cmdline = (self.args.cmdline + ' zswap.enabled=1').strip()
        boot = ['boot', '--ram-mib', str(self.args.ram_mib), '--cmdline', self.args.cmdline, '--mount-root', '--early-mounts', '--root-disk', '0', '--root-fstype', 'ext4', '--mount', '1:ext4:/mnt',
                '--disk-ro', self.args.root_image, '--disk-rw', self.scratch, '--disk-rw', w + '/data.img', '--disk-rw', swap, '--disk-swap',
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
        pid = self.spawn('th-' + label, '/mnt/fixtures/thrash_probe-linux', *argv)
        row = self.long_wait('th-' + label + '-wait', pid, seconds)
        return row, self.console_text[mark:]


def results(text):
    return [r for r in common.objects(text) if r.get('fixture') == 'thrash_probe' and r.get('event') == 'result']


def matrix(q):
    hot, cold, anon, ops = SHAPE
    runs = []
    repeats = int(os.environ.get('THRASH_REPEATS', '2'))
    lrus = tuple(int(x) for x in os.environ.get('THRASH_LRU', '0,1').split(','))

    def info():
        row, out = q.probe('info', 'run', '-1' if 1 not in lrus else '1', '-1', '8', '8', '8', '1000', seconds=120)
        errs = [r for r in common.objects(out) if r.get('fixture') == 'thrash_probe' and r.get('event') == 'error']
        res = results(out)
        q.emit(dict(kind='thrash-info', status=row.get('status'), errors=errs, result=res[-1] if res else None))
        if 1 in lrus:                                           # only a kernel built with CONFIG_LRU_GEN=y can run the MGLRU half
            q.check('th-info-lru-gen-present', not any(e.get('what') == 'lru_gen-enable' for e in errs), errs)
        default = [r for r in common.objects(out) if r.get('fixture') == 'thrash_probe' and r.get('event') == 'default']
        q.check('th-info-swap-disk-non-rotational-by-default', default and default[-1].get('rotational') == 0, default)   # the device offered DEV_BLK_F_NONROT and the overlay driver took it
        q.check('th-info-ran', row.get('status') == 0 and res, dict(status=row.get('status'), out=out[-600:]))
    q.gate('th-info', info)

    def mx():
        for rep in range(repeats):
            for lru in lrus:
                for rot in ((1, 0) if rep % 2 == 0 else (0, 1)):          # the order alternates: the first run after a boot pays for cold zswap/host caches
                    label = f'lru{lru}-rot{rot}-r{rep}'
                    row, out = q.probe(label, 'run', str(lru), str(rot), str(hot), str(cold), str(anon), str(ops), seconds=900)
                    res = results(out)
                    errs = [r for r in common.objects(out) if r.get('fixture') == 'thrash_probe' and r.get('event') == 'error']
                    q.emit(dict(kind='thrash-run', label=label, status=row.get('status'), errors=errs, result=res[-1] if res else None))
                    q.check('th-run-complete-' + label, row.get('status') == 0 and res, dict(status=row.get('status'), errors=errs, out=out[-400:]))
                    if res:
                        runs.append(res[-1])
        log = q.logs('th-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('th-kernel-log-clean', not bad, bad[:12])
    q.gate('th-matrix', mx)

    def compare():
        def mean(sel, key):
            v = [r[key] for r in runs if sel(r)]
            return sum(v) / len(v) if v else None
        out = {}
        for key in ('elapsed_ms', 'majflt', 'workingset_refault_file', 'workingset_refault_anon', 'pswpin', 'pswpout', 'zswpin', 'zswpout', 'swap_ra', 'swap_ra_hit', 'pgsteal_direct', 'psi_some_ms'):
            for lru in lrus:
                for rot in (1, 0):
                    out.setdefault(key, {})[f'lru{lru}_rot{rot}'] = mean(lambda r, lru=lru, rot=rot: r['lru_gen'] == lru and r['rotational'] == rot, key)
        q.emit(dict(kind='thrash-compare', runs=len(runs), mean=out))
        q.check('th-compare-have-all', all(v is not None for v in out.get('elapsed_ms', {}).values()), out.get('elapsed_ms'))
    q.gate('th-compare', compare)


def knob_matrix(q):
    """THRASH_KNOBS="base:;zstd:zswap.compressor=zstd;lz4:zswap.compressor=lz4,..." (sets separated by ';', each `name:key=value,key=value`; keys in fixtures/thrash_probe.c apply_knobs): the same
    squeeze once per set and repeat, sets interleaved so no set always pays for the cold start; the rows carry refaults, major faults, swap-ins and the latency of the anonymous misses."""
    hot, cold, anon, ops = SHAPE
    if os.environ.get('THRASH_SHAPE'):
        hot, cold, anon, ops = (int(x) for x in os.environ['THRASH_SHAPE'].split(','))
    repeats = int(os.environ.get('THRASH_REPEATS', '3'))
    sets = []
    for item in os.environ['THRASH_KNOBS'].split(';'):
        name, _, spec = item.partition(':')
        sets.append((name.strip(), spec.strip()))
    runs = []

    def mx():
        first = True
        for rep in range(repeats):
            order = sets if rep % 2 == 0 else list(reversed(sets))
            for name, spec in order:
                label = f'{name}-r{rep}'
                if os.environ.get('THRASH_REBOOT') and not first:
                    # A run leaves the guest in a state the next one inherits (zswap pool, fragmentation, slab): the elapsed time of the same squeeze is 2.6 s on a fresh boot and 30-75 s
                    # after a run.  Every run starts from a fresh boot, so the sets are compared from the same state.
                    q.control('rb-' + label + '-halt', 'halt', required=True)
                    q.control('rb-' + label + '-reset', 'reset')
                    q.boot_fixture_init()
                first = False
                row, out = q.probe(label, 'run', '-1', '-1', str(hot), str(cold), str(anon), str(ops), '/dev/vdc', '/dev/vdd', spec or 'none=0', seconds=900)
                res = results(out)
                errs = [r for r in common.objects(out) if r.get('fixture') == 'thrash_probe' and r.get('event') in ('error', 'knob', 'defaults', 'seqread')]
                q.emit(dict(kind='thrash-knob-run', label=label, name=name, status=row.get('status'), events=errs, result=res[-1] if res else None))
                if not (row.get('status') == 0 and res):          # a failed run is a row, not the end of the sweep (the guest is rebooted for the next one)
                    q.emit(dict(kind='thrash-knob-run-failed', label=label, status=row.get('status'), out=out[-600:]))
                if res:
                    runs.append((name, res[-1]))
        log = q.logs('th-knob-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('th-knob-kernel-log-clean', not bad, bad[:12])
    q.gate('th-knobs', mx)

    def compare():
        out = {}
        for key in ('elapsed_ms', 'majflt', 'workingset_refault_file', 'workingset_refault_anon', 'pswpin', 'pswpout', 'zswpin', 'zswpout', 'swap_ra', 'swap_ra_hit', 'pgsteal_direct', 'psi_some_ms',
                    'anon_slow_n', 'anon_slow_mean_us', 'anon_slow_p99_us', 'anon_max_us', 'zswap_kb', 'zswapped_kb'):
            for name, _ in sets:
                v = [r[key] for n, r in runs if n == name and key in r]
                out.setdefault(key, {})[name] = (sum(v) / len(v)) if v else None
        q.emit(dict(kind='thrash-knob-compare', runs=len(runs), mean=out))
        q.check('th-knob-compare-have-all', all(v is not None for v in out.get('elapsed_ms', {}).values()), out.get('elapsed_ms'))
    q.gate('th-knobs-compare', compare)


def main():
    q = Thrash()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    if os.environ.get('THRASH_KNOBS'):
        q.planned = ['k0-loader', 'th-knobs', 'th-knobs-compare']
        return base.run_guarded(q, knob_matrix)
    q.planned = ['k0-loader', 'th-info', 'th-matrix', 'th-compare']
    return base.run_guarded(q, matrix)


if __name__ == '__main__':
    sys.exit(main())
