#!/usr/bin/env python3
"""virtio-balloon on a native FreeBSD tier with a REAL guest kernel (docs/PS5_GPU_BALLOON.md): inflate / deflate cycles of the stock Linux driver under memory pressure, with the guest staying healthy.

A TEST-ONLY blob built with `core/build/private.py --core-test 1 --quartet-shim 1 --balloon 1` (the quartet kernel carries CONFIG_VIRTIO_BALLOON; the blob has the balloon device, LKL_CTL_BALLOON and the
test op LKL_CTL_TEST_BALLOON) boots the stock Ubuntu root with the fixture PID 1.  BEFORE BOOT `lklctl balloon config --enable ...` adds the device.  Then, in ONE boot:

  bl-info            the balloon code is in the guest kernel (vmstat); MemTotal / MemAvailable / balloon_* vmstat counters
  bl-query-idle      the core sees a running driver and a statistics snapshot (MemTotal ~ RAM)
  bl-gpud-idle       `lklctl balloon gpud` (a stand-in for gpud: GET, writes a pattern into every lent window with the test op, polls like the trim timer, verifies the pattern, PUT) against an idle guest:
                     every grant complete, zero mismatches (the guest never wrote into a lent page), the guest deflates after the PUTs (balloon_bytes back to 0), vmstat inflate == deflate
  bl-floor           a guest memory hog (fixtures/balloon_probe.c hog, integrity-checked) leaves less than the floor available: GET is refused, nothing is asked of the guest, the PRESSURE bit is set
  bl-borrowed        the controller holds memory FIRST, then the hog's demand rises: the core sees availability under the floor, asks for memory back (reclaim), the stand-in controller returns it, the
                     guest deflates and the hog goes on: no mismatch on either side, no corrupt word, no OOM kill, no oops in the kernel log
  bl-frag            a guest with scattered free pages (half of the pages of a 55% anonymous fill given back): how many whole windows the stock driver can still supply (dust ratio, informational), no mismatch
  bl-final           everything returned, balloon empty, HALT clean

Everything lands in the JSONL ledger (`kind: balloon-*`).  NOT release evidence on its own: the blob is test-only and the tier is a VM.

  python3 scripts/core-balloon.py --slot N --tier 14 --blob build/<private>/core-test/lkl-core.bin --ram-mib 1536 --output artifacts/balloon-<tier>-<blob>.jsonl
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

FLOOR_MIB = int(os.environ.get('BALLOON_FLOOR_MIB', 256))
IDLE_MS = int(os.environ.get('BALLOON_IDLE_MS', 1500))
BAD_KERNEL = re.compile(r'(?i)(Out of memory|oom-kill|Oops|BUG:|WARNING: CPU|Kernel panic|general protection|Call Trace)')


class Balloon(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'balloon')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None
        self.ram_mib = None

    def boot_fixture_init(self):
        # the device exists only when CONFIG enabled it before BOOT (the compositor's order: BIND, CONFIG, BOOT)
        self.ram_mib = self.args.ram_mib
        rows = self.control('balloon-config', 'balloon', 'config', '--enable', '--floor-mib', str(FLOOR_MIB), '--reserve-mib', '0', '--idle-ms', str(IDLE_MS),
                            '--dust-pct', '25', '--stats-age-ms', '1500')
        row = next((r for r in rows if r.get('action') == 'config'), None)
        self.check('balloon-config-enabled', row is not None and row.get('enable') == 1, rows)
        super().boot_fixture_init()

    # ---- helpers --------------------------------------------------------------------------------------------------------------------------------------------------
    def query(self, label):
        rows = self.control('bl-query-' + label, 'balloon', 'query')
        row = next((r for r in reversed(rows) if r.get('action') == 'query'), None)
        self.emit(dict(kind='balloon-query', label=label, row=row))
        return row

    def probe(self, label, *argv, wait=True):
        mark = len(self.console_text)
        pid = self.spawn('bl-' + label, '/mnt/fixtures/balloon_probe-linux', *argv)
        if not wait:
            return pid, mark
        row = self.wait('bl-' + label + '-wait', pid, expected_status=None)
        return row, self.console_text[mark:]

    def gpud(self, label, mib, cycles, hold_ms, poll_ms=250, timeout_ms=15000, rest_ms=500, limit=300):
        cmd = shlex.join([self.ctl_path, 'balloon', 'gpud', '--mib', str(mib), '--cycles', str(cycles), '--hold-ms', str(hold_ms), '--poll-ms', str(poll_ms),
                          '--timeout-ms', str(timeout_ms), '--rest-ms', str(rest_ms)])
        row = self.run('bl-gpud-' + label, cmd, limit, required=False)
        rows = common.objects(row.get('stdout', ''))
        summary = next((r for r in reversed(rows) if r.get('action') == 'gpud-summary'), None)
        granted = [r for r in rows if r.get('action') == 'gpud-granted']
        self.emit(dict(kind='balloon-gpud', label=label, exit_status=row.get('exit_status'), summary=summary, grants=[dict(bytes=r.get('bytes'), dust=r.get('dust'), balloon=r.get('balloon'), lent=r.get('lent'),
                       nruns=len(r.get('runs', []))) for r in granted], mismatches=[r for r in rows if r.get('action') == 'gpud-MISMATCH'][:5]))
        return row, summary, granted

    def kernel_log_clean(self, label):
        log = self.logs('bl-log-' + label)
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        self.check('bl-kernel-log-clean-' + label, not bad, bad[:12])
        return log


def balloon(q):
    ram = q.ram_mib

    def info():
        row, out = q.probe('info', 'info')
        rows = [r for r in common.objects(out) if r.get('fixture') == 'balloon_probe' and r.get('event') == 'info']
        q.check('bl-info-balloon-in-kernel', row.get('status') == 0 and rows and rows[-1].get('vmstat_balloon') == 1, dict(status=row.get('status'), rows=rows, out=out[-600:]))      # the driver being up is bl-query-idle's READY bit (DRIVER_OK)
        q.info0 = rows[-1] if rows else {}
    q.gate('bl-info', info)

    def idle_query():
        r = q.query('idle')
        q.check('bl-query-device-ready-stats', r is not None and (r.get('state') & 7) == 7, r)
        total = r.get('guest_total', 0) if r else 0
        q.check('bl-query-guest-total', ram * 1024 * 1024 * 0.8 < total <= ram * 1024 * 1024, dict(guest_total=total, ram_mib=ram))
        q.check('bl-query-epoch', r is not None and r.get('epoch', 0) != 0, r)
    q.gate('bl-query-idle', idle_query)

    def gpud_idle():
        mib = max(64, min(512, ram // 4))
        row, summary, granted = q.gpud('idle', mib, 3, 1500)
        q.check('bl-gpud-idle-exit', row.get('exit_status') == 0 and summary is not None, row.get('stdout', '')[-800:])
        q.check('bl-gpud-idle-no-mismatch', summary is not None and summary.get('mismatches') == 0 and summary.get('touch_errors') == 0, summary)
        q.check('bl-gpud-idle-granted-all', summary is not None and summary.get('gets') == 3 and summary.get('partial') == 0, summary)
        for g in granted:     # the dust left behind by each inflation: how well the stock driver's pages came out as whole 2 MiB windows
            q.emit(dict(kind='balloon-dust', balloon=g.get('balloon'), lent=g.get('lent'), dust=g.get('dust'), idle=g.get('idle')))
        deadline = time.monotonic() + 40
        r = None
        while time.monotonic() < deadline:
            r = q.query('after-idle')
            if r and r.get('balloon') == 0 and r.get('pending_deflates') == 0:
                break
            time.sleep(1)
        q.check('bl-gpud-idle-deflated', r is not None and r.get('balloon') == 0 and r.get('lent') == 0, r)
    q.gate('bl-gpud-idle', gpud_idle)

    def vmstat():
        row, out = q.probe('info2', 'info')
        rows = [r for r in common.objects(out) if r.get('event') == 'info']
        r = rows[-1] if rows else {}
        q.check('bl-vmstat-inflated', r.get('balloon_inflate', 0) > 0, r)
        q.check('bl-vmstat-balanced', r.get('balloon_inflate') == r.get('balloon_deflate'), r)       # every page that went in came back
        q.check('bl-vmstat-no-migration', r.get('balloon_migrate', 0) == 0, r)                          # balloon pages are never migrated
        q.kernel_log_clean('idle')
    q.gate('bl-vmstat', vmstat)

    def floor_refusal():
        """The hog first: the guest has little available, so GET is refused (the floor) and nothing is asked of the guest."""
        leave = max(32, FLOOR_MIB // 2)
        pid, mark = q.probe('hog', 'hog', '30', str(leave), wait=False)
        time.sleep(8)                                              # let the hog take most of the free memory
        row, summary, granted = q.gpud('floor', max(64, ram // 3), 3, 2000, limit=300)
        q.check('bl-floor-gpud-exit', row.get('exit_status') == 0 and summary is not None, row.get('stdout', '')[-800:])
        q.check('bl-floor-refused-not-granted', summary is not None and summary.get('gets') == 0 and summary.get('refused', 0) >= 1 and summary.get('mismatches') == 0, summary)
        waited = q.wait('bl-hog-wait', pid, expected_status=None)
        out = q.console_text[mark:]
        done = [r for r in common.objects(out) if r.get('event') == 'done']
        q.emit(dict(kind='balloon-hog', label='floor', status=waited.get('status'), done=done, progress_tail=[r for r in common.objects(out) if r.get('event') == 'hog'][-4:]))
        q.check('bl-floor-hog-ok', waited.get('status') == 0 and done and done[-1].get('ok') is True and done[-1].get('corrupt_words') == 0, dict(status=waited.get('status'), done=done))
        r = q.query('after-floor')
        q.check('bl-floor-pressure-seen', r is not None and (r.get('state') & 8) and r.get('lent') == 0 and r.get('target') == 0, r)
        q.kernel_log_clean('floor')
    q.gate('bl-floor', floor_refusal)

    def borrowed_pressure():
        """The controller holds memory, THEN the guest's own demand rises: the core sees availability under the floor and asks for it back (reclaim), the stand-in controller returns it, the guest deflates, and
        the hog goes on; neither side ever sees corruption and the guest is never OOM-killed.  The hog starts 8 s after the stand-in controller took its memory (the fixture sleeps first)."""
        mib = max(64, ram // 4)
        pid, mark = q.probe('hog2', 'hog', '40', '64', '8', wait=False)
        row, summary, granted = q.gpud('borrowed', mib, 2, 60000, poll_ms=250, timeout_ms=15000, rest_ms=500, limit=200)
        q.check('bl-bg-summary', summary is not None, row.get('stdout', '')[-800:])
        q.check('bl-bg-granted-first', bool(granted) and granted[0].get('bytes') == (mib << 20), [dict(bytes=g.get('bytes')) for g in granted])
        q.check('bl-bg-no-mismatch', summary is not None and summary.get('mismatches') == 0 and summary.get('touch_errors') == 0, summary)
        q.check('bl-bg-returned-on-request', summary is not None and summary.get('forced_returns', 0) >= 1, summary)
        waited = q.wait('bl-hog2-wait', pid, expected_status=None)
        out = q.console_text[mark:]
        done = [r for r in common.objects(out) if r.get('event') == 'done']
        progress = [r for r in common.objects(out) if r.get('event') == 'hog']
        q.emit(dict(kind='balloon-hog', label='borrowed', status=waited.get('status'), done=done, progress_tail=progress[-6:], progress_min_avail=min([r.get('avail_mib', 0) for r in progress] or [0])))
        q.check('bl-hog2-ok', waited.get('status') == 0 and done and done[-1].get('ok') is True and done[-1].get('corrupt_words') == 0, dict(status=waited.get('status'), done=done, tail=out[-400:]))
        r = q.query('after-borrowed')
        q.check('bl-borrowed-nothing-lent', r is not None and r.get('lent') == 0, r)
        q.kernel_log_clean('borrowed')
    q.gate('bl-borrowed', borrowed_pressure)

    def fragmented():
        """The hard case for 2 MiB windows: a guest whose free memory is scattered single pages between pages in use.  Informational numbers (dust ratio, what GET could supply); the checks are only that
        nothing is lent that is not whole (no mismatch), the guest stays healthy and the stock driver's inflation does not hurt it."""
        mark = len(q.console_text)
        pid = q.spawn('bl-frag', '/mnt/fixtures/balloon_probe-linux', 'frag', '55', '60')
        deadline = time.monotonic() + 60
        ready = None
        while time.monotonic() < deadline and ready is None:
            time.sleep(1)
            q.logs('bl-frag-console')
            ready = next((r for r in common.objects(q.console_text[mark:]) if r.get('event') == 'frag_ready'), None)
        q.check('bl-frag-ready', ready is not None, q.console_text[mark:][-400:])
        before = q.query('frag-before')
        row, summary, granted = q.gpud('frag', max(64, ram // 4), 1, 800, timeout_ms=20000, limit=200)
        after = q.query('frag-after')
        q.emit(dict(kind='balloon-frag-summary', ready=ready, before=before, gpud=summary, grants=[dict(bytes=g.get('bytes'), dust=g.get('dust'), balloon=g.get('balloon')) for g in granted], after=after))
        q.check('bl-frag-no-mismatch', summary is not None and summary.get('mismatches') == 0 and summary.get('touch_errors') == 0, summary)
        q.check('bl-frag-books-sane', after is not None and after.get('lent') == 0, after)
        waited = q.wait('bl-frag-wait', pid, expected_status=None)
        q.check('bl-frag-exit', waited.get('status') == 0, waited)
        q.kernel_log_clean('frag')
    q.gate('bl-frag', fragmented)

    def final():
        deadline = time.monotonic() + 40
        r = None
        while time.monotonic() < deadline:
            r = q.query('final')
            if r and r.get('balloon') == 0 and r.get('pending_deflates') == 0:
                break
            time.sleep(1)
        q.check('bl-final-balloon-empty', r is not None and r.get('balloon') == 0 and r.get('lent') == 0 and r.get('revoke_windows') == 0, r)
        stat = (r or {}).get('stat', [])
        # LKL_BALLOON_ST_*: 6 bad_inflate, 7 bad_deflate, 8 bad_pfn
        q.check('bl-final-no-bad-buffers', len(stat) > 8 and stat[6] == 0 and stat[7] == 0 and stat[8] == 0, stat)
        q.expect_state('bl-state-running', 2)
    q.gate('bl-final', final)
    q.control('final-halt', 'halt')


def main():
    q = Balloon()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'bl-info', 'bl-query-idle', 'bl-gpud-idle', 'bl-vmstat', 'bl-floor', 'bl-borrowed', 'bl-frag', 'bl-final']
    return base.run_guarded(q, balloon)


if __name__ == '__main__':
    sys.exit(main())
