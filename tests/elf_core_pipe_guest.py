#!/usr/bin/env python3
"""Prove the stock systemd-coredump pipe helper, not just ELF file writing."""
import argparse
import json
import os
from pathlib import Path
import resource
import shutil
import signal
import socket
import subprocess
import time


def command(argv, directory, name, timeout=60):
    done = subprocess.run(argv, text=True, capture_output=True, timeout=timeout)
    (directory / (name + '.stdout')).write_text(done.stdout)
    (directory / (name + '.stderr')).write_text(done.stderr)
    return {'argv': argv, 'exit_status': done.returncode,
            'stdout': done.stdout, 'stderr': done.stderr}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--expected-guest-hostname', required=True)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if socket.gethostname() != args.expected_guest_hostname or os.uname().release != '6.12.0':
        raise SystemExit('requires the explicitly named disposable LKL6.12 guest')
    if os.getuid() == 0:
        raise SystemExit('run the crashing fixture as the ordinary guest user')
    directory = args.output.resolve()
    directory.mkdir(mode=0o700, parents=True, exist_ok=False)
    binary = args.binary.resolve()
    prior_limit = resource.getrlimit(resource.RLIMIT_CORE)
    result = {'schema_version': 1, 'hostname': socket.gethostname(),
              'uname': list(os.uname()), 'uid': os.getuid(), 'binary': str(binary),
              'qualified': False, 'journal_attempts': []}
    try:
        ctl = shutil.which('coredumpctl')
        if not ctl:
            raise RuntimeError('install the stock systemd-coredump package first')
        pattern = Path('/proc/sys/kernel/core_pattern').read_text().strip()
        result['core_pattern'] = pattern
        result['core_pipe_limit'] = Path('/proc/sys/kernel/core_pipe_limit').read_text().strip()
        if not pattern.startswith('|') or '/systemd-coredump' not in pattern:
            raise RuntimeError('stock systemd-coredump PIPE pattern is not active; no direct-file fallback')
        result['socket_before'] = command(['systemctl', 'status', '--no-pager',
                                           'systemd-coredump.socket'], directory, 'socket-before')
        if prior_limit[1] == 0:
            raise RuntimeError('hard RLIMIT_CORE is zero')
        resource.setrlimit(resource.RLIMIT_CORE, (prior_limit[1], prior_limit[1]))
        started = time.time()
        process = subprocess.Popen([str(binary)], stdin=subprocess.DEVNULL,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   text=True, cwd=directory)
        try:
            stdout, stderr = process.communicate(timeout=60)
        except subprocess.TimeoutExpired:
            process.kill()
            stdout, stderr = process.communicate(timeout=10)
            result['crash_timed_out'] = True
        result['crash'] = {'pid': process.pid, 'exit_status': process.returncode,
                           'stdout': stdout, 'stderr': stderr}
        (directory / 'crash.stdout').write_text(stdout)
        (directory / 'crash.stderr').write_text(stderr)
        if result.get('crash_timed_out') or process.returncode != -signal.SIGSEGV:
            raise RuntimeError('fixture did not finish with the expected SIGSEGV')
        deadline = time.monotonic() + 60
        attempt = 0
        while True:
            info = command(['sudo', '-n', ctl, '--no-pager', '--since',
                            '@' + str(int(started)), 'info', str(process.pid)],
                           directory, 'info-' + str(attempt), timeout=30)
            result['journal_attempts'].append(info)
            if info['exit_status'] == 0 and 'crash_fixture' in info['stdout'] and 'main' in info['stdout']:
                result['qualified'] = True
                break
            if time.monotonic() >= deadline:
                raise RuntimeError('coredumpctl did not report this crash with its backtrace')
            attempt += 1
            time.sleep(2)
    except Exception as error:
        result['error'] = str(error)
    finally:
        resource.setrlimit(resource.RLIMIT_CORE, prior_limit)
        for name, argv in [('socket-after', ['systemctl', 'status', '--no-pager', 'systemd-coredump.socket']),
                           ('kernel-journal', ['sudo', '-n', 'journalctl', '-k', '--no-pager', '-n', '120']),
                           ('coredump-journal', ['sudo', '-n', 'journalctl', '--no-pager', '-n', '120',
                                                 'SYSLOG_IDENTIFIER=systemd-coredump'])]:
            try:
                result[name] = command(argv, directory, name)
            except Exception as error:
                result[name] = {'error': str(error)}
        (directory / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        print(json.dumps(result, sort_keys=True))
    return 0 if result['qualified'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
