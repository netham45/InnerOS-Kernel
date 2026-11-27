#!/usr/bin/env python3
"""Run unchanged native CLI over the assigned FreeBSD VM SSH, returning its JSON locally.

This is a CLI transport, not a test implementation; iface_runner.py remains
responsible for BEGIN/RESULT ACKs and stops on guest transport failures.
"""
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys


def stage_blob(key, slot, guest_loader):
    blob = os.environ['IFACE_GUEST_BLOB']
    expected = os.environ['IFACE_GUEST_BLOB_SHA256']
    if not blob.startswith('/root/klkl/evidence-blobs/') or not re.fullmatch(r'[a-f0-9]{64}', expected):
        raise ValueError('test blob path or SHA256 is not a sealed archived image')
    if not guest_loader.startswith('/var/tmp/') or not guest_loader.endswith('/lkl_loader.ko'):
        raise ValueError('test loader path must name a guest-built kmod')
    guest = ['ssh', '-i', str(key), '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes',
             '-o', 'ConnectTimeout=8', '-o', 'StrictHostKeyChecking=no',
             '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ProxyCommand=ssh kvmhost -W %h:%p',
             '-p', str(2300 + 10 * slot), 'root@127.0.0.1']
    command = ('set -eu; cat > /boot/modules/lkl-core.bin; '
               'cp ' + shlex.quote(guest_loader) + ' /boot/modules/lkl_loader.ko; '
               'sha256 /boot/modules/lkl-core.bin /boot/modules/lkl_loader.ko')
    with subprocess.Popen(['ssh', 'kvmhost', 'cat ' + shlex.quote(blob)],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as source:
        try:
            result = subprocess.run([*guest, command], stdin=source.stdout,
                                    capture_output=True, text=True, timeout=180)
        finally:
            source.stdout.close()
        source_error = source.stderr.read()
        source.wait(timeout=30)
    if source.returncode or result.returncode:
        raise OSError(f'blob source exit={source.returncode} {source_error.decode(errors="replace")}; '
                      f'guest staging exit={result.returncode} {result.stderr}')
    hashes = dict(re.findall(r'SHA256 \((/boot/modules/[^)]+)\) = ([0-9a-f]{64})',
                             result.stdout))
    if hashes.get('/boot/modules/lkl-core.bin') != expected or not hashes.get('/boot/modules/lkl_loader.ko'):
        raise ValueError('guest test blob SHA256 or loader hash did not verify: ' + result.stdout)
    print(json.dumps(dict(kind='stage', slot=slot, blob_source=blob,
                          blob_sha256=expected, loader_source=guest_loader,
                          loader_sha256=hashes['/boot/modules/lkl_loader.ko'],
                          exit_status=0)), flush=True)
    return 0


def main(argv):
    slot = int(os.environ['IFACE_GUEST_SLOT'])
    guest_cli = os.environ['IFACE_GUEST_CLI']
    if slot not in range(1, 7) or not guest_cli.startswith('/var/tmp/'):
        raise ValueError('guest slot or native CLI path is outside assigned VM')
    key = Path.home() / 'lkl-freebsd/vm/id_ed25519'
    if not key.is_file():
        raise FileNotFoundError(key)
    if argv == ['--stage']:
        return stage_blob(key, slot, os.environ['IFACE_GUEST_LOADER'])
    if '--mock' in argv:
        raise ValueError('guest proxy must run real native calls only')
    arguments = list(argv)
    output = None
    if '--jsonl' in arguments:
        position = arguments.index('--jsonl')
        output = Path(arguments[position + 1])
        del arguments[position:position + 2]
    command = [
        'ssh', '-i', str(key), '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes',
        '-o', 'ConnectTimeout=8', '-o', 'StrictHostKeyChecking=no',
        '-o', 'UserKnownHostsFile=/dev/null',
        '-o', f'ProxyCommand=ssh kvmhost -W %h:%p',
        '-p', str(2300 + 10 * slot), 'root@127.0.0.1',
        shlex.join([guest_cli, *arguments]),
    ]
    try:
        result = subprocess.run(command, capture_output=True, timeout=60)
    except subprocess.TimeoutExpired as exc:
        print(f'guest CLI transport timed out: {exc}', file=sys.stderr)
        return 255
    if output is not None and result.returncode != 255 and result.stdout:
        with output.open('xb') as dest:
            dest.write(result.stdout)
            dest.flush()
            os.fsync(dest.fileno())
        directory = os.open(output.parent, os.O_RDONLY | getattr(os, 'O_DIRECTORY', 0))
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    sys.stdout.buffer.write(result.stdout if output is None else b'')
    sys.stderr.buffer.write(result.stderr)
    return result.returncode


if __name__ == '__main__':
    try:
        raise SystemExit(main(sys.argv[1:]))
    except (KeyError, ValueError, OSError, IndexError) as error:
        print(f'guest CLI transport setup failed: {error}', file=sys.stderr)
        raise SystemExit(255)
