#!/usr/bin/env python3
"""Prove Linux libc's actual vDSO path on an explicitly selected sealed blob.

Run from an archived source view matching the blob, with this driver and its
fixture as a recorded addendum. The existing native K2 harness supplies the
blocking PID 1, authenticated root, typed control operations, and cleanup.
"""
import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_vdso_qualification', ROOT / 'scripts/core-k2.py')
qualification = importlib.util.module_from_spec(spec)
spec.loader.exec_module(qualification)
qualification.ASM_FIXTURES = ()
qualification.C_FIXTURES = ('kmod_init', 'core_vdso_probe')


def fixture_records(text):
    records = []
    for line in text.splitlines():
        try:
            row = json.loads(line)
        except (ValueError, TypeError):
            continue
        if isinstance(row, dict) and row.get('fixture') == 'core_vdso_probe':
            records.append(row)
    return records


def counters(q, step):
    row = q.snapshot(step, 'core')
    names = ('vec_syscalls', 'vec_syscall_read0')
    q.check(step + '-counter-schema', all(isinstance(row.get(name), int) for name in names), row, blocked=True)
    return {name: row[name] for name in names}


def wait_record(q, event, seconds=60):
    deadline = time.monotonic() + seconds
    while True:
        q.logs('vdso-' + event + '-console')
        rows = fixture_records(q.console_text)
        failures = [row for row in rows if row.get('ok') is False]
        q.check('vdso-' + event + '-fixture-health', not failures, failures)
        found = [row for row in rows if row.get('event') == event]
        if found:
            return found[-1]
        if time.monotonic() >= deadline:
            q.any_timeout = True
            q.emit(dict(kind='deadline', step='vdso-' + event, exit_status=None, timed_out=True,
                        fixture_records=rows))
            raise qualification.Failure('vDSO fixture did not reach ' + event)
        time.sleep(0.05)


def exercise(q):
    provenance = {
        'kind': 'vdso-driver-provenance',
        'base_driver_sha256': hashlib.sha256((ROOT / 'scripts/core-k2.py').read_bytes()).hexdigest(),
        'driver_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        'fixture_sha256': hashlib.sha256((ROOT / 'fixtures/core_vdso_probe.c').read_bytes()).hexdigest(),
        'measurement': 'one million static-libc CLOCK_MONOTONIC calls; TSC-bracketed p50',
    }
    origin = ROOT / 'vdso-source-origin.json'
    if origin.is_file():
        provenance['source_archive'] = json.loads(origin.read_text())
    q.emit(provenance)
    frequency_row = q.run('vdso-native-tsc-frequency', 'sysctl -n machdep.tsc_freq')
    frequency_text = frequency_row.get('stdout', '').strip()
    q.check('vdso-tsc-frequency', frequency_text.isdigit() and int(frequency_text) > 0, frequency_row)
    pid = q.spawn('vdso-spawn', q.fixture_dir_linux + '/core_vdso_probe-linux', frequency_text)
    ready = wait_record(q, 'ready')
    q.check('vdso-million-call-fixture', ready.get('iterations') == 1000000 and ready.get('linux_pid') == pid,
            ready)
    before_records = fixture_records(q.console_text)
    clocks = {row.get('clock_id') for row in before_records if row.get('event') == 'clock-bracket' and row.get('ok')}
    events = {row.get('event') for row in before_records if row.get('ok')}
    q.check('vdso-libc-raw-equivalence', clocks == {0, 1, 4, 5, 6, 7, 11} and
            {'mappings', 'gettimeofday-bracket', 'time-bracket', 'getcpu-bracket'} <= events,
            before_records)

    endpoint = q.endpoint('vdso-task', pid)
    native_pid = endpoint.get('bsd_pid')
    q.check('vdso-native-endpoint', isinstance(native_pid, int) and native_pid > 1, endpoint)
    deadline = time.monotonic() + 30
    while True:
        sleeping = q.run('vdso-first-read-sleep', 'ps -p ' + str(native_pid) + ' -o wchan=')
        if sleeping.get('stdout', '').strip() == 'lklwait':
            break
        if time.monotonic() >= deadline:
            q.any_timeout = True
            q.emit(dict(kind='deadline', step='vdso-first-read-sleep', exit_status=None, timed_out=True))
            raise qualification.Failure('first measurement gate did not sleep')
        time.sleep(0.05)
    baseline = counters(q, 'vdso-counter-before')
    q.console_write('vdso-release-first-read', 'G')
    deadline = time.monotonic() + 120
    while True:
        after = counters(q, 'vdso-counter-progress')
        if after['vec_syscall_read0'] > baseline['vec_syscall_read0']:
            break
        if time.monotonic() >= deadline:
            q.any_timeout = True
            q.emit(dict(kind='deadline', step='vdso-million-call-loop', exit_status=None, timed_out=True,
                        before=baseline, last=after))
            raise qualification.Failure('libc loop did not reach its final read sentinel')
        time.sleep(0.05)
    delta = {name: after[name] - baseline[name] for name in baseline}
    proof = dict(before=baseline, after=after, observed_delta=delta,
                 known_final_read_entries=1,
                 libc_loop_dispatch_entries=delta['vec_syscalls'] - 1,
                 iterations=1000000,
                 explanation='The first read was already sleeping at baseline. The final read is the sole allowed entry; no output occurs between the reads.')
    q.check('vdso-zero-loop-dispatch', delta == {'vec_syscalls': 1, 'vec_syscall_read0': 1}, proof)
    q.console_write('vdso-release-final-read', 'A')
    measured = wait_record(q, 'result')
    q.check('vdso-libc-p50', measured.get('ok') is True and measured.get('iterations') == 1000000 and
            measured.get('loop_errno') == 0 and isinstance(measured.get('p50_ns'), int) and
            isinstance(measured.get('p50_tsc'), int), measured)
    q.emit(dict(kind='vdso-measurement', **measured, dispatch_proof=proof))
    q.wait('vdso-wait', pid)


if __name__ == '__main__':
    if not any(arg == '--blob' or arg.startswith('--blob=') for arg in sys.argv[1:]):
        raise SystemExit('An explicit sealed --blob is required; do not accidentally qualify an older default image.')
    raise SystemExit(qualification.Qualification('vdso').execute(exercise))
