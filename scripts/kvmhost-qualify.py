#!/usr/bin/env python3
"""Run the requested gates on kvmhost, resynchronizing before every gate."""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_GATES = [
    'probe-instrumentation-guard',
    'probe-shared-window',
    'probe-shared-memory',
    'probe-ubuntu-translated-runtime',
    'probe-ubuntu-isa-census',
    'probe-ubuntu-translated-generator-critical-path',
    'probe-ubuntu-translated-journald',
    'probe-ubuntu-translated-init',
]


def run_stream(command, log_path):
    started = time.monotonic()
    with log_path.open('wb') as log:
        process = subprocess.Popen(
            command, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT
        )
        assert process.stdout is not None
        for chunk in iter(lambda: process.stdout.read(65536), b''):
            log.write(chunk)
            print(chunk.decode(errors='replace'), end='', flush=True)
        status = process.wait()
    return status, time.monotonic() - started


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--host', default='kvmhost')
    parser.add_argument('--root', default='/root/lkl-freebsd')
    parser.add_argument('--vm-port', type=int, default=2222)
    parser.add_argument('--runtime-ssh-port', type=int, default=2223)
    parser.add_argument('gates', nargs='*', default=DEFAULT_GATES)
    parser.add_argument(
        '--append',
        action='store_true',
        help='append reruns to an existing gate record instead of replacing it',
    )
    args = parser.parse_args()
    for name, port in (
        ('--vm-port', args.vm_port),
        ('--runtime-ssh-port', args.runtime_ssh_port),
    ):
        if port < 1 or port > 65535:
            parser.error(f'{name} must be between 1 and 65535')
    if args.vm_port == args.runtime_ssh_port:
        parser.error('--vm-port and --runtime-ssh-port must be distinct')
    artifacts = ROOT / 'artifacts'
    artifacts.mkdir(exist_ok=True)
    report_path = artifacts / 'kvm-gates.json'
    if args.append and report_path.exists():
        report = json.loads(report_path.read_text())
        report.pop('finished_at', None)
        report.pop('vm_provenance', None)
    else:
        report = {
            'started_at': datetime.now(timezone.utc).isoformat(),
            'host_alias': args.host,
            'remote_root': args.root,
            'runs': [],
        }
    report['runtime_ssh_port'] = args.runtime_ssh_port
    report['vm_port'] = args.vm_port
    setup_sync = subprocess.run(
        [
            'make', 'kvmhost-sync', f'KVMHOST={args.host}',
            f'KVMHOST_ROOT={args.root}',
            f'KVMHOST_RUNTIME_SSH_PORT={args.runtime_ssh_port}',
            f'KVMHOST_VM_PORT={args.vm_port}',
        ],
        cwd=ROOT,
    )
    if setup_sync.returncode:
        report['dependency_setup'] = {
            'executed': False,
            'sync_exit_status': setup_sync.returncode,
        }
        report_path.write_text(json.dumps(report, indent=2) + '\n')
        raise SystemExit(1)
    dependency_log = artifacts / 'kvm-dependencies.log'
    dependency_status, dependency_elapsed = run_stream(
        ['ssh', args.host, f'cd {args.root} && export VM_PORT={args.vm_port}; '
         'make sync && make dependencies'],
        dependency_log,
    )
    report['dependency_setup'] = {
        'executed': True,
        'exit_status': dependency_status,
        'elapsed_seconds': dependency_elapsed,
        'log': str(dependency_log.relative_to(ROOT)),
    }
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    if dependency_status:
        raise SystemExit(1)
    for gate in args.gates:
        sync = subprocess.run(
            [
                'make', 'kvmhost-sync', f'KVMHOST={args.host}',
                f'KVMHOST_ROOT={args.root}',
                f'KVMHOST_RUNTIME_SSH_PORT={args.runtime_ssh_port}',
                f'KVMHOST_VM_PORT={args.vm_port}',
            ],
            cwd=ROOT,
        )
        if sync.returncode:
            report['runs'].append({
                'gate': gate,
                'executed': False,
                'sync_exit_status': sync.returncode,
            })
            report_path.write_text(json.dumps(report, indent=2) + '\n')
            continue
        log_path = artifacts / ('kvm-' + gate + '.log')
        status, elapsed = run_stream(
            [
                'ssh', args.host,
                f'cd {args.root} && export VM_PORT={args.vm_port}; make sync && '
                f'LKL_HOST_SOCKET_SSH_PORT={args.runtime_ssh_port} '
                f'make {gate} VM_RUNTIME_SSH_PORT={args.runtime_ssh_port}',
            ],
            log_path,
        )
        subprocess.run(
            ['make', 'kvmhost-artifacts', f'KVMHOST={args.host}', f'KVMHOST_ROOT={args.root}'],
            cwd=ROOT,
            check=False,
        )
        report['runs'].append({
            'gate': gate,
            'executed': True,
            'exit_status': status,
            'elapsed_seconds': elapsed,
            'log': str(log_path.relative_to(ROOT)),
        })
        report_path.write_text(json.dumps(report, indent=2) + '\n')
    report['finished_at'] = datetime.now(timezone.utc).isoformat()
    report['vm_provenance'] = json.loads(
        (artifacts / 'kvmhost' / 'vm-provenance.json').read_text()
    )
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    raise SystemExit(0 if all(run.get('exit_status') == 0 for run in report['runs']) else 1)


if __name__ == '__main__':
    main()
