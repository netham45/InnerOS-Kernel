#!/usr/bin/env python3
"""Run the disposable VM and record the physical execution provenance."""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import socket
import subprocess
from datetime import datetime, timezone
ROOT = Path(__file__).resolve().parents[1]

def command_version(command):
    result = subprocess.run(
        command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False
    )
    return {
        'command': command,
        'exit_status': result.returncode,
        'output': result.stdout.decode(errors='replace').strip(),
    }


def sha256(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def cpu_model():
    cpuinfo = Path('/proc/cpuinfo')
    if cpuinfo.exists():
        for line in cpuinfo.read_text(errors='replace').splitlines():
            if line.startswith('model name') and ':' in line:
                return line.split(':', 1)[1].strip()
    return platform.processor() or 'unknown'

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--memory', type=int, default=4096)
    parser.add_argument('--cpus', type=int, default=4)
    parser.add_argument('--accelerator', choices=['tcg', 'kvm'], default='tcg')
    parser.add_argument('--cpu', help='CPU model override; TCG defaults to the conservative qemu64 model')
    parser.add_argument('--port', type=int, default=2222)
    parser.add_argument(
        '--runtime-ssh-port',
        type=int,
        default=2223,
        help='developer-host port forwarded to the same FreeBSD loopback port',
    )
    parser.add_argument(
        '--discard',
        action=argparse.BooleanOptionalAction,
        default=True,
        help='allow the guest block device to unmap discarded/zeroed clusters',
    )
    args = parser.parse_args()
    for name, value in (
        ('--port', args.port),
        ('--runtime-ssh-port', args.runtime_ssh_port),
    ):
        if value < 1 or value > 65535:
            parser.error(f'{name} must be between 1 and 65535')
    if args.port == args.runtime_ssh_port:
        parser.error('--port and --runtime-ssh-port must be distinct')
    selected_cpu = args.cpu or ('qemu64' if args.accelerator == 'tcg' else 'host')
    artifacts = ROOT / 'artifacts'
    artifacts.mkdir(exist_ok=True)
    for name in ['serial.sock', 'qmp.sock']:
        (artifacts / name).unlink(missing_ok=True)
    drive = f'file={ROOT / "vm/freebsd-work.qcow2"},format=qcow2,if=virtio'
    if args.discard:
        drive += ',discard=unmap,detect-zeroes=unmap'
    command = ['qemu-system-x86_64', '-machine', 'pc', '-accel', args.accelerator,
               '-cpu', selected_cpu,
               '-m', str(args.memory), '-smp', str(args.cpus),
               '-drive', drive,
               '-netdev', ('user,id=n0,'
                           f'hostfwd=tcp:127.0.0.1:{args.port}-:22,'
                           f'hostfwd=tcp:127.0.0.1:{args.runtime_ssh_port}-:{args.runtime_ssh_port}'),
               '-device', 'virtio-net-pci,netdev=n0', '-display', 'none', '-monitor', 'none',
               '-qmp', f'unix:{artifacts / "qmp.sock"},server=on,wait=off',
               '-chardev', f'socket,id=ser0,path={artifacts / "serial.sock"},server=on,wait=off,logfile={artifacts / "serial.log"}',
               '-serial', 'chardev:ser0']
    (artifacts / 'vm-command.json').write_text(json.dumps(command, indent=2) + '\n')
    lock = json.loads((ROOT / 'sources.lock.json').read_text())
    image = json.loads((artifacts / 'image.json').read_text())
    base = Path(image.get('base', ROOT / 'vm/freebsd-base.qcow2'))
    archive = Path(image.get(
        'archive', ROOT / 'vm' / lock['freebsd']['url'].rsplit('/', 1)[1]
    ))
    provenance = {
        'schema_version': 1,
        'recorded_at': datetime.now(timezone.utc).isoformat(),
        'host': {
            'hostname': socket.getfqdn(),
            'platform': platform.platform(),
            'machine': platform.machine(),
            'cpu_model': cpu_model(),
        },
        'qemu': command_version(['qemu-system-x86_64', '--version']),
        'qemu_img': command_version(['qemu-img', '--version']),
        'accelerator': args.accelerator,
        'cpu': selected_cpu,
        'memory_mib': args.memory,
        'virtual_cpus': args.cpus,
        'runtime_ssh_port': args.runtime_ssh_port,
        'discard_unmap': args.discard,
        'command': command,
        'images': {
            'compressed': {
                'path': str(archive),
                'size_bytes': archive.stat().st_size,
                'sha256': sha256(archive),
                'expected_sha256': lock['freebsd']['sha256'],
            },
            'immutable_base': {
                'path': str(base),
                'size_bytes': base.stat().st_size,
                'sha256': sha256(base),
                'writable': bool(base.stat().st_mode & 0o222),
            },
            'overlay': str(ROOT / 'vm/freebsd-work.qcow2'),
            'fetch_record': image,
        },
    }
    if provenance['images']['compressed']['sha256'] != lock['freebsd']['sha256']:
        raise SystemExit('compressed VM image no longer matches sources.lock.json')
    if provenance['images']['immutable_base']['writable']:
        raise SystemExit('immutable VM base is writable')
    (artifacts / 'vm-provenance.json').write_text(
        json.dumps(provenance, indent=2) + '\n'
    )
    print('VM_STARTING ' + str(artifacts / 'serial.sock'), flush=True)
    result = subprocess.run(command)
    (artifacts / 'vm-exit.json').write_text(
        json.dumps({'exit_status': result.returncode, 'provenance': provenance}, indent=2) + '\n'
    )
    raise SystemExit(result.returncode)

if __name__ == '__main__':
    main()
