#!/usr/bin/env python3
"""4 KiB page invariant tier on a native FreeBSD tier (14.4 / 11.4 / 11.0): a plain TEST blob (`core/build/private.py --core-test 1`, stock 4 KiB kernel, no test shims)
against the Linux-ABI mm fixtures.  The guest page, the projection ABI (one 4 KiB frame per MAP) and the user page tables are 4 KiB on every target; the fixtures check that no
operation on one page changes a neighbour inside the same aligned 16 KiB group, that shared memory keeps one owner while it grows, and that nothing SIGBUSes, with per-fixture wall time.

Reuses the release smoke's setup (vm up, stage, native build, fixtures image, load, INIT, boot with the fixture PID 1 on the stock Ubuntu root) and then, in ONE boot:
  page_probe                9 scenarios, expected `ok <scenario>` x9 then `page_probe: PASSED (0 failures)`; exit 0
  page_shared_growth        growing cross-process shared memory; exit 0
  cow_stress, fork_race, fault_loop, guard_grow, file_map, futex_mmap_race, shared_dirty_race   (short, bounded runs; exit 0 = pass; a signal exit is reported as SIGBUS/SEGV...)
  page_dirty_race           reported only (needs two guest CPUs)
  /proc/lkl_projection      SIGBUS cause counters read after those (all must be 0); present only when the kernel is built with CONFIG_LKL_EXT_USER_STATS (the PS5 kernel), absent on this tier
  page_probe --shared       reported only, then /proc/lkl_projection again
  core state                must still be running (2): no core DEAD
Everything lands in the JSONL ledger as `kind: mm4k-fixture` / `mm4k-counters` records (name, status, signal, seconds, stdout tail).  NOT release evidence: the blob is test-only.

  python3 scripts/core-mm4k.py --slot 6 --tier 14 --blob build/<private>/lkl-core.bin --output artifacts/mm4k-<tier>-<blob>.jsonl
"""
import importlib.util
import os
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

# (fixture, argv, seconds budget the fixture itself runs for); every one is short and bounded
RUNS = (
    ('page_probe', (), None),
    ('page_shared_growth', (), None),
    ('cow_stress', ('4:2', '15'), 15),
    ('fork_race', ('300', '4'), None),
    ('fault_loop', ('10',), 10),
    ('guard_grow', ('4', '10'), 10),
    ('file_map', ('200', '4'), None),
    ('futex_mmap_race', ('10', '4', '2', '2'), 10),
    ('shared_dirty_race', (), None),
)
COUNTERS = ('sigbus_erange', 'sigbus_eopnotsupp', 'sigbus_enomem', 'sigbus_eio', 'sigbus_vm_fault')       # /proc/lkl_projection: a projected fault that ended in SIGBUS, by cause


