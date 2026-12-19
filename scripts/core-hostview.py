#!/usr/bin/env python3
"""/proc/host end to end on a native FreeBSD tier with the REAL guest kernel (docs/HOST_VIEW.md).

A TEST blob (`core/build/private.py --name N --core-test 1`: the ram-pa test op) and the native loader (kmod/lkl_loader/lkl_hostbe.c is the FreeBSD host backend).  The Ubuntu guest boots
with the fixture PID 1; the guest program fixtures/host_view_probe.c reads the files, `lklctl host ...` plays the controller:

  hv-files        the guest reads /proc/host/mem, active, proc/<pid>/{name,state,nthreads,mem,maps} for every host process; the pid list equals the FreeBSD host's (`ps -axS`, a process
                  that started or exited in between excepted) and equals the controller's own LKL_CTL_HOST_PROC_LIST
  hv-controller   the same ops through the control syscall: mem counters, proc info/maps of pid 1, phys-info
  hv-active       ACTIVE_SET through the controller, read back through ACTIVE_GET and /proc/host/active
  hv-phys         a guest page filled with a pattern: its guest-physical address -> the HOST physical address (test op ram-pa) -> /proc/host/phys pread and mmap read the same bytes;
                  pwrite and a writable mmap are refused without host.phys_rw=1; the controller's phys-read agrees

  python3 scripts/core-hostview.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1536 --output artifacts/hostview-<tier>.jsonl
"""
import importlib.util
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_smoke_base', ROOT / 'scripts/core-smoke.py')
base = importlib.util.module_from_spec(spec)
sys.modules['core_smoke_base'] = base
spec.loader.exec_module(base)
common = base.common

BAD_KERNEL = re.compile(r'(?i)(Oops|BUG:|WARNING: CPU|Kernel panic|general protection)')


class HostView(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'hostview')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def host_rows(self, step, *argv, required=True):
        rows = self.control(step, 'host', *argv, required=required)
        return [r for r in rows if r.get('operation') == 'host']

    def probe(self, label, *argv, wait=True):
        mark = len(self.console_text)
        pid = self.spawn('hv-' + label, '/mnt/fixtures/host_view_probe-linux', *argv)
        if not wait:
            return pid, mark
        row = self.wait('hv-' + label + '-wait', pid, expected_status=None)
        return row, self.console_text[mark:]


def files(q):
    def gate():
        row, out = q.probe('files', 'files')
        objs = [r for r in common.objects(out) if r.get('fixture') == 'host_view_probe']
        fails = [r for r in objs if r.get('event') == 'fail']
        done = next((r for r in objs if r.get('event') == 'done'), {})
        q.check('hv-files-read-every-file', row.get('status') == 0 and done.get('fails') == 0 and not fails, dict(status=row.get('status'), fails=fails[:6], done=done))
        guest = set(next((r.get('pids') for r in objs if r.get('event') == 'pids'), []))
        # the host's own view, taken right after: FreeBSD ps (system processes included) and the controller's PROC_LIST
        host_row = q.run('hv-host-ps', "ps -axS -o pid= | tr -s ' \\n' ' '", 60)
        host = {int(x) for x in host_row.get('stdout', '').split() if x.isdigit()}
        ctl = next(iter(q.host_rows('hv-ctl-list', 'proc-list')), {})
        ctl_pids = set(ctl.get('pids', []))
        q.emit(dict(kind='hv-pids', guest=sorted(guest), host_ps=sorted(host), ctl=sorted(ctl_pids)))
        q.check('hv-pids-guest-vs-host', len(guest) > 3 and len(guest & host) >= 0.85 * len(guest) and len(guest ^ host) <= 16 and 1 in guest, dict(only_guest=sorted(guest - host), only_host=sorted(host - guest)))
        q.check('hv-pids-guest-vs-controller', len(guest ^ ctl_pids) <= 16 and ctl.get('errno') == 0 and ctl.get('total') == len(ctl_pids), dict(guest=len(guest), ctl=len(ctl_pids)))
        procs = {r['pid']: r for r in objs if r.get('event') == 'proc'}
        q.check('hv-proc-1-init', procs.get(1, {}).get('name') in ('init', 'kernel') or 1 in procs, procs.get(1))
        q.check('hv-maps-nonempty-for-a-user-process', any(r.get('maps_lines', 0) > 0 for r in procs.values()), [r for r in procs.values()][:4])
    q.gate('hv-files', gate)


