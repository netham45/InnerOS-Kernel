#!/usr/bin/env python3
"""Quartet behavioural proof on a native FreeBSD tier (14.4 / 11.4 / 11.0): a TEST-ONLY blob built with `core/build/private.py --quartet-shim 1` (quartet kernel + the
mm_proj_quartet_shim over the 4 KiB pmap) against the Linux-ABI mm fixtures, with per-fixture wall time so a plain (non-quartet) TEST blob can be compared fixture by fixture.

Reuses the release smoke's setup (vm up, stage, native build, fixtures image, load, INIT, boot with the fixture PID 1 on the stock Ubuntu root) and then, in ONE boot:
  quartet_probe             9 scenarios, expected `ok <scenario>` x9 then `quartet_probe: PASSED (0 failures)`; exit 0
  cow_stress, fork_race, fault_loop, guard_grow, file_map, futex_mmap_race   (short, bounded runs; exit 0 = pass; a signal exit is reported as SIGBUS/SEGV...)
  /proc/lkl_quartet         counters read after those (range, rehome_failed, retry_exhausted must be 0)
  quartet_probe --shared    reported only (tier 2 is not built: a SIGBUS/EINVAL here is legitimate), then /proc/lkl_quartet again
  core state                must still be running (2): no core DEAD
Everything lands in the JSONL ledger as `kind: quartet-fixture` / `quartet-counters` records (name, status, signal, seconds, stdout tail).  NOT release evidence: the blob is test-only.

  python3 scripts/core-quartet.py --slot 5 --tier 14 --blob build/<private>/core-test/lkl-core.bin --output artifacts/quartet-<tier>-<blob>.jsonl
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

QUARTET_FIXTURES = ('quartet_probe', 'cow_stress', 'fork_race', 'fault_loop', 'guard_grow', 'file_map', 'futex_mmap_race', 'shared_dirty_race')
# (fixture, argv, seconds budget the fixture itself runs for); every one is short and bounded
RUNS = (
    ('quartet_probe', (), None),
    ('cow_stress', ('4:2', '15'), 15),
    ('fork_race', ('300', '4'), None),
    ('fault_loop', ('10',), 10),
    ('guard_grow', ('4', '10'), 10),
    ('file_map', ('200', '4'), None),
    ('futex_mmap_race', ('10', '4', '2', '2'), 10),
    ('shared_dirty_race', (), None),
)
COUNTERS = ('range', 'rehome_failed', 'retry_exhausted')


class Quartet(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'quartet')            # fixture set of stage `quartet` (core-k2 build_fixtures)
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def fixture(self, name, argv=(), tolerant=False, expected_lines=None):
        """Spawn one fixture on the fixture PID 1's guest, wait for it, ledger its wall time/status/stdout; failures raise unless tolerant."""
        mark = len(self.console_text)
        started = time.monotonic()
        pid = self.spawn('q-' + name, f'/mnt/fixtures/{name}-linux', *argv)
        row = None
        hung = False
        try:
            row = self.wait('q-' + name + '-wait', pid, expected_status=None)
        except common.Failure as error:
            if 'deadline exceeded' not in str(error):
                raise
            hung = True                                       # still running after the WAIT deadline: ledger what it printed, kill it, keep the VM usable
            self.any_timeout = False
        finally:
            seconds = time.monotonic() - started
        if hung:
            kernel_and_console = self.logs('q-' + name + '-hung-console')
            tasks = self.snapshot('q-' + name + '-hung-tasks', kind='tasks')
            core_snapshot = self.snapshot('q-' + name + '-hung-core', kind='core')           # vec_ext_errors / segemu / vec stats
            entries = tasks.get('entries', []) if isinstance(tasks, dict) else []
            bsd_pids = sorted({entry['bsd_pid'] for entry in entries if entry.get('linux_tgid') == pid and isinstance(entry.get('bsd_pid'), int)})
            stacks = []                                       # the spinning thread's NATIVE kernel stack, sampled from the FreeBSD side a few times
            for sample in range(6):
                for bsd_pid in bsd_pids:
                    out = self.run(f'q-{name}-stack-{sample}-{bsd_pid}', f'procstat -kk {bsd_pid}; ps -H -o pid,tid,state,wchan,pcpu,time,comm -p {bsd_pid}', 30, required=False)
                    stacks.append(dict(sample=sample, bsd_pid=bsd_pid, text=out.get('stdout', '')[-3000:]))
                time.sleep(1)
            self.emit(dict(kind='quartet-fixture', name=name, argv=list(argv), hung=True, seconds=round(seconds, 2), tolerant=tolerant, passed=False,
                           stdout_tail=self.console_text[mark:][-4000:], kernel_log_tail=kernel_and_console[:-len(self.console_text)][-4000:] if self.console_text else kernel_and_console[-4000:],
                           tasks=entries[:20], native_stacks=stacks, core_snapshot=core_snapshot))
            self.terminate('q-' + name + '-kill', pid)
            if not tolerant:
                raise common.Failure(f'{name}: still running after the WAIT deadline')
            return dict(hung=True)
        status = row.get('status') if row else None
        signal_number = (status & 0x7f) if isinstance(status, int) else None
        exit_code = ((status >> 8) & 0xff) if isinstance(status, int) and not (status & 0x7f) else None
        out = self.console_text[mark:]
        record = dict(kind='quartet-fixture', name=name, argv=list(argv), wait_status=status, signal=signal_number, exit_code=exit_code, seconds=round(seconds, 2),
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
        """cat /proc/lkl_quartet through a spawned /bin/cat (the stock root has it); absent on a non-quartet blob."""
        mark = len(self.console_text)
        pid = self.spawn('q-counters-' + label, '/bin/cat', '/proc/lkl_quartet')
        row = self.wait('q-counters-' + label + '-wait', pid, expected_status=None)
        text = self.console_text[mark:]
        values = {name: int(value) for name, value in re.findall(r'(?m)^\s*([a-z_0-9]+)\s*[:=]?\s*(\d+)\s*$', text)}
        present = (row.get('status') == 0)
        rehome = re.search(r'(?m)^qrehome_async\s+(.+)$', text)
        reasons = {key: int(value) for key, value in re.findall(r'([a-z_]+)=(\d+)', rehome.group(1))} if rehome else {}
        self.emit(dict(kind='quartet-counters', label=label, present=present, counters=values, rehome_reasons=reasons, raw=text[-2000:]))
        return present, values, reasons


def mounts(q):
    """Which filesystem backs /tmp (the shared-mapping scenario's file): the guest's own /proc/mounts."""
    for label, args in (('tmp-and-root', ('-E', ' /tmp | / ', '/proc/mounts')), ('all', ('', '/proc/mounts'))):
        mark = len(q.console_text)
        pid = q.spawn('q-mounts-' + label, '/bin/grep', *(args if label == 'tmp-and-root' else ('.', '/proc/mounts')))
        q.wait('q-mounts-' + label + '-wait', pid, expected_status=None)
        q.emit(dict(kind='quartet-mounts', label=label, text=q.console_text[mark:][-4000:]))


def quartet(q):
    q.gate('q-mounts', lambda: mounts(q))
    def dirty_rehome():
        _, before, _ = q.counters('before-dirty-rehome')
        row = q.fixture('quartet_dirty_rehome', tolerant=True)
        _, after, _ = q.counters('after-dirty-rehome')
        migrated = after.get('recoloured', 0) - before.get('recoloured', 0)
        q.check('q-dirty-rehome-migration-exercised', migrated > 0,
                dict(recoloured_delta=migrated, before=before, after=after))
        q.check('q-dirty-rehome-passed', row.get('passed') is True, row)
        if row.get('passed') is not True or migrated <= 0:
            raise common.Failure('quartet_dirty_rehome must migrate pre-existing file pages')
    def shared_rehome():
        _, before, _ = q.counters('before-shared-rehome')
        row = q.fixture('quartet_shared_rehome', tolerant=True)
        _, after, _ = q.counters('after-shared-rehome')
        migrated = after.get('recoloured', 0) - before.get('recoloured', 0)
        q.check('q-shared-growth-no-recolour', migrated == 0,
                dict(recoloured_delta=migrated, before=before, after=after))
        q.check('q-shared-growth-passed', row.get('passed') is True, row)
        if row.get('passed') is not True or migrated:
            raise common.Failure('growing cross-process shmem must retain its aligned quartet owner')
    q.gate('q-shared-rehome', shared_rehome)
    for name, argv, _seconds in RUNS:
        expected = (9, 'quartet_probe: PASSED (0 failures)') if name == 'quartet_probe' else None
        q.gate('q-' + name, lambda name=name, argv=argv, expected=expected: q.fixture(name, argv, expected_lines=expected))

    def check_counters(label):
        present, values, _reasons = q.counters(label)
        if present:
            bad = {key: values.get(key) for key in COUNTERS if values.get(key) != 0}
            q.check('quartet-counters-' + label, not bad, dict(counters=values, nonzero=bad))
    q.gate('q-counters', lambda: check_counters('before-shared'))
    q.gate('q-quartet_probe-shared', lambda: q.fixture('quartet_probe', ('--shared',), tolerant=True))
    q.gate('q-counters-after-shared', lambda: q.counters('after-shared'))

    def populate_then_shared():
        # exercise the write() path into /tmp (tmpfs) first, then the shared scenario once more
        pid = q.spawn('q-tmp-populate', '/bin/dd', 'if=/dev/zero', 'of=/tmp/x', 'bs=4k', 'count=64')
        q.wait('q-tmp-populate-wait', pid, expected_status=None)
        q.fixture('quartet_probe', ('--shared',), tolerant=True)
        q.counters('after-populate-shared')
    q.gate('q-shared-after-tmp-write', populate_then_shared)
    q.gate('q-core-state', lambda: q.expect_state('q-state-running', 2))
    q.control('final-halt', 'halt')


def main():
    q = Quartet()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'q-dirty-rehome', 'q-shared-rehome'] + ['q-' + name for name, _, _ in RUNS] + ['q-counters', 'q-quartet_probe-shared', 'q-counters-after-shared', 'q-core-state']
    return base.run_guarded(q, quartet)


if __name__ == '__main__':
    sys.exit(main())
