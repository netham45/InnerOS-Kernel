#!/usr/bin/env python3
"""Stock-Wine WoW64 selector transitions on an explicitly selected blob (docs/KERNEL_LKL_SEGMENT_ABI.md section 14): the cost of one round trip
64-bit -> compat -> 64-bit and the lkl_wine_patch gates.  Every fixture mode runs as its own SPAWN bracketed by SNAPSHOT core and ext-user, so each
row carries the core's emulation counters (vec_segemu_done, vec_segemu_redirect_*) and the kernel's patch counters for exactly that mode.

  core-segemu.py --slot N --tier 14|11 --blob BLOB [--wine-patch] [--fastcall] [--output F]

--wine-patch tests the enabled default without a boot override; without it the fixture explicitly boots lkl_wine_patch=0 to test emulation-only transitions. --fastcall sets the core's
opt-in raw-syscall fast table (BOOT flag LKL_BOOT_F_FASTCALL).  SEGEMU_MODES (comma list of the names below) selects modes; SEGEMU_LOAD_THREADS sizes
the lease load of the benchload rows.  Blobs without the patch counters (older blobs) record the patch gates as not applicable, never as passed.

Uses the native K2 harness (blocking PID 1, authenticated root, typed control operations, cleanup) exactly like core-fastpath.py.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_segemu_qualification', ROOT / 'scripts/core-k2.py')
qualification = importlib.util.module_from_spec(spec)
spec.loader.exec_module(qualification)
qualification.ASM_FIXTURES = ()
qualification.C_FIXTURES = ('kmod_init', 'wine32_sim', 'ldt_cs32')


def take_flag(name):
    if name in sys.argv:
        sys.argv.remove(name)
        return True
    return False


WINE_PATCH = take_flag('--wine-patch')
FASTCALL = take_flag('--fastcall')
if FASTCALL:
    os.environ['K2_BOOT_EXTRA'] = (os.environ.get('K2_BOOT_EXTRA', '') + ' --fastcall').strip()
if not any(arg == '--cmdline' or arg.startswith('--cmdline=') for arg in sys.argv[1:]):
    sys.argv += ['--cmdline', 'loglevel=7' if WINE_PATCH else 'loglevel=7 lkl_wine_patch=0']

LOAD = os.environ.get('SEGEMU_LOAD_THREADS', '4')
BENCH_CALLS = int(os.environ.get('SEGEMU_BENCH_CALLS', '20000'))
WARMUP = 200                                    # wine32_sim bench: warm-up round trips before the timed ones (counted by the core too)
MODES = [
    ('all', 'wine32_sim', ['all']),             # the stage-1 / stock-Wine regression set
    ('ldt_cs32', 'ldt_cs32', ['all']),
    ('w11', 'wine32_sim', ['w11']),
    ('w11threads', 'wine32_sim', ['w11threads']),
    ('w11fork', 'wine32_sim', ['w11fork']),
    ('w11neg-tmpl', 'wine32_sim', ['w11neg', 'tmpl']),
    ('w11neg-shared', 'wine32_sim', ['w11neg', 'shared']),
    ('w11neg-private', 'wine32_sim', ['w11neg', 'private']),
    ('w11neg-roteb', 'wine32_sim', ['w11neg', 'roteb']),
    ('w11sig', 'wine32_sim', ['w11sig', '2']),
    ('w11stale', 'wine32_sim', ['w11stale']),
] + [('bench-' + form, 'wine32_sim', ['bench', form, str(BENCH_CALLS)]) for form in ('ljmp', 'iretq', 'fsload', 'w11', 'w11neg')] \
  + [('benchload-' + form, 'wine32_sim', ['benchload', LOAD, form, str(BENCH_CALLS)]) for form in ('ljmp', 'w11', 'w11neg')]
CORE_FIELDS = ('vec_segemu_done', 'vec_segemu_declined', 'vec_segemu_redirect_count', 'vec_segemu_redirect_cycles', 'vec_exceptions', 'vec_syscalls')
PATCH_FIELDS = ('wine_patch_fs', 'wine_patch_cs', 'wine_patch_declined', 'wine_patch_failed', 'wine_tls_reserved')


def records(text, fixture):
    rows = []
    for line in text.splitlines():
        start = line.find('{')
        if start < 0:
            continue
        try:
            row = json.loads(line[start:])
        except (ValueError, TypeError):
            continue
        if isinstance(row, dict) and row.get('fixture') == fixture:
            rows.append(row)
    return rows


def counters(q, step):
    core = q.snapshot(step + '-core', 'core')
    ext = q.snapshot(step + '-ext-user', 'ext-user')
    q.check(step + '-counter-schema', all(isinstance(core.get(name), int) for name in CORE_FIELDS), core, blocked=True)
    values = {name: core[name] for name in CORE_FIELDS}
    for name in ('fast_setfs_hits', 'fast_setfs_refused'):      # newer blobs (the arch_prctl fast path)
        if isinstance(core.get(name), int):
            values[name] = core[name]
    for name in PATCH_FIELDS:
        if isinstance(ext.get(name), int):
            values[name] = ext[name]
    return values


def wait_done(q, fixture, offset, label, seconds):
    deadline = time.monotonic() + seconds
    while True:
        q.logs('segemu-' + label + '-console')
        rows = records(q.console_text[offset:], fixture)
        done = [row for row in rows if row.get('event') == 'done']
        if done:
            return rows, done[-1]
        if time.monotonic() >= deadline:
            q.any_timeout = True
            q.emit(dict(kind='deadline', step='segemu-' + label, exit_status=None, timed_out=True, fixture_records=rows))
            raise qualification.Failure('segemu fixture did not finish: ' + label)
        time.sleep(0.5)


def expectations(label, rows, delta, has_patch):
    """(name, condition, details) gates of one mode; the patch gates only when the blob counts patches."""
    gates = []
    w11 = next((row for row in rows if row.get('event') == 'w11'), {})
    emulated = delta['vec_segemu_done']
    if label == 'w11':
        rounds = w11.get('rounds', 0)
        gates.append(('w11-exe-unchanged-on-disk', w11.get('exe_unchanged') is True and w11.get('exe_hash_known') is True, w11))
        if WINE_PATCH and has_patch:
            gates.append(('w11-patched-emulations-bounded', emulated <= 4, dict(delta=delta, w11=w11)))
            gates.append(('w11-teb-fs-is-alias', w11.get('teb_fs') not in (None, 0x63) and (w11['teb_fs'] & 7) == 7, w11))
            gates.append(('w11-text-patched', w11.get('text') == 1 and (w11.get('imm', 0) & 7) == 7, w11))
            gates.append(('w11-patch-counters', delta.get('wine_patch_fs', 0) >= 1 and delta.get('wine_patch_cs', 0) >= 1, delta))
        elif not WINE_PATCH:
            gates.append(('w11-unpatched-two-emulations-per-round', emulated >= 2 * rounds, dict(delta=delta, w11=w11)))
            gates.append(('w11-unpatched-teb-and-text', w11.get('teb_fs') == 0x63 and w11.get('text') == 0, w11))
    elif label == 'w11threads' and WINE_PATCH and has_patch:
        # each of the N barrier threads pays its own first %fs load and may reach the far jump before the first code patch lands (2 N); each churn thread its own %fs load
        gates.append(('w11threads-emulations-bounded', emulated <= 2 * w11.get('threads', 0) + w11.get('churn_threads', 0) + 4, dict(delta=delta, w11=w11)))
        gates.append(('w11threads-distinct-aliases', w11.get('distinct_teb_fs') == w11.get('threads'), w11))
    elif label == 'w11fork' and WINE_PATCH and has_patch:
        gates.append(('w11fork-child-needs-no-emulation', emulated <= 4, dict(delta=delta, w11=w11)))
    elif label.startswith('w11neg-'):
        rounds = w11.get('rounds', 0)
        case = label.split('-', 1)[1]
        if case == 'tmpl':
            gates.append(('w11neg-tmpl-never-patched', emulated >= 2 * rounds and w11.get('teb_fs') == 0x63 and w11.get('code_unchanged') is True, dict(delta=delta, w11=w11)))
        elif WINE_PATCH and has_patch and case == 'shared':
            gates.append(('w11neg-shared-code-never-patched', emulated >= rounds and w11.get('code_unchanged') is True and w11.get('text') == 0, dict(delta=delta, w11=w11)))
        elif WINE_PATCH and has_patch and case == 'private':
            gates.append(('w11neg-private-copy-patched', emulated <= 4 and w11.get('text') == 1, dict(delta=delta, w11=w11)))
        elif WINE_PATCH and has_patch and case == 'roteb':
            gates.append(('w11neg-readonly-teb-not-patched', emulated >= rounds and w11.get('teb_fs') == 0x63, dict(delta=delta, w11=w11)))
    elif label == 'w11stale':
        stale = next((row for row in rows if row.get('event') == 'w11stale'), {})
        if WINE_PATCH and has_patch:
            gates.append(('w11stale-faults-never-aliases', stale.get('outcome') == 'fault', stale))
    return gates


def exercise(q):
    q.emit({
        'kind': 'segemu-driver-provenance',
        'wine_patch': WINE_PATCH, 'fastcall': FASTCALL, 'load_threads': LOAD, 'bench_calls': BENCH_CALLS,
        'base_driver_sha256': hashlib.sha256((ROOT / 'scripts/core-k2.py').read_bytes()).hexdigest(),
        'driver_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        'fixture_sha256': {name: hashlib.sha256((ROOT / 'fixtures' / (name + '.c')).read_bytes()).hexdigest() for name in ('wine32_sim', 'ldt_cs32')},
    })
    frequency_text = q.run('segemu-native-tsc-frequency', 'sysctl -n machdep.tsc_freq').get('stdout', '').strip()
    q.check('segemu-tsc-frequency', frequency_text.isdigit() and int(frequency_text) > 0, frequency_text)
    tsc_hz = int(frequency_text)
    selected = [name for name in os.environ.get('SEGEMU_MODES', '').split(',') if name]
    for label, fixture, argv in MODES:
        if selected and label not in selected:
            continue

        def mode(label=label, fixture=fixture, argv=argv):
            before = counters(q, 'segemu-' + label + '-before')
            offset = len(q.console_text)
            pid = q.spawn('segemu-' + label + '-spawn', q.fixture_dir_linux + '/' + fixture + '-linux', *argv)
            rows, done = wait_done(q, fixture, offset, label, 900)
            exit_row = q.wait('segemu-' + label + '-wait', pid, expected_status=None)
            after = counters(q, 'segemu-' + label + '-after')
            delta = {name: after[name] - before[name] for name in after if name in before}
            has_patch = all(name in after for name in PATCH_FIELDS)
            failures = [row for row in rows if row.get('ok') is False]
            q.emit(dict(kind='segemu-mode', step='segemu-' + label, label=label, argv=argv, wine_patch=WINE_PATCH, fastcall=FASTCALL,
                        counters_before=before, counters_after=after, counters_delta=delta, fixture_records=rows, exit=exit_row))
            q.check('segemu-' + label + '-fixture-ok', done.get('ok') is True and not failures and exit_row.get('status') == 0,
                    dict(done=done, failures=failures, exit=exit_row))
            for row in rows:
                if row.get('event') != 'bench':
                    continue
                calls = row['calls'] + WARMUP
                redirects = delta['vec_segemu_redirect_count']
                q.emit(dict(kind='segemu-bench', step='segemu-' + label + '-' + row['form'], label=label, form=row['form'], wine_patch=WINE_PATCH,
                            fastcall=FASTCALL, load=label.startswith('benchload'), us_per_round_trip=row['ns_per_call'] / 1000.0,
                            emulations_per_round_trip=delta['vec_segemu_done'] / calls,
                            redirects_per_round_trip=redirects / calls,
                            core_service_us_per_redirect=(delta['vec_segemu_redirect_cycles'] / redirects * 1e6 / tsc_hz) if redirects else None,
                            syscalls_per_round_trip=delta['vec_syscalls'] / calls, setfs_fast_per_round_trip=delta.get('fast_setfs_hits', 0) / calls,
                            counters_delta=delta, teb_fs=row.get('teb_fs')))
            for name, condition, details in expectations(label, rows, delta, has_patch):
                q.check('segemu-' + name, condition, details)
            if WINE_PATCH and not has_patch:
                q.emit(dict(kind='diagnostic', step='segemu-' + label + '-patch-gates', note='blob has no wine_patch_* counters: patch gates not applicable'))

        q.gate('segemu-' + label, mode)


if __name__ == '__main__':
    if not any(arg == '--blob' or arg.startswith('--blob=') for arg in sys.argv[1:]):
        raise SystemExit('An explicit --blob is required.')
    raise SystemExit(qualification.Qualification('segemu').execute(exercise))
