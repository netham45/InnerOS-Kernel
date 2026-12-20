#!/usr/bin/env python3
"""Swap-in cost of the LKL guest against a console-like host read time, on a native FreeBSD tier with the REAL guest kernel and the core's file backend.

`fixtures/blk_probe.c swapin` makes a swap device of the data disk (vdc), fills anonymous memory with incompressible data, pages all of it out (MADV_PAGEOUT) and then has N threads touch every
page once (sequential / random / random 16-page runs), reporting the touch latency, the elapsed time and the /proc/vmstat deltas (pswpin, swap_ra, swap_ra_hit).  The tier's host read is a few
microseconds where the console's is 0.6-2.4 ms (docs/PS5_BLK_PATH_ANALYSIS.md section 7), so the core-test blob has a latency model: `blk_read_delay_us=N blk_read_jitter_us=J
blk_read_delay_unit=2` on the guest command line make every host read of vdc sleep N + U(0..J) us on its worker (core/dev/dev_blk_file.c file_test_read_delay).  The real worker count, read
lanes and virtqueues are in the path; only the device time is modelled.  zswap is off: this is the disk path.

NOT console evidence: it measures what the guest and the core do with a given host latency, not Sony's BFS.

  SWAPIN_DELAY_US=1000 SWAPIN_JITTER_US=1000 python3 scripts/core-swapin.py --slot 4 --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1024 --smp 4 --ncpus 4 --output artifacts/swapin.jsonl
  SWAPIN_PLAN="1/rand/page-cluster=0/128;4/rand/page-cluster=3/128"   (threads/pattern/knobs/MiB, ';' separated; the default is the matrix in plan())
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

bp.DATA_MIB = 640
DELAY = os.environ.get('SWAPIN_DELAY_US', '0')
JITTER = os.environ.get('SWAPIN_JITTER_US', '0')


def plan():
    env = os.environ.get('SWAPIN_PLAN')
    if env:
        return [tuple(item.split('/')) for item in env.split(';') if item]
    rows = []
    for threads in ('1', '4', '16'):
        for pattern in ('seq', 'run16', 'rand'):
            for pc in ('0', '3', '5'):
                rows.append((threads, pattern, f'page-cluster={pc}', '128'))
    return rows


def results(text):
    return [r for r in common.objects(text) if r.get('fixture') == 'blk_probe' and r.get('event') == 'result' and r.get('mode') == 'swapin']


def matrix(q):
    got = []

    def devs():
        row, out = q.probe('devs', 'devs', seconds=60)
        found = bp.lines(out, 'dev')
        want = str(bp.DATA_MIB * 2048)
        match = [d['name'] for d in found if d.get('sectors') == want]
        q.check('si-data-disk', len(match) == 1, dict(devs=found, want=want), blocked=True)
        bp.DATA = '/dev/' + match[0]
        q.emit(dict(kind='swapin-setup', dev=bp.DATA, delay_us=DELAY, jitter_us=JITTER, plan=len(plan())))
    q.gate('si-devs', devs)

    def ra_runs():
        # SWAPIN_RA="32,128,512": the data disk's read_ahead_kb against (a) a sequential read() in 4 KiB and 64 KiB calls (a game's fread / read of its pak files) and (b) 4 threads touching a mapped
        # file with the kernel's read-around: pages/s, mean fault latency, and the device volume pgpgin_kb against the bytes the threads used.
        span = '256'
        row, out = q.probe('fill', 'fill', bp.DATA, span, seconds=600)
        q.check('si-fill', row.get('status') == 0, dict(status=row.get('status'), out=out[-300:]))
        for ra in os.environ['SWAPIN_RA'].split(','):
            for label, argv in ((f'seq4k-ra{ra}', ('buf', bp.DATA, span, ra, '4')), (f'seq64k-ra{ra}', ('buf', bp.DATA, span, ra, '64')),
                                (f'mapped-seq-t4-ra{ra}', ('fault', bp.DATA, '4', '4', span, '0')), (f'mapped-random-t4-ra{ra}', ('fault', bp.DATA, '4', '4', span, '1')), (f'mapped-random-readaround-t4-ra{ra}', ('fault', bp.DATA, '4', '4', span, '2'))):
                if label.startswith('mapped'):
                    q.probe('setra-' + label, 'buf', bp.DATA, '1', ra, '1024', seconds=60)      # sets read_ahead_kb; the mapped runs read the ra the kernel now has
                row, out = q.probe(label, *argv, seconds=300)
                res = [r for r in common.objects(out) if r.get('fixture') == 'blk_probe' and r.get('event') == 'result']
                q.emit(dict(kind='swapin-ra', label=label, ra_kb=int(ra), delay_us=DELAY, jitter_us=JITTER, status=row.get('status'), result=res[-1] if res else None))
                q.check('si-ra-' + label, row.get('status') == 0 and res, dict(status=row.get('status'), out=out[-300:]))

    def cold_runs():
        # SWAPIN_COLD="anon_mib/file_mib/passes" SWAPIN_COLD_KNOBS="swappiness=10;swappiness=60;swappiness=100": idle anonymous memory next to a file read again and again with too little page cache
        # (a game's level loads beside Discord / steamwebhelper / plasma).  Pass times and the file pages re-read per pass; the file is read from the root disk (vda) and the swap space is the data disk: run with blk_read_delay_unit=98 so both are slow.
        anon, filemib, passes = os.environ['SWAPIN_COLD'].split('/')
        for knobs in os.environ.get('SWAPIN_COLD_KNOBS', 'swappiness=60').split(';'):
            row, out = q.probe('cold-' + knobs, 'coldanon', '/dev/vda', bp.DATA, anon, filemib, passes, knobs, seconds=900)
            objs = common.objects(out)
            res = [r for r in objs if r.get('fixture') == 'blk_probe' and r.get('event') == 'result' and r.get('mode') == 'coldanon']
            pas = [r for r in objs if r.get('fixture') == 'blk_probe' and r.get('event') == 'coldpass']
            q.emit(dict(kind='swapin-cold', knobs=knobs, delay_us=DELAY, jitter_us=JITTER, status=row.get('status'), passes=pas, result=res[-1] if res else None,
                        errors=bp.lines(out, 'error')))
            q.check('si-cold-' + knobs, row.get('status') == 0 and res, dict(status=row.get('status'), out=out[-300:]))

    def runs():
        if os.environ.get('SWAPIN_COLD'):
            cold_runs()
            return
        if os.environ.get('SWAPIN_RA'):
            ra_runs()
            return
        for threads, pattern, knobs, mib in plan():
            label = f'{pattern}-t{threads}-{knobs}-{mib}m'
            row, out = q.probe(label, 'swapin', bp.DATA, mib, threads, pattern, knobs, seconds=900)
            res = results(out)
            q.emit(dict(kind='swapin-run', label=label, status=row.get('status'), delay_us=DELAY, jitter_us=JITTER, errors=bp.lines(out, 'error'), result=res[-1] if res else None))
            q.check('si-run-' + label, row.get('status') == 0 and res, dict(status=row.get('status'), out=out[-400:]))
            if res:
                got.append((label, res[-1]))
        log = q.logs('si-log')
        bad = [line for line in log.splitlines() if bp.BAD_KERNEL.search(line)]
        q.check('si-kernel-log-clean', not bad, bad[:12])
    q.gate('si-runs', runs)

    def summary():
        keys = ('pages_per_s', 'mean_us', 'p50_us', 'p99_us', 'elapsed_ms', 'pswpin', 'swap_ra', 'swap_ra_hit', 'pgmajfault')
        q.emit(dict(kind='swapin-summary', delay_us=DELAY, jitter_us=JITTER, rows={label: {k: r.get(k) for k in keys} for label, r in got}))
        q.check('si-have-all', os.environ.get('SWAPIN_RA') is not None or os.environ.get('SWAPIN_COLD') is not None or len(got) == len(plan()), len(got))
    q.gate('si-summary', summary)


def main():
    if DELAY != '0' or JITTER != '0':
        sys.argv += ['--cmdline', f'loglevel=7 blk_read_delay_us={DELAY} blk_read_jitter_us={JITTER} blk_read_delay_unit=2 ' + os.environ.get('SWAPIN_CMDLINE', '')]
    q = bp.Blkprobe()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'si-devs', 'si-runs', 'si-summary']
    return base.run_guarded(q, matrix)


if __name__ == '__main__':
    sys.exit(main())
