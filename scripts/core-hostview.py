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
  hv-devmem       /proc/host/phys as a /dev/mem: stat() says character device, lseek works, pread at addresses the host does not map is EFAULT (never a host fault), mmap of a page the host
                  VM has no descriptor for is ENXIO, and a reader that follows dmidecode 3.5's mem_chunk() step for step (mmap at the page-aligned offset, else lseek + read) reads the legacy BIOS
                  window 0xF0000.  With HOSTVIEW_DMIDECODE=<static dmidecode binary> the real `dmidecode --dev-mem /proc/host/phys` runs too (build: docs/HOST_VIEW.md "dmidecode")

  python3 scripts/core-hostview.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1536 --output artifacts/hostview-<tier>.jsonl
"""
import hashlib
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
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

    def build_fixtures(self):
        payload = super().build_fixtures()
        dmi = os.environ.get('HOSTVIEW_DMIDECODE')
        if dmi:
            debugfs = shutil.which('debugfs') or '/usr/sbin/debugfs'
            self.check('hv-dmidecode-injectable', Path(debugfs).is_file() and Path(dmi).is_file(), dict(debugfs=debugfs, dmidecode=dmi), blocked=True)
            image = str(ROOT / payload)
            script = Path(image + '.debugfs')
            script.write_text(f'cd fixtures\nwrite {dmi} dmidecode-linux\nset_inode_field dmidecode-linux mode 0100755\n')
            r = subprocess.run([debugfs, '-w', '-f', str(script), image], capture_output=True, text=True)
            script.unlink()
            listing = subprocess.run([debugfs, '-R', 'ls -l fixtures', image], capture_output=True, text=True).stdout
            self.check('hv-dmidecode-inject', r.returncode == 0 and 'dmidecode-linux' in listing, dict(stderr=r.stderr[-300:], listing=listing[-400:]), blocked=True)
            self.emit(dict(kind='hv-dmidecode-provenance', path=dmi, sha256=hashlib.sha256(Path(dmi).read_bytes()).hexdigest()))
        return payload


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
        # a /dev/mem-style reader (dmidecode's mem_chunk) on the same RAM page, unaligned: it takes the mmap path and sees the pattern bytes at offset 0x10
        want16 = ''.join('%02x' % (((i * 131 + 7) & 255) ^ 0xa5) for i in range(0x10, 0x20))
        row, out = q.probe('devmem-ram', 'devmem', hex((pa & ~4095) + 0x10), '0x7f0')
        objs = [r for r in common.objects(out) if r.get('fixture') == 'host_view_probe']
        dev = next((r for r in objs if r.get('event') == 'devmem'), {})
        q.check('hv-devmem-ram-via-mmap', row.get('status') == 0 and dev.get('ok') == 1 and dev.get('via') == 'mmap' and dev.get('same_as_pread') == 1 and dev.get('hex16') == want16, dict(status=row.get('status'), dev=dev, want=want16))
        q.wait('hv-hold-wait', pid, expected_status=None)
    q.gate('hv-phys', gate)


def devmem(q):
    def gate():
        row, out = q.probe('holes', 'holes')
        objs = [r for r in common.objects(out) if r.get('fixture') == 'host_view_probe']
        ev = {r.get('event'): r for r in objs}
        q.check('hv-devmem-is-chr', ev.get('stat', {}).get('is_chr') == 1 and ev.get('stat', {}).get('is_reg') == 0, ev.get('stat'))
        q.check('hv-devmem-holes-clean', row.get('status') == 0 and ev.get('done', {}).get('fails') == 0, dict(status=row.get('status'), objs=objs[-8:]))
        q.check('hv-devmem-far-reads-efault', sum(1 for r in objs if r.get('event') == 'pread_far' and r.get('errno') == 14 and r.get('rc') == -1) == 5, [r for r in objs if r.get('event') == 'pread_far'])
        q.check('hv-devmem-mmap-hole-is-enxio', ev.get('mmap_far', {}).get('errno') == 6, ev.get('mmap_far'))
        # the reader dmidecode is: the legacy BIOS window, then page 0
        row, out = q.probe('devmem-bios', 'devmem', '0xF0000', '0x10000')
        objs = [r for r in common.objects(out) if r.get('fixture') == 'host_view_probe']
        dev = next((r for r in objs if r.get('event') == 'devmem'), {})
        q.check('hv-devmem-bios-window-read', row.get('status') == 0 and dev.get('ok') == 1 and dev.get('same_as_pread') == 1 and not dev.get('bus'), dict(status=row.get('status'), dev=dev))
        if not os.environ.get('HOSTVIEW_DMIDECODE'):
            q.emit(dict(kind='hv-dmidecode-skipped', reason='HOSTVIEW_DMIDECODE not set'))
            return
        mark = len(q.console_text)
        pid = q.spawn('hv-dmidecode', '/mnt/fixtures/dmidecode-linux', '--dev-mem', '/proc/host/phys')
        row = q.wait('hv-dmidecode-wait', pid, expected_status=None)
        q.logs('hv-dmidecode-log')
        text = q.console_text[mark:]
        q.emit(dict(kind='hv-dmidecode-output', status=row.get('status'), text=text[-6000:]))
        q.check('hv-dmidecode-no-cant-read', "Can't read memory" not in text and 'Bus error' not in text and 'Segmentation' not in text, text[-600:])
        q.check('hv-dmidecode-exit-0', row.get('status') == 0, row)
        found = re.search(r'SMBIOS \S+ present|DMI \S+ present', text) is not None
        nothing = 'No SMBIOS nor DMI entry point found' in text
        q.check('hv-dmidecode-found-or-honestly-empty', found or nothing, text[-600:])
        q.emit(dict(kind='hv-dmidecode-result', smbios_found=found, smbios_absent=nothing))
    q.gate('hv-devmem', gate)


def hostview(q):
    files(q)
    controller(q)
    active(q)
    phys(q)
    devmem(q)
    log = q.logs('hv-log')
    bad = [line for line in log.splitlines() if BAD_KERNEL.search(line) and '"fixture"' not in line]
    q.check('hv-kernel-log-clean', not bad, bad[:12])
    q.control('hv-halt', 'halt', required=False)
    q.expect_state('hv-halted', 4)


def main():
    q = HostView()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'hv-files', 'hv-controller', 'hv-active', 'hv-phys', 'hv-devmem']
    return base.run_guarded(q, hostview)


if __name__ == '__main__':
    sys.exit(main())
