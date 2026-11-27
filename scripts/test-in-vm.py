#!/usr/bin/env python3
"""Execute a guest command with timeout and preserve actual SSH exit status."""
import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess
import time


from rootfs_isolation import ROOTFS_PLACEHOLDER

CANONICAL_ROOTFS = "build/ubuntu-rootfs.ext4"
VM_ROOT = Path(os.environ.get("LKL_VM_ROOT", "/home/builder/lkl-freebsd"))
ROOT = Path(__file__).resolve().parents[1]

def configured_port():
    text = os.environ.get('VM_PORT', '2222')
    try:
        port = int(text)
    except ValueError as error:
        raise ValueError('VM_PORT must be numeric') from error
    if port < 1 or port > 65535:
        raise ValueError('VM_PORT must be between 1 and 65535')
    return port

def configured_ssh_user():
    user = os.environ.get("VM_SSH_USER", "root")
    if user not in ("root", "builder"):
        raise ValueError("VM_SSH_USER must be root or builder")
    return user


def ssh_args(user=None, port=None):
    selected_port = configured_port() if port is None else port
    selected_user = configured_ssh_user() if user is None else user
    return ['ssh', '-i', str(ROOT / 'vm/id_ed25519'), '-p', str(selected_port),
            '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=accept-new',
            '-o', f'UserKnownHostsFile={ROOT / "vm/known_hosts"}',
            '-o', 'ConnectTimeout=15', f'{selected_user}@127.0.0.1']

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--name', required=True)
    parser.add_argument('--port', type=int, default=configured_port())
    parser.add_argument('--timeout', type=int, default=300)
    parser.add_argument('--user', choices=['root', 'builder'], default='builder')
    parser.add_argument(
        "--manage-canonical-rootfs", action="store_true",
        help="allow an image-management command to access the canonical rootfs",
    )
    parser.add_argument('command')
    args = parser.parse_args()
    if args.port < 1 or args.port > 65535:
        parser.error('--port must be between 1 and 65535')
    if not args.name.replace('-', '').replace('_', '').isalnum():
        parser.error('name must contain only letters, digits, hyphens and underscores')
    log_prefix = (
        "/tmp/lkl-builder-" if configured_ssh_user() == "builder"
        else "/tmp/lkl-"
    )
    log = log_prefix + args.name + ".log"
    inner = args.command.replace("/home/builder/lkl-freebsd", str(VM_ROOT))
    if CANONICAL_ROOTFS in inner and not args.manage_canonical_rootfs:
        isolated_command = inner.replace(CANONICAL_ROOTFS, ROOTFS_PLACEHOLDER)
        inner = shlex.join([
            "python3", str(VM_ROOT / "scripts" / "rootfs_isolation.py"),
            "run", "--canonical", str(VM_ROOT / CANONICAL_ROOTFS),
            "--prefix", f"vm-test-{args.name}",
            "--marker", "VM_CANONICAL_ROOTFS_SHA256",
            "--", "sh", "-c", isolated_command,
        ])
    # These are supervisor/runtime diagnostics, not guest OS settings. Forward
    # only exact enabled values through ssh and su so matrix-wide opt-ins
    # actually exercise every runtime binary.
    forwarded = []
    for name in ("LKL_LOCK_ORDER_ASSERT", "LKL_MIXED_CENSUS"):
        if os.environ.get(name) == "1":
            forwarded.append(f"{name}=1")
    if forwarded:
        inner = 'env ' + ' '.join(forwarded) + ' sh -c ' + shlex.quote(inner)
    if args.user == 'builder' and configured_ssh_user() == 'root':
        # FreeBSD su(1) applies WEXITSTATUS even when its child was killed,
        # turning a directly propagated signal into status 0.  Keep a shell
        # outside the command so it converts signal termination to 128+signal.
        builder_command = (
            f'sh -c {shlex.quote(inner)}; status=$?; exit "$status"'
        )
        status_shell = 'sh -c ' + shlex.quote(builder_command)
        inner = 'su -l builder -c ' + shlex.quote(status_shell)
    # Full traces stay in the guest file and local artifact. Duplicating a
    # multi-megabyte execution trace onto the emulated serial port delays results.
    marker = f'VM_TEST_RESULT name={args.name} status=%d log={log}\\n'
    console_record = (
        f'if [ -w /dev/console ]; then '
        f'printf {shlex.quote(marker)} "$status" > /dev/console; fi'
    )
    remote = (
        f'timeout -k 10 {args.timeout} sh -c {shlex.quote(inner)} > {log} 2>&1; '
        f'status=$?; {console_record}; cat {log}; exit "$status"'
    )
    started = time.monotonic()
    timed_out = False
    try:
        process = subprocess.run(ssh_args(port=args.port) + [remote], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=args.timeout + 30)
        output, status = process.stdout, process.returncode
        timed_out = status == 124
    except subprocess.TimeoutExpired as error:
        output, status, timed_out = error.stdout or b'', None, True
    artifacts = ROOT / 'artifacts'
    artifacts.mkdir(exist_ok=True)
    (artifacts / (args.name + '.log')).write_bytes(output)
    report = {'command': args.command, 'user': args.user, 'vm_port': args.port,
              'exit_status': status, 'timed_out': timed_out,
              'vm_root': str(VM_ROOT),
              'timeout_seconds': args.timeout,
              'elapsed_seconds': time.monotonic() - started,
              'vm_command': json.loads((artifacts / 'vm-command.json').read_text()),
              'vm_provenance': json.loads(
                  (artifacts / 'vm-provenance.json').read_text()
              ),
              'sources': json.loads((ROOT / 'sources.lock.json').read_text())}
    (artifacts / (args.name + '.json')).write_text(json.dumps(report, indent=2) + '\n')
    print(output.decode(errors='replace'), end='')
    print(json.dumps(report), flush=True)
    raise SystemExit(124 if timed_out else status)

if __name__ == '__main__':
    main()