def controller(q):
    def gate():
        mem = next(iter(q.host_rows('hv-mem', 'mem')), {})
        q.check('hv-mem-counters', mem.get('errno') == 0 and mem.get('page_size', 0) >= 4096 and mem.get('free', 0) > 0 and mem.get('total', 0) >= mem.get('free', 0), mem)
        info = next(iter(q.host_rows('hv-info-1', 'proc-info', '1')), {})
        q.check('hv-proc-info-1', info.get('errno') == 0 and info.get('pid') == 1 and info.get('nthreads', 0) >= 1, info)
        maps = next(iter(q.host_rows('hv-maps-1', 'proc-maps', '1')), {})
        q.check('hv-proc-maps-1', maps.get('errno') == 0 and maps.get('count', 0) > 0 and maps.get('count') == maps.get('total'), maps)
        gone = next(iter(q.host_rows('hv-info-gone', 'proc-info', '999999', required=False)), {})
        q.check('hv-proc-info-missing-is-esrch', gone.get('errno') == 3, gone)
        pi = next(iter(q.host_rows('hv-phys-info', 'phys-info')), {})
        q.check('hv-phys-info', pi.get('errno') == 0 and pi.get('phys_max') == 2 ** 48 and pi.get('caps', 0) & 1, pi)
        q.phys_max = pi.get('phys_max')
    q.gate('hv-controller', gate)


def active(q):
    def gate():
        before = next(iter(q.host_rows('hv-active-get0', 'active', required=False)), {})
        q.emit(dict(kind='hv-active-before', row=before))
        setr = next(iter(q.host_rows('hv-active-set', 'active', '1', required=False)), {})
        q.check('hv-active-set-ok', setr.get('errno') == 0, setr)
        got = next(iter(q.host_rows('hv-active-get', 'active')), {})
        q.check('hv-active-get-pid', got.get('errno') == 0 and got.get('pid') == 1, got)
        row, out = q.probe('active-files', 'files')
        act = next((r for r in common.objects(out) if r.get('event') == 'active'), {})
        q.check('hv-active-guest-reads-it', act.get('rc', -1) > 0, act)
        bad = next(iter(q.host_rows('hv-active-set-bad', 'active', '999999', required=False)), {})
        q.check('hv-active-set-unknown-pid-esrch', bad.get('errno') == 3, bad)
    q.gate('hv-active', gate)


def phys(q):
    def gate():
        pid, mark = q.probe('hold', 'hold', '90', wait=False)
        deadline = time.monotonic() + 60
        gpa = None
        while time.monotonic() < deadline and gpa is None:
            time.sleep(1)
            q.logs('hv-poll')                                  # pulls the console into console_text
            gpa = next((r.get('gpa') for r in common.objects(q.console_text[mark:]) if r.get('event') == 'hold'), None)
        q.check('hv-hold-page', gpa is not None and gpa > 0, gpa)
        if gpa is None:
            return
        rows = q.host_rows('hv-ram-pa', 'ram-pa', str(gpa))
        pa = rows[-1].get('pa') if rows else None
        q.emit(dict(kind='hv-phys-address', guest_physical=gpa, host_physical=pa))
        q.check('hv-ram-pa-resolved', rows and rows[-1].get('errno') == 0 and pa, rows)
        if not pa:
            return
        # the controller reads the page's first bytes: the pattern's first 16 bytes ((i*131+7)&255)^0xa5
        want = ''.join('%02x' % (((i * 131 + 7) & 255) ^ 0xa5) for i in range(16))
        ctl = next(iter(q.host_rows('hv-ctl-phys-read', 'phys-read', hex(pa & ~4095), '16')), {})
        q.check('hv-controller-phys-read-matches', ctl.get('errno') == 0 and ctl.get('hex') == want, ctl)
        row, out = q.probe('phys', 'phys', hex(pa & ~4095))
        objs = [r for r in common.objects(out) if r.get('fixture') == 'host_view_probe']
        ev = {r.get('event'): r for r in objs}
        q.check('hv-phys-pread-matches', ev.get('pread', {}).get('match') == 1, objs[:6])
        q.check('hv-phys-mmap-matches', ev.get('mmap', {}).get('match') == 1, objs[:6])
        q.check('hv-phys-write-refused-by-default', ev.get('pwrite_refused', {}).get('errno') == 1, objs[:6])
        q.check('hv-phys-probe-clean', row.get('status') == 0 and ev.get('done', {}).get('fails') == 0, dict(status=row.get('status'), objs=objs[-4:]))
        q.wait('hv-hold-wait', pid, expected_status=None)
    q.gate('hv-phys', gate)


def hostview(q):
    files(q)
    controller(q)
    active(q)
    phys(q)
    log = q.logs('hv-log')
    bad = [line for line in log.splitlines() if BAD_KERNEL.search(line) and '"fixture"' not in line]
    q.check('hv-kernel-log-clean', not bad, bad[:12])
    q.control('hv-halt', 'halt', required=False)
    q.expect_state('hv-halted', 4)


def main():
    q = HostView()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'hv-files', 'hv-controller', 'hv-active', 'hv-phys']
    return base.run_guarded(q, hostview)


if __name__ == '__main__':
    sys.exit(main())
