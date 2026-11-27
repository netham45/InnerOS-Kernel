#!/usr/bin/env python3
"""Raw-syscall fast path (core/vec/vec_fast.c) on an explicitly selected blob: fast/slow equivalence by bracketing, errno/EFAULT matrices,
and raw-call p50, with the core's own counters as the proof that the fast path (or, without --fastcall, the ordinary one) served the calls.

Uses the native K2 harness (blocking PID 1, authenticated root, typed control operations, cleanup) exactly like core-vdso.py.  A/B: run
once without and once with --fastcall (BOOT flag LKL_BOOT_F_FASTCALL, opt-in); the fixture's per-call p50 of the two runs is the comparison.
Requires a blob whose SNAPSHOT core has the fast_* counters (LKL_SNAP_CORE_FAST).
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_fastpath_qualification', ROOT / 'scripts/core-k2.py')
qualification = importlib.util.module_from_spec(spec)
spec.loader.exec_module(qualification)
qualification.ASM_FIXTURES = ()
qualification.C_FIXTURES = ('kmod_init', 'fast_time_probe')

FASTCALL = '--fastcall' in sys.argv          # BOOT flag LKL_BOOT_F_FASTCALL; without it the ordinary path serves every call (A/B baseline)
NO_FASTCALL = not FASTCALL
if FASTCALL:
    sys.argv.remove('--fastcall')
    os.environ['K2_BOOT_EXTRA'] = (os.environ.get('K2_BOOT_EXTRA', '') + ' --fastcall').strip()
ITERATIONS = int(os.environ.get('FASTPATH_ITERATIONS', '200000'))
FAST_FIELDS = ('fast_hits', 'fast_refused', 'fast_refused_fault', 'fast_refused_policy')


def records(text):
    rows = []
    for line in text.splitlines():
        try:
            row = json.loads(line)
        except (ValueError, TypeError):
            continue
        if isinstance(row, dict) and row.get('fixture') == 'fast_time_probe':
            rows.append(row)
    return rows


def counters(q, step):
    row = q.snapshot(step, 'core')
    q.check(step + '-counter-schema', all(isinstance(row.get(name), int) for name in FAST_FIELDS + ('vec_syscalls',)), row, blocked=True)
    return {name: row[name] for name in FAST_FIELDS + ('vec_syscalls',)}


def wait_event(q, event, seconds):
    deadline = time.monotonic() + seconds
    while True:
        q.logs('fastpath-' + event + '-console')
        rows = records(q.console_text)
        failures = [row for row in rows if row.get('ok') is False]
        q.check('fastpath-' + event + '-fixture-health', not failures, failures)
        found = [row for row in rows if row.get('event') == event]
        if found:
            return found[-1]
        if time.monotonic() >= deadline:
            q.any_timeout = True
            q.emit(dict(kind='deadline', step='fastpath-' + event, exit_status=None, timed_out=True, fixture_records=rows))
            raise qualification.Failure('fast path fixture did not reach ' + event)
        time.sleep(0.2)


def exercise(q):
    q.emit({
        'kind': 'fastpath-driver-provenance',
        'mode': 'default (fast table off: ordinary path, A/B baseline)' if NO_FASTCALL else 'fast table enabled (--fastcall)',
        'base_driver_sha256': hashlib.sha256((ROOT / 'scripts/core-k2.py').read_bytes()).hexdigest(),
        'driver_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        'fixture_sha256': hashlib.sha256((ROOT / 'fixtures/fast_time_probe.c').read_bytes()).hexdigest(),
        'iterations': ITERATIONS,
    })
    frequency_row = q.run('fastpath-native-tsc-frequency', 'sysctl -n machdep.tsc_freq')
    frequency_text = frequency_row.get('stdout', '').strip()
    q.check('fastpath-tsc-frequency', frequency_text.isdigit() and int(frequency_text) > 0, frequency_row)
    before = counters(q, 'fastpath-counter-before')
    date_before = q.run('fastpath-host-date-before', 'date -u +%s').get('stdout', '').strip()
    pid = q.spawn('fastpath-spawn', q.fixture_dir_linux + '/fast_time_probe-linux', frequency_text, str(ITERATIONS))
    done = wait_event(q, 'done', 900)
    date_after = q.run('fastpath-host-date-after', 'date -u +%s').get('stdout', '').strip()
    rows = records(q.console_text)
    after = counters(q, 'fastpath-counter-after')
    delta = {name: after[name] - before[name] for name in before}
    q.check('fastpath-done-ok', done.get('ok') is True and done.get('child_status') == 0, done)
    # REALTIME against FreeBSD's date: the guest's CLOCK_REALTIME (raw syscall, the clock the fast path serves) must be the host wall clock
    # (host op wall_time seeds read_persistent_clock64), not 1970 + uptime.
    ready = next((r for r in rows if r.get('event') == 'ready'), {})
    realtime = dict(date_before=date_before, date_after=date_after, guest_ready_sec=ready.get('realtime_sec'), guest_done_sec=done.get('realtime_sec'))
    realtime['ok'] = (date_before.isdigit() and date_after.isdigit() and isinstance(ready.get('realtime_sec'), int) and
                      int(date_before) - 5 <= ready['realtime_sec'] <= int(date_after) + 5 and
                      isinstance(done.get('realtime_sec'), int) and int(date_before) - 5 <= done['realtime_sec'] <= int(date_after) + 5)
    q.check('fastpath-realtime-is-host-wall-clock', realtime['ok'], realtime)
    events = {}
    for row in rows:
        if row.get('event') and row.get('ok') is not False:
            events.setdefault(row['event'], []).append(row)
    clocks = {row.get('clock_id') for row in events.get('clock-bracket', [])}
    q.check('fastpath-brackets', clocks == {0, 1, 4, 5, 6, 7, 11} and all(r.get('violations') == 0 for r in events['clock-bracket']), rows)
    for name in ('gettimeofday-bracket', 'time-bracket', 'getcpu-exact', 'clock-matrix', 'efault-matrix'):
        q.check('fastpath-' + name, len(events.get(name, [])) == 1 and events[name][0].get('ok') is True, events.get(name))
    latencies = {row['call']: row for row in events.get('latency', [])}
    q.check('fastpath-latency-records', len(latencies) == 7, rows)
    if NO_FASTCALL:
        q.check('fastpath-disabled-no-hits', delta['fast_hits'] == 0 and delta['fast_refused'] == 0, dict(before=before, after=after))
    else:
        # P made well over 100k fast-eligible calls (the latency loops alone are 7 x ITERATIONS); C's calls refuse at the policy gate
        q.check('fastpath-hits', delta['fast_hits'] >= 7 * ITERATIONS * 9 // 10, dict(before=before, after=after, delta=delta))
        q.check('fastpath-policy-refusals-seen', delta['fast_refused_policy'] > 0, dict(before=before, after=after, delta=delta))
    q.emit(dict(kind='fastpath-measurement', realtime=realtime, mode='default' if NO_FASTCALL else 'fastcall', counters_before=before,
                counters_after=after, counters_delta=delta, latency=latencies, events=events))
    q.wait('fastpath-wait', pid)


if __name__ == '__main__':
    if not any(arg == '--blob' or arg.startswith('--blob=') for arg in sys.argv[1:]):
        raise SystemExit('An explicit --blob is required.')
    raise SystemExit(qualification.Qualification('fastpath').execute(exercise))
