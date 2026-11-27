#!/usr/bin/env python3
"""Run built mmap_layout fixtures; optional sysctl mutation is for disposable LKL guests only.

Default mode is read-only apart from the fixtures' own processes and works on
reference x86-64 Linux. --guest-sysctls additionally tests Linux ASLR/legacy
controls and restores their original values even on failure. Never run that
option on a workstation: it requires an explicit, matching guest hostname.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import time

MODES = [('default', []), ('unlimited', ['--unlimited']), ('compat', ['--compat']), ('no-randomize', ['--no-randomize'])]
ADDRESS_FIELDS = ('image', 'anonymous_first', 'anonymous_second', 'stack', 'vdso', 'interpreter', 'brk', 'map32', 'lowhint32', 'highhint32')


def run(binary, args):
    started = time.monotonic()
    try:
        result = subprocess.run([str(binary), *args], capture_output=True, text=True, timeout=30)
        status, timed_out, stdout, stderr = result.returncode, False, result.stdout, result.stderr
    except subprocess.TimeoutExpired as error:
        status, timed_out = 124, True
        stdout, stderr = error.stdout or b'', error.stderr or b''
        stdout = stdout.decode(errors='replace') if isinstance(stdout, bytes) else stdout
        stderr = stderr.decode(errors='replace') if isinstance(stderr, bytes) else stderr
    try:
        record = json.loads(stdout)
    except json.JSONDecodeError:
        record = None
    return {'exit_status': status, 'timed_out': timed_out, 'stdout': stdout, 'stderr': stderr,
            'record': record, 'seconds': time.monotonic() - started}


def addresses(case):
    record = case.get('record') or {}
    return tuple(record.get(name) for name in ADDRESS_FIELDS)


def collect(binary_dir, guest_sysctls=False, expected_guest_hostname=None):
    result = {'schema_version': 1, 'kind': 'mmap-layout-collection', 'cases': {}, 'checks': [], 'failures': [], 'binary_sha256': {}}
    for name in ('static-pie', 'pie', 'exec'):
        binary = binary_dir / name
        result['binary_sha256'][name] = hashlib.sha256(binary.read_bytes()).hexdigest()
        for mode, args in MODES:
            key = name + '/' + mode
            case = run(binary, args)
            result['cases'][key] = case
            if case['exit_status'] or case['timed_out'] or not case['record'] or case['record'].get('failures'):
                result['failures'].append(key)
        repeats = [run(binary, ['--no-randomize']) for _ in range(3)]
        stable = all(c['exit_status'] == 0 and not c['timed_out'] for c in repeats) and len({addresses(c) for c in repeats}) == 1
        result['checks'].append({'name': name + '/ADDR_NO_RANDOMIZE-stable', 'passed': stable, 'observations': repeats})
        if not stable:
            result['failures'].append(name + '/ADDR_NO_RANDOMIZE-stable')
    if guest_sysctls:
        hostname = Path('/proc/sys/kernel/hostname').read_text().strip()
        if not expected_guest_hostname or hostname != expected_guest_hostname:
            raise ValueError('--guest-sysctls requires a matching --expected-guest-hostname')
        knobs = {name: Path('/proc/sys') / name for name in ('kernel/randomize_va_space', 'vm/mmap_rnd_bits', 'vm/legacy_va_layout')}
        original = {name: path.read_text().strip() for name, path in knobs.items()}
        try:
            knobs['vm/legacy_va_layout'].write_text('0\n')
            for entropy in (28, 32):
                knobs['vm/mmap_rnd_bits'].write_text(str(entropy) + '\n')
                if int(knobs['vm/mmap_rnd_bits'].read_text()) != entropy:
                    result['failures'].append(f'mmap_rnd_bits/{entropy}/readback')
                for randomize in (0, 1, 2):
                    knobs['kernel/randomize_va_space'].write_text(str(randomize) + '\n')
                    if int(knobs['kernel/randomize_va_space'].read_text()) != randomize:
                        result['failures'].append(f'randomize_va_space/{randomize}/readback')
                    observations = [run(binary_dir / 'static-pie', []) for _ in range(3)]
                    distinct = len({addresses(case) for case in observations})
                    passed = all(case['exit_status'] == 0 and not case['timed_out'] for case in observations) and (distinct == 1 if randomize == 0 else distinct > 1)
                    name = f'mmap_rnd_bits/{entropy}/randomize_va_space/{randomize}'
                    result['checks'].append({'name': name, 'passed': passed, 'observations': observations})
                    if not passed:
                        result['failures'].append(name)
            for rejected in (27, 33):
                accepted = False
                try:
                    knobs['vm/mmap_rnd_bits'].write_text(str(rejected) + '\n')
                    accepted = True
                except OSError as error:
                    passed = error.errno == 22
                    result['checks'].append({'name': f'mmap_rnd_bits/reject/{rejected}', 'passed': passed, 'errno': error.errno})
                    if not passed:
                        result['failures'].append(f'mmap_rnd_bits/reject/{rejected}/errno/{error.errno}')
                if accepted:
                    result['failures'].append(f'mmap_rnd_bits/accepted/{rejected}')
            knobs['kernel/randomize_va_space'].write_text('2\n')
            knobs['vm/legacy_va_layout'].write_text('1\n')
            legacy = run(binary_dir / 'static-pie', ['--expect-legacy'])
            passed = legacy['exit_status'] == 0 and not legacy['timed_out']
            result['checks'].append({'name': 'legacy_va_layout/1', 'passed': passed, 'observations': [legacy]})
            if not passed:
                result['failures'].append('legacy_va_layout/1')
        finally:
            for name, value in original.items():
                knobs[name].write_text(value + '\n')
            result['sysctls_restored'] = {name: path.read_text().strip() == original[name] for name, path in knobs.items()}
            if not all(result['sysctls_restored'].values()):
                result['failures'].append('sysctl-restore')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binaries', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--guest-sysctls', action='store_true')
    parser.add_argument('--expected-guest-hostname', help='required with --guest-sysctls; must name this disposable guest')
    args = parser.parse_args()
    if args.output.exists():
        parser.error('refusing to overwrite an existing evidence file')
    result = collect(args.binaries, args.guest_sysctls, args.expected_guest_hostname)
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'cases': len(result['cases']), 'checks': len(result['checks']), 'failures': result['failures'], 'output': str(args.output)}))
    return int(bool(result['failures']))


if __name__ == '__main__':
    raise SystemExit(main())