class Mm4k(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'mm4k')               # fixture set of stage `mm4k` (core-k2 build_fixtures)
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def fixture(self, name, argv=(), tolerant=False, expected_lines=None):
        """Spawn one fixture on the fixture PID 1's guest, wait for it, ledger its wall time/status/stdout; failures raise unless tolerant."""
        mark = len(self.console_text)
        started = time.monotonic()
        pid = self.spawn('m-' + name, f'/mnt/fixtures/{name}-linux', *argv)
        row = None
        hung = False
        try:
            row = self.wait('m-' + name + '-wait', pid, expected_status=None)
        except common.Failure as error:
            if 'deadline exceeded' not in str(error):
                raise
            hung = True                                       # still running after the WAIT deadline: ledger what it printed, kill it, keep the VM usable
            self.any_timeout = False
        finally:
            seconds = time.monotonic() - started
        if hung:
            kernel_and_console = self.logs('m-' + name + '-hung-console')
            tasks = self.snapshot('m-' + name + '-hung-tasks', kind='tasks')
            core_snapshot = self.snapshot('m-' + name + '-hung-core', kind='core')           # vec_ext_errors / segemu / vec stats
            entries = tasks.get('entries', []) if isinstance(tasks, dict) else []
            bsd_pids = sorted({entry['bsd_pid'] for entry in entries if entry.get('linux_tgid') == pid and isinstance(entry.get('bsd_pid'), int)})
            stacks = []                                       # the spinning thread's NATIVE kernel stack, sampled from the FreeBSD side a few times
            for sample in range(6):
                for bsd_pid in bsd_pids:
                    out = self.run(f'm-{name}-stack-{sample}-{bsd_pid}', f'procstat -kk {bsd_pid}; ps -H -o pid,tid,state,wchan,pcpu,time,comm -p {bsd_pid}', 30, required=False)
                    stacks.append(dict(sample=sample, bsd_pid=bsd_pid, text=out.get('stdout', '')[-3000:]))
                time.sleep(1)
            self.emit(dict(kind='mm4k-fixture', name=name, argv=list(argv), hung=True, seconds=round(seconds, 2), tolerant=tolerant, passed=False,
                           stdout_tail=self.console_text[mark:][-4000:], kernel_log_tail=kernel_and_console[:-len(self.console_text)][-4000:] if self.console_text else kernel_and_console[-4000:],
                           tasks=entries[:20], native_stacks=stacks, core_snapshot=core_snapshot))
            self.terminate('m-' + name + '-kill', pid)
            if not tolerant:
                raise common.Failure(f'{name}: still running after the WAIT deadline')
            return dict(hung=True)
        status = row.get('status') if row else None
        signal_number = (status & 0x7f) if isinstance(status, int) else None
        exit_code = ((status >> 8) & 0xff) if isinstance(status, int) and not (status & 0x7f) else None
        out = self.console_text[mark:]
        record = dict(kind='mm4k-fixture', name=name, argv=list(argv), wait_status=status, signal=signal_number, exit_code=exit_code, seconds=round(seconds, 2),
                      stdout_tail=out[-1500:], tolerant=tolerant)
        passed = exit_code == 0
        if expected_lines is not None:
            lines = [line.strip() for line in out.splitlines()]
            oks = [line for line in lines if line.startswith('ok ')]
            passed = passed and len(oks) == expected_lines[0] and any(line == expected_lines[1] for line in lines)
            record.update(ok_lines=len(oks))
        record['passed'] = passed
        self.emit(record)
        if not passed and not tolerant:
            raise common.Failure(f'{name}: exit_code={exit_code} signal={signal_number} wall_status={status}\n{out[-1500:]}')
        return record

    def counters(self, label):
        """cat /proc/lkl_projection through a spawned /bin/cat (the stock root has it); absent unless the kernel carries CONFIG_LKL_EXT_USER_STATS."""
        mark = len(self.console_text)
        pid = self.spawn('m-counters-' + label, '/bin/cat', '/proc/lkl_projection')
        row = self.wait('m-counters-' + label + '-wait', pid, expected_status=None)
        text = self.console_text[mark:]
        values = {name: int(value) for name, value in re.findall(r'(?m)^\s*([a-z_0-9]+)\s*[:=]?\s*(\d+)\s*$', text)}
        present = (row.get('status') == 0)
        self.emit(dict(kind='mm4k-counters', label=label, present=present, counters=values, raw=text[-2000:]))
        return present, values


def mounts(m):
    """Which filesystem backs /tmp (the shared-mapping scenario's file): the guest's own /proc/mounts."""
    for label, args in (('tmp-and-root', ('-E', ' /tmp | / ', '/proc/mounts')), ('all', ('', '/proc/mounts'))):
        mark = len(m.console_text)
        pid = m.spawn('m-mounts-' + label, '/bin/grep', *(args if label == 'tmp-and-root' else ('.', '/proc/mounts')))
        m.wait('m-mounts-' + label + '-wait', pid, expected_status=None)
        m.emit(dict(kind='mm4k-mounts', label=label, text=m.console_text[mark:][-4000:]))


def mm4k(m):
    m.gate('m-mounts', lambda: mounts(m))
    for name, argv, _seconds in RUNS:
        expected = (9, 'page_probe: PASSED (0 failures)') if name == 'page_probe' else None
        m.gate('m-' + name, lambda name=name, argv=argv, expected=expected: m.fixture(name, argv, expected_lines=expected))
    m.gate('m-page_dirty_race', lambda: m.fixture('page_dirty_race', tolerant=True))

    def check_counters(label):
        present, values = m.counters(label)
        if present:
            bad = {key: values.get(key) for key in COUNTERS if values.get(key) != 0}
            m.check('mm4k-counters-' + label, not bad, dict(counters=values, nonzero=bad))
    m.gate('m-counters', lambda: check_counters('before-shared'))
    m.gate('m-page_probe-shared', lambda: m.fixture('page_probe', ('--shared',), tolerant=True))
    m.gate('m-counters-after-shared', lambda: m.counters('after-shared'))

    def populate_then_shared():
        # exercise the write() path into /tmp (tmpfs) first, then the shared scenario once more
        pid = m.spawn('m-tmp-populate', '/bin/dd', 'if=/dev/zero', 'of=/tmp/x', 'bs=4k', 'count=64')
        m.wait('m-tmp-populate-wait', pid, expected_status=None)
        m.fixture('page_probe', ('--shared',), tolerant=True)
        m.counters('after-populate-shared')
    m.gate('m-shared-after-tmp-write', populate_then_shared)
    m.gate('m-core-state', lambda: m.expect_state('m-state-running', 2))
    m.control('final-halt', 'halt')


def main():
    m = Mm4k()
    m.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    m.planned = ['k0-loader'] + ['m-' + name for name, _, _ in RUNS] + ['m-page_dirty_race', 'm-counters', 'm-page_probe-shared', 'm-counters-after-shared', 'm-core-state']
    return base.run_guarded(m, mm4k)


if __name__ == '__main__':
    sys.exit(main())
