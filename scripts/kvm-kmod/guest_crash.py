#!/usr/bin/env python3
"""Configure Ubuntu core files and copy failed-process evidence before PID 1 poweroff.

The SSH connection reaches only the already booted, assigned slot. A failed
command is recorded rather than inferred from a filename or a printed marker.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys

PATTERN = '/var/crash/core.%e.%p.%t'
CORE_NAME = re.compile(r'^core\.[A-Za-z0-9._-]+$')
SEGFAULT = re.compile(r'segfault|segmentation fault|sigsegv|general protection|trap', re.I)


def ssh_args(host, port, key):
    return ['ssh', '-T', '-J', host, '-p', str(port), '-i', str(key),
            '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes',
            '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
            '-o', 'ConnectTimeout=15', 'ubuntu@127.0.0.1']


def text(value):
    return value.decode(errors='replace') if isinstance(value, bytes) else value or ''


def command(ssh, remote, timeout=30):
    try:
        done = subprocess.run([*ssh, remote], capture_output=True, text=True, timeout=timeout, check=False)
        return dict(command=[*ssh, remote], exit_status=done.returncode, timed_out=False,
                    stdout=done.stdout, stderr=done.stderr)
    except subprocess.TimeoutExpired as error:
        return dict(command=[*ssh, remote], exit_status=None, timed_out=True,
                    stdout=text(error.stdout), stderr=text(error.stderr))
    except OSError as error:
        return dict(command=[*ssh, remote], exit_status=None, timed_out=False, error=str(error))


def configure(ssh):
    remote = ('sudo -n /bin/sh -c ' + shlex.quote(
        "mkdir -p /var/crash && chmod 1777 /var/crash && "
        "printf '%s\\n' " + shlex.quote(PATTERN) +
        " > /proc/sys/kernel/core_pattern && cat /proc/sys/kernel/core_pattern"))
    outcome = command(ssh, remote)
    outcome['passed'] = (outcome['exit_status'] == 0 and not outcome['timed_out']
                         and outcome.get('stdout', '').strip() == PATTERN)
    return outcome


def capture(ssh, directory):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=False)
    log = command(ssh, 'sudo -n dmesg', timeout=30)
    lines = [line for line in log.get('stdout', '').splitlines() if SEGFAULT.search(line)]
    (directory / 'dmesg-segfault.log').write_text('\n'.join(lines) + ('\n' if lines else ''))
    listed = command(ssh, "sudo -n find /var/crash -maxdepth 1 -type f -name 'core.*' -print", timeout=30)
    results = []
    seen = set()
    for path in listed.get('stdout', '').splitlines() if listed['exit_status'] == 0 else []:
        name = Path(path).name
        if path != '/var/crash/' + name or not CORE_NAME.fullmatch(name) or name in seen:
            results.append(dict(path=path, exit_status=None, error='invalid or duplicate core path'))
            continue
        seen.add(name)
        target = directory / name
        remote = 'sudo -n cat -- ' + shlex.quote(path)
        try:
            with target.open('xb') as output:
                done = subprocess.run([*ssh, remote], stdout=output, stderr=subprocess.PIPE,
                                      timeout=180, check=False)
            record = dict(path=path, local_path=str(target), exit_status=done.returncode,
                          timed_out=False, stderr=done.stderr.decode(errors='replace'))
        except subprocess.TimeoutExpired as error:
            record = dict(path=path, local_path=str(target), exit_status=None,
                          timed_out=True, stderr=(error.stderr or b'').decode(errors='replace'))
        except OSError as error:
            record = dict(path=path, local_path=str(target), exit_status=None,
                          timed_out=False, error=str(error))
        if record['exit_status'] == 0:
            with target.open('rb') as stream:
                record.update(bytes=target.stat().st_size,
                              sha256=hashlib.file_digest(stream, 'sha256').hexdigest())
        results.append(record)
    report = dict(core_pattern=PATTERN, dmesg=log, dmesg_segfault_lines=lines,
                  listing=listed, core_files=results,
                  passed=log['exit_status'] == 0 and listed['exit_status'] == 0
                         and all(item['exit_status'] == 0 for item in results))
    (directory / 'capture.json').write_text(json.dumps(report, indent=2) + '\n')
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('configure', 'capture'))
    parser.add_argument('--host', default='kvmhost')
    parser.add_argument('--port', required=True, type=int)
    parser.add_argument('--key', required=True, type=Path)
    parser.add_argument('--directory', required=True, type=Path)
    args = parser.parse_args()
    ssh = ssh_args(args.host, args.port, args.key)
    if args.action == 'configure':
        args.directory.mkdir(parents=True, exist_ok=True)
        result = configure(ssh)
        (args.directory / 'setup.json').write_text(json.dumps(result, indent=2) + '\n')
    else:
        result = capture(ssh, args.directory)
    print(json.dumps({'action': args.action, 'passed': result['passed'],
                      'directory': str(args.directory)}), flush=True)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
