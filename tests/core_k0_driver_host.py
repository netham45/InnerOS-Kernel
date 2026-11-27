#!/usr/bin/env python3
"""Exercise the K0 driver summary against a simulated native VM harness."""
import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('k0', ROOT / 'scripts/core-k0.py')
k0 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(k0)
real_run = subprocess.run
failures = 0


def check(condition, description):
    global failures
    if not condition:
        failures += 1
        print('FAIL', description)


def drive(cycles, blob_kind='core', missing_errno=None, fail_cycle=None):
    work = ROOT / 'build/core-k0-driver-host'
    abi = work / 'include'
    abi.mkdir(parents=True, exist_ok=True)
    (abi / 'lkl_core_abi.h').write_text('/* simulated matching ABI */\n')
    blob = work / 'lkl-core.bin'
    blob.write_bytes(b'host-only loader blob simulation')
    output = Path(tempfile.mkdtemp()) / 'k0.jsonl'
    cases = ('old-protocol', 'empty', 'short-header', 'truncated', 'bad-entry')
    commands = []

    def fake_run(cmd, **kwargs):
        action = cmd[2]
        commands.append(cmd)
        if action == 'run':
            guest_timeout = int(cmd[cmd.index('--timeout') + 1])
            check(kwargs.get('timeout') == guest_timeout + k0.RUN_RECOVERY_BUDGET_SECONDS,
                  'outer K0 deadline preserves VM panic recovery budget')
        guest = {'exit_status': 0, 'timed_out': False, 'panic_detected': False}
        if action == 'run':
            command = cmd[-1]
            case = next((case for case in cases if f' {case};' in command), None)
            if case is not None:
                guest['serial_log_tail'] = ('' if case == missing_errno else
                    'module_register_init: MOD_LOAD (lkl_loader, 0x1234, 0) error 22\n')
            if fail_cycle is not None and f'"cycle":{fail_cycle}' in command:
                guest['exit_status'] = 1
        return subprocess.CompletedProcess(cmd, 0, json.dumps(guest) + '\n', '')

    old_argv = sys.argv
    sys.argv = ['core-k0.py', '--slot', '4', '--tier', '11d', '--cycles', str(cycles),
                '--blob', str(blob), '--blob-kind', blob_kind,
                '--abi-headers', str(abi), '--output', str(output)]
    subprocess.run = fake_run
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            try:
                status = k0.main()
            except RuntimeError:
                status = 1
    finally:
        subprocess.run = real_run
        sys.argv = old_argv
    records = [json.loads(line) for line in output.read_text().splitlines()]
    return status, records, commands, hashlib.sha256(blob.read_bytes()).hexdigest()


status, rows, commands, digest = drive(50)
summary = rows[-1]
check(status == 0 and summary['kind'] == 'summary' and summary['qualified'] is True and
      summary['exit_status'] == 0 and summary['failure'] is None, '50 real-core cycles qualify on success')
check(summary['blob_sha'] == digest and summary['cycles_completed'] == 50 and
      summary['rejection_cases_completed'] == ['old-protocol', 'empty', 'short-header', 'truncated', 'bad-entry'],
      'summary records blob digest, all five malformed cases and 50 completed cycles')
check(len([row for row in rows if row.get('kind') == 'loader-rejection-errno']) == 5,
      'each rejected malformed blob records the kernel error')
status, rows, _, _ = drive(50, missing_errno='bad-entry')
summary = rows[-1]
check(status == 1 and summary['qualified'] is False and summary['exit_status'] == 1 and
      summary['cycles_completed'] == 0 and summary['rejection_cases_completed'][-1] == 'truncated' and
      'bad-entry' in summary['failure'], 'missing fresh MOD_LOAD error fails and records completed cases')
status, rows, _, _ = drive(50, fail_cycle=7)
summary = rows[-1]
check(status == 1 and summary['qualified'] is False and summary['exit_status'] == 1 and
      summary['cycles_completed'] == 7 and summary['failure'].startswith('run failed:'),
      'a failed native cycle records the actual failure and seven completed cycles')
status, rows, _, _ = drive(50, blob_kind='stand-in')
check(status == 0 and rows[-1]['qualified'] is False, 'stand-in never qualifies')
status, rows, _, _ = drive(1)
check(status == 0 and rows[-1]['qualified'] is False, 'one-cycle diagnostic never qualifies')
print('core_k0_driver_host: %d failures' % failures)
sys.exit(1 if failures else 0)
