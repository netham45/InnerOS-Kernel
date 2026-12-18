#!/usr/bin/env python3
"""virtio-balloon on a native FreeBSD tier with the REAL guest kernel (docs/PS5_GPU_BALLOON.md): the stock Linux driver bound to the core's balloon device, driven end to end.

A TEST-ONLY blob (`core/build/private.py --name N --core-test 1`; the guest kernel carries CONFIG_VIRTIO_BALLOON from config/lkl-systemd.config) adds the device when the BOOT
command line has `lkl_balloon_test=1` (core/dev/dev_balloon.c test owner: the same tracker, floor and guest-pressure worker as the PS5 owner, over plain guest RAM; every page the
guest gives away is filled with a pattern and re-verified on deflate, GET and PUT, so a guest write into the balloon is counted and logged as `core: balloon test: frame N changed`).
`lklctl balloon ...` plays gpud.  Two boots of the Ubuntu guest with the fixture PID 1:

  boot 1 (floor on)
    bl-info        the balloon code is in the guest kernel and the driver bound the device
    bl-inflate     TARGET -> the guest's balloon reaches it (the stock driver inflates 4 KiB pages; time recorded); no page of it was written by the guest
    bl-lend        GET 16 KiB groups, hold, PUT every one: complete groups exist (dust measured), the guest never wrote into a lent page
    bl-large       a large buffer's worth of groups (4/5 of the balloon, hundreds of MiB) lent at once: the GET rate, every one returned
    bl-floor       with groups on loan a shrink to 0 is clamped to the floor, the guest deflates down to it, no deflate is left blocked on a lent group, the loans return clean
    bl-runs        the guest driver inflates 2 MiB blocks: runs of >= 128 consecutive groups exist; GET_RUN lends one as a unit (pattern-checked), PUT_RUN returns it, more than exist is refused
    bl-pressure    a guest memory hog (integrity-checked) squeezes the guest: the core's worker lowers the target by itself, the guest is not OOM-killed, nothing is corrupt
  boot 2 (lkl_balloon_test=nofloor: the owner reports no floor)
    bl-refault     a guest thrashing its page cache (a sparse file larger than its RAM, read over and over) with MemAvailable high: the core reads the refault statistic and the whole balloon goes back
    bl-blocked     a shrink below a lent group: the guest's deflate waits (QUERY names the group) and completes only after the PUT
    bl-halt-lent   HALT with a loan out is refused (EBUSY) and goes through after the PUT

Everything lands in the JSONL ledger.  NOT release evidence on its own: the blob is test-only and the tier is a VM.

  python3 scripts/core-balloon.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1536 --output artifacts/balloon-<tier>.jsonl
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

U64_MAX = 2 ** 64 - 1
# The guest's hung-task report for its idle host1 / lkl-launcher kernel threads (every 5 s from ~10 s uptime) is not a balloon event: only an OOM, a crash or a balloon driver complaint is.
BAD_KERNEL = re.compile(r'(?i)(Out of memory|oom-kill|Oops|BUG:|WARNING: CPU|Kernel panic|general protection|virtio_balloon.*(fail|error|bad)|balloon.*invalid)')
CORRUPT = re.compile(r'core: balloon test: frame \d+ changed')


class Balloon(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'balloon')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None
        self.mode = '1'

    def boot_fixture_init(self):
        self.args.cmdline = (self.args.cmdline + ' lkl_balloon_test=' + self.mode).strip()
        super().boot_fixture_init()

    # ---- helpers --------------------------------------------------------------------------------------------------------------------------------------------------
    def balloon_rows(self, step, *argv, required=True):
        rows = self.control(step, 'balloon', *argv, required=required)
        return [r for r in rows if r.get('operation') == 'balloon']

    def query(self, label):
        rows = self.balloon_rows('bl-query-' + label, 'query')
        row = rows[-1] if rows else None
        self.emit(dict(kind='balloon-query', label=label, row=row))
        return row

    def probe(self, label, *argv, wait=True):
        mark = len(self.console_text)
        pid = self.spawn('bl-' + label, '/mnt/fixtures/balloon_probe-linux', *argv)
        if not wait:
            return pid, mark
        row = self.wait('bl-' + label + '-wait', pid, expected_status=None)
        return row, self.console_text[mark:]

    def script(self, step, text, limit=300):
        """A FreeBSD sh script on the VM (the controller side: several lklctl calls, some in the background)."""
        row = self.run(step, 'sh -c ' + shlex.quote(text), limit, required=False)
        return row, [r for r in common.objects(row.get('stdout', '')) if r.get('operation') == 'balloon']

    def log_clean(self, label):
        log = self.logs('bl-log-' + label)
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        self.check('bl-kernel-log-clean-' + label, not bad, bad[:12])
        corrupt = [line for line in log.splitlines() if CORRUPT.search(line)]
        self.check('bl-no-guest-write-into-balloon-' + label, not corrupt, corrupt[:8])
        return log


def boot1(q):
    ram = q.args.ram_mib
    ctl = shlex.quote(q.ctl_path)
    cap_pages = ram * 256 // 4                       # the core's cap: 25 % of RAM in 4 KiB pages
    inflate_pages = min(8192, cap_pages)

    def info():
        row, out = q.probe('info', 'info')
        rows = [r for r in common.objects(out) if r.get('fixture') == 'balloon_probe' and r.get('event') == 'info']
        q.check('bl-info-balloon-in-kernel', row.get('status') == 0 and rows and rows[-1].get('vmstat_balloon') == 1, dict(status=row.get('status'), rows=rows, out=out[-600:]))
        q.info0 = rows[-1] if rows else {}
    q.gate('bl-info', info)

    def inflate():
        started = time.monotonic()
        rows = q.balloon_rows('bl-inflate-target', 'target', str(inflate_pages))
        q.check('bl-inflate-target-accepted', rows and rows[-1].get('errno') == 0 and rows[-1].get('target') == inflate_pages, rows)
        rows = q.balloon_rows('bl-inflate-wait', 'wait-actual-ge', str(inflate_pages), '60000', required=False)
        seconds = time.monotonic() - started
        q.emit(dict(kind='balloon-timing', what='inflate', pages=inflate_pages, seconds=seconds))
        q.check('bl-inflate-reached', rows and rows[-1].get('action') == 'wait-ok', rows)
        row, out = q.probe('info2', 'info')
        info2 = next((r for r in common.objects(out) if r.get('event') == 'info'), {})
        q.check('bl-inflate-vmstat', info2.get('balloon_inflate', 0) >= inflate_pages, info2)
        q.check('bl-inflate-no-migration', info2.get('balloon_migrate', 0) == 0, info2)
        q.log_clean('inflate')
    q.gate('bl-inflate', inflate)

    def lend():
        row, rows = q.script('bl-lend', f'{ctl} balloon lend 200 1500', 120)
        got = next((r for r in rows if r.get('action') == 'lend-got'), {})
        put = next((r for r in rows if r.get('action') == 'lend-put'), {})
        q.emit(dict(kind='balloon-lend', got=got, put=put, rows=rows[-6:]))
        q.check('bl-lend-groups', got.get('got', 0) >= 100, got)               # complete 16 KiB groups exist: the dust is not everything
        q.check('bl-lend-returned', put.get('put_failed') == 0 and put.get('returned') == got.get('got'), put)
        q.query('after-lend')
        q.log_clean('lend')
    q.gate('bl-lend', lend)

    def large():
        """A large buffer's worth of groups at once (a device-local overflow of hundreds of MiB): complete groups for most of the balloon, the GET rate, every one returned."""
        rows = q.balloon_rows('bl-large-target', 'target', str(cap_pages))
        # the core's raise guard takes at most half of the guest's MemAvailable above its guard: the target it keeps may be under the cap
        pages = rows[-1].get('target', 0) if rows else 0
        q.check('bl-large-target-kept-a-large-balloon', pages >= cap_pages // 2, rows)
        rows = q.balloon_rows('bl-large-inflated', 'wait-actual-ge', str(pages), '90000', required=False)
        q.check('bl-large-inflated', rows and rows[-1].get('action') == 'wait-ok', rows)
        groups = pages // 4 * 8 // 10                           # four fifths of the balloon in groups: dust is the rest
        row, rows = q.script('bl-large-lend', f'{ctl} balloon lend {groups} 500', 300)
        got = next((r for r in rows if r.get('action') == 'lend-got'), {})
        put = next((r for r in rows if r.get('action') == 'lend-put'), {})
        q.emit(dict(kind='balloon-large', groups=groups, got=got, put=put))
        q.check('bl-large-groups', got.get('got', 0) >= groups * 9 // 10, got)
        q.check('bl-large-returned', put.get('put_failed') == 0 and put.get('returned') == got.get('got'), put)
        q.balloon_rows('bl-large-release', 'target', '0')
        rows = q.balloon_rows('bl-large-release-wait', 'wait-actual-le', '0', '90000', required=False)
        q.check('bl-large-balloon-empty', rows and rows[-1].get('action') == 'wait-ok', rows)
        q.log_clean('large')
    q.gate('bl-large', large)

    def floor():
        q.balloon_rows('bl-floor-target', 'target', str(inflate_pages))        # bl-large left the balloon empty
        rows = q.balloon_rows('bl-floor-inflated', 'wait-actual-ge', str(inflate_pages), '60000', required=False)
        q.check('bl-floor-inflated', rows and rows[-1].get('action') == 'wait-ok', rows)
        text = (f'{ctl} balloon lend 100 8000 > /tmp/lend.out 2>&1 & ' 'sleep 3; '
                f'{ctl} balloon query; {ctl} balloon target 0; sleep 1; {ctl} balloon wait-actual-le 2048 30000; {ctl} balloon query; wait; cat /tmp/lend.out')
        row, rows = q.script('bl-floor', text, 200)
        target = next((r for r in rows if r.get('action') == 'target'), {})
        got = next((r for r in rows if r.get('action') == 'lend-got'), {})
        put = next((r for r in rows if r.get('action') == 'lend-put'), {})
        waited = next((r for r in rows if r.get('action', '').startswith('wait-')), {})
        queries = [r for r in rows if r.get('action') == 'query']
        q.emit(dict(kind='balloon-floor', target=target, got=got, put=put, waited=waited, queries=queries))
        q.check('bl-floor-loans-out', got.get('got', 0) >= 50, got)
        q.check('bl-floor-clamped', 0 < target.get('target', 0) < inflate_pages, target)         # asked for 0, kept above the deepest lent group
        q.check('bl-floor-guest-deflated-to-it', waited.get('action') == 'wait-ok', waited)
        q.check('bl-floor-no-deflate-blocked', all(r.get('reclaim_off') == U64_MAX for r in queries), queries)
        q.check('bl-floor-loans-returned', put.get('put_failed') == 0 and put.get('returned') == got.get('got'), put)
        rows = q.balloon_rows('bl-floor-release', 'target', '0')
        q.check('bl-floor-released', rows and rows[-1].get('target') == 0, rows)              # nothing lent now: the floor is gone
        rows = q.balloon_rows('bl-floor-release-wait', 'wait-actual-le', '0', '60000', required=False)
        q.check('bl-floor-balloon-empty', rows and rows[-1].get('action') == 'wait-ok', rows)
        q.log_clean('floor')
    q.gate('bl-floor', floor)

    def runs():
        # The guest driver (kernel/drivers/virtio/virtio_balloon.c, F_LKL_RUNS) inflates 2 MiB blocks, so consecutive groups are ready: the host lends a whole run
        # as ONE unit (the exportable-blob route).  The core's test owner writes the GPU's pattern across it; the guest must not touch it.
        q.balloon_rows('bl-runs-target', 'target', str(inflate_pages))
        rows = q.balloon_rows('bl-runs-inflated', 'wait-actual-ge', str(inflate_pages), '60000', required=False)
        q.check('bl-runs-inflated', rows and rows[-1].get('action') == 'wait-ok', rows)
        info = q.balloon_rows('bl-runs-query', 'runs')[-1]
        longest, ready = info.get('target', 0), info.get('actual', 0)
        q.emit(dict(kind='balloon-runs', longest=longest, ready=ready, inflate_pages=inflate_pages))
        q.check('bl-runs-2mib-blocks', info.get('errno') == 0 and longest >= 128, info)         # >= 2 MiB consecutive (128 groups): the driver took order-9 blocks
        n = min(longest, 1024)
        row, rows = q.script('bl-runs-lend', f'{ctl} balloon lend-run {n} 1500', 120)
        got = next((r for r in rows if r.get('action') == 'lend-run-get'), {})
        put = next((r for r in rows if r.get('action') == 'lend-run-put'), {})
        q.emit(dict(kind='balloon-run-lend', want=n, got=got, put=put))
        q.check('bl-runs-lent', got.get('errno') == 0 and got.get('actual') == n and got.get('guest_off', 1) % 16384 == 0 and got.get('epoch', 0) != 0, got)
        q.check('bl-runs-returned', put.get('errno') == 0, put)
        rows = q.balloon_rows('bl-runs-too-long', 'get-run', str(ready + 1), required=False)
        q.check('bl-runs-refuses-more-than-exist', rows and rows[-1].get('errno') != 0, rows)    # EBUSY: never a partial or non-contiguous run
        q.query('after-runs')
        q.log_clean('runs')
        q.balloon_rows('bl-runs-release', 'target', '0')
        rows = q.balloon_rows('bl-runs-release-wait', 'wait-actual-le', '0', '60000', required=False)
        q.check('bl-runs-balloon-empty', rows and rows[-1].get('action') == 'wait-ok', rows)
    q.gate('bl-runs', runs)


    def pressure():
        start = min(49152, cap_pages)
        q.balloon_rows('bl-pressure-target', 'target', str(start))
        rows = q.balloon_rows('bl-pressure-inflated', 'wait-actual-ge', str(start), '90000', required=False)
        q.check('bl-pressure-inflated', rows and rows[-1].get('action') == 'wait-ok', rows)
        mark = len(q.console_text)
        # The guest's hog and the wait for the balloon to empty start in the same VM shell: the time between them is the core's response to a guest that allocates as fast as it can
        # (MemAvailable falls under half its floor: hard pressure, the whole balloon goes back at once).
        text = f'{ctl} spawn --console /mnt/fixtures/balloon_probe-linux hog 40 64; {ctl} balloon wait-actual-le 0 30000; {ctl} balloon query'
        row = q.run('bl-pressure-start', text, 120, required=False)
        objs = common.objects(row.get('stdout', ''))
        spawned = next((o for o in objs if o.get('operation') == 'spawn'), {})
        waited = next((o for o in objs if o.get('action') in ('wait-ok', 'wait-timeout')), {})
        q.emit(dict(kind='balloon-response', pages=start, waited=waited))
        q.check('bl-pressure-hog-spawned', spawned.get('pid', 0) > 1, objs)
        q.check('bl-pressure-balloon-emptied', waited.get('action') == 'wait-ok', waited)
        q.check('bl-pressure-response-fast', waited.get('elapsed_ms', 10 ** 9) < 3000, waited)    # was 3 s+ at 64 MiB a tick; now the snapshot after the guest's pressure
        done = q.wait('bl-hog-wait', spawned['pid'], expected_status=None)
        out = q.console_text[mark:]
        finished = [r for r in common.objects(out) if r.get('event') == 'done']
        progress = [r for r in common.objects(out) if r.get('event') == 'hog']
        q.emit(dict(kind='balloon-hog', status=done.get('status'), done=finished, avail_min_mib=min([r.get('avail_mib', 0) for r in progress] or [0])))
        q.check('bl-pressure-hog-ok', done.get('status') == 0 and finished and finished[-1].get('ok') is True and finished[-1].get('corrupt_words') == 0, dict(status=done.get('status'), done=finished))
        q.log_clean('pressure')
        q.balloon_rows('bl-pressure-release', 'target', '0')
    q.gate('bl-pressure', pressure)

    # Last in the boot: its hard pressure holds the next raise for 30 s and more (the guest won), so a later gate's inflate would be refused.
    def refault():
        # A guest thrashing its page cache (a sparse file larger than its RAM read over and over: every pass refaults what the last one evicted) with MemAvailable high -- the cache counts
        # as available -- is pressure the core reads from the driver's refault statistic (workingset_refault_file): the balloon goes back and the reserve is not held.
        pages = inflate_pages
        # the pressure gate's hog left a hold on raises (the guest won): wait it out
        row, rows = q.script('bl-refault-target', f'{ctl} balloon raise {pages} 100000', 150)
        q.check('bl-refault-raise-accepted', any(r.get('action') == 'raise-ok' for r in rows), rows)
        rows = q.balloon_rows('bl-refault-inflated', 'wait-actual-ge', str(pages), '60000', required=False)
        q.check('bl-refault-inflated', rows and rows[-1].get('action') == 'wait-ok', rows)
        mark = len(q.console_text)
        text = (f'{ctl} spawn --console /mnt/fixtures/balloon_probe-linux refault 40 {q.args.ram_mib * 4 // 3}; '
                f'{ctl} balloon wait-actual-le 0 30000; {ctl} balloon query')
        row = q.run('bl-refault-start', text, 120, required=False)
        objs = common.objects(row.get('stdout', ''))
        spawned = next((o for o in objs if o.get('operation') == 'spawn'), {})
        waited = next((o for o in objs if o.get('action') in ('wait-ok', 'wait-timeout')), {})
        q.emit(dict(kind='balloon-refault-response', pages=pages, waited=waited))
        q.check('bl-refault-spawned', spawned.get('pid', 0) > 1, objs)
        done = q.wait('bl-refault-wait', spawned['pid'], expected_status=None)
        out = q.console_text[mark:]
        events = [r for r in common.objects(out) if r.get('event') in ('refault', 'refault_start')]
        finished = [r for r in common.objects(out) if r.get('event') == 'done']
        q.emit(dict(kind='balloon-refault', status=done.get('status'), done=finished, events=events[:2] + events[-10:]))
        q.check('bl-refault-balloon-emptied', waited.get('action') == 'wait-ok', dict(waited=waited, events=events[:2] + events[-4:], done=finished))
        q.check('bl-refault-guest-thrashed', finished and finished[-1].get('ok') is True and finished[-1].get('refaults', 0) > 2048, finished)
        # the response is the refault statistic's, not memory pressure: MemAvailable stayed far above the core's floors (256 MiB soft, 128 MiB hard)
        q.check('bl-refault-not-memory-pressure', finished and finished[-1].get('min_avail_mib', 0) > 300, finished)
        q.log_clean('refault')
        q.balloon_rows('bl-refault-release', 'target', '0')
    q.gate('bl-refault', refault)


def boot2(q):
    ctl = shlex.quote(q.ctl_path)
    pages = 8192

    def blocked():
        rows = q.balloon_rows('bl-blocked-target', 'target', str(pages))
        rows = q.balloon_rows('bl-blocked-inflated', 'wait-actual-ge', str(pages), '60000', required=False)
        q.check('bl-blocked-inflated', rows and rows[-1].get('action') == 'wait-ok', rows)
        text = (f'{ctl} balloon lend 50 12000 > /tmp/lend.out 2>&1 & ' 'sleep 3; '
                f'{ctl} balloon target 0; {ctl} balloon wait-reclaim 30000; {ctl} balloon query; sleep 1; {ctl} balloon query; wait; cat /tmp/lend.out')
        row, rows = q.script('bl-blocked-lend', text, 240)
        got = next((r for r in rows if r.get('action') == 'lend-got'), {})
        put = next((r for r in rows if r.get('action') == 'lend-put'), {})
        reclaim = next((r for r in rows if r.get('action') == 'reclaim-seen'), {})
        queries = [r for r in rows if r.get('action') == 'query']
        q.emit(dict(kind='balloon-blocked', got=got, put=put, reclaim=reclaim, queries=queries))
        q.check('bl-blocked-loans-out', got.get('got', 0) >= 20, got)
        q.check('bl-blocked-deflate-waits-on-a-lent-group', reclaim.get('action') == 'reclaim-seen' and reclaim.get('reclaim_off') != U64_MAX, reclaim)
        q.check('bl-blocked-guest-still-holds-pages', queries and all(r.get('actual', 0) > 0 for r in queries), queries)
        q.check('bl-blocked-loans-returned', put.get('put_failed') == 0 and put.get('returned') == got.get('got'), put)
        rows = q.balloon_rows('bl-blocked-completes', 'wait-actual-le', '0', '60000', required=False)
        q.check('bl-blocked-deflate-completes-after-put', rows and rows[-1].get('action') == 'wait-ok', rows)
        q.log_clean('blocked')
    q.gate('bl-blocked', blocked)


def halt_lent(q):
    ctl = shlex.quote(q.ctl_path)

    def gate():
        rows = q.balloon_rows('bl-halt-target', 'target', '4096')
        rows = q.balloon_rows('bl-halt-inflated', 'wait-actual-ge', '4096', '60000', required=False)
        q.check('bl-halt-inflated', rows and rows[-1].get('action') == 'wait-ok', rows)
        text = (f'{ctl} balloon lend 20 15000 > /tmp/lend.out 2>&1 & ' 'sleep 3; '
                f'echo HALT_BEGIN; {ctl} halt; echo HALT_RC=$?; wait; cat /tmp/lend.out')
        row, rows = q.script('bl-halt-with-loan', text, 240)
        out = row.get('stdout', '') + row.get('stderr', '')
        got = next((r for r in rows if r.get('action') == 'lend-got'), {})
        put = next((r for r in rows if r.get('action') == 'lend-put'), {})
        q.emit(dict(kind='balloon-halt-lent', got=got, put=put, out_tail=out[-1500:]))
        q.check('bl-halt-loans-out', got.get('got', 0) >= 10, got)
        q.check('bl-halt-refused-with-a-loan-out', 'HALT_BEGIN' in out and 'HALT_RC=0' not in out and re.search(r'"operation":"halt","errno":16', out) is not None, out[-800:])
        q.check('bl-halt-loans-returned', put.get('put_failed') == 0 and put.get('returned') == got.get('got'), put)
        q.control('bl-halt-after-put', 'halt')
        q.expect_state('bl-halted-after-put', 4)
    q.gate('bl-halt-lent', gate)


def balloon(q):
    q.mode = '1'
    boot1(q)
    q.control('boot1-halt', 'halt', required=False)
    q.expect_state('boot1-halted', 4)
    q.control('boot1-reset', 'reset')
    q.expect_state('boot1-reset-booting', 1)
    q.mode = 'nofloor'
    q.args.cmdline = q.args.cmdline.replace(' lkl_balloon_test=1', '')
    q.boot_fixture_init()
    boot2(q)
    halt_lent(q)


def main():
    q = Balloon()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'bl-info', 'bl-inflate', 'bl-lend', 'bl-large', 'bl-floor', 'bl-pressure', 'bl-blocked', 'bl-halt-lent']
    return base.run_guarded(q, balloon)


if __name__ == '__main__':
    sys.exit(main())
