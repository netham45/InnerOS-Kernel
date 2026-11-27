#!/usr/bin/env python3
"""Run native FreeBSD cases with durable BEGIN/RESULT ACKs before advancing."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys


def canonical(record):
    return (json.dumps(record, sort_keys=True, separators=(',', ':')) + '\n').encode()


def persist(path, record):
    payload = canonical(record)
    with path.open('xb') as output:
        output.write(payload)
        output.flush()
        os.fsync(output.fileno())
    descriptor = os.open(path.parent, os.O_RDONLY | getattr(os, 'O_DIRECTORY', 0))
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)
    return payload


def send(host, port, payload, seq):
    with socket.create_connection((host, port), timeout=10) as connection:
        connection.settimeout(10)
        connection.sendall(payload)
        response = bytearray()
        while not response.endswith(b'\n') and len(response) < 8192:
            data = connection.recv(8192 - len(response))
            if not data:
                break
            response.extend(data)
    ack = json.loads(response)
    if ack.get('ack') != seq or ack.get('sha256') != hashlib.sha256(payload).hexdigest():
        raise ValueError('collector did not commit expected record: ' + repr(ack))
    return ack


def stream(root, host, port, record):
    seq = record['seq']
    path = root / f'{seq:06d}-{record["kind"]}.json'
    payload = persist(path, record)
    try:
        send(host, port, payload, seq)
    except (OSError, ValueError, json.JSONDecodeError) as error:
        persist(root / f'transport-failure-{seq:06d}.json',
                dict(kind='TRANSPORT_FAILURE', seq=seq, inventory_id=record['inventory_id'],
                     target=record['target'], firmware=record['firmware'], error=str(error)))
        raise


def catalog(cli):
    listing = subprocess.run([cli, 'list'], capture_output=True, text=True, check=True)
    rows = [tuple(line.split('\t', 2)) for line in listing.stdout.splitlines()]
    if not rows or any(len(row) != 3 for row in rows) or len({row[0] for row in rows}) != len(rows):
        raise ValueError('native interface CLI returned incomplete or duplicate catalog')
    return rows


def stage_native_guest(cli, root):
    result = subprocess.run([cli, '--stage'], capture_output=True, text=True, timeout=210)
    if result.returncode:
        persist(root / 'stage-failure.json',
                dict(kind='stage-failure', exit_status=result.returncode,
                     stdout=result.stdout[:2048], stderr=result.stderr[:2048]))
        raise ValueError('native test blob/loader preflight failed: ' + result.stderr[:1024])
    receipt = json.loads(result.stdout)
    if (receipt.get('kind') != 'stage' or receipt.get('exit_status') != 0 or
            receipt.get('blob_sha256') != os.environ.get('IFACE_GUEST_BLOB_SHA256') or
            not re.fullmatch(r'[a-f0-9]{64}', receipt.get('loader_sha256', ''))):
        raise ValueError('guest staging did not prove test blob and loader hashes')
    persist(root / 'stage-receipt.json', receipt)



def run_one(cli, ident, tier, mock, case_path):
    command = [cli]
    if mock:
        command.append('--mock')
    command.extend(('--tier', tier, '--jsonl', str(case_path), 'run', ident))
    executed = subprocess.run(command, capture_output=True, text=True, timeout=45)
    if executed.returncode == 255 and os.environ.get('IFACE_GUEST_SLOT'):
        raise OSError('native guest CLI SSH transport failed: ' + executed.stderr[:1024])
    lines = case_path.read_text().splitlines() if case_path.is_file() else []
    if len(lines) != 1:
        return dict(inventory_id=ident, status='fail', checks=0, failed_checks=1,
                    exit_status=1, qualified=False, detail='native CLI returned no unique per-ID record',
                    cli_exit_status=executed.returncode, stderr=executed.stderr[:1024])
    record = json.loads(lines[0])
    if record.get('inventory_id') != ident:
        raise ValueError('native CLI result ID does not match requested ID')
    record['cli_exit_status'] = executed.returncode
    record['qualified'] = (record.get('status') == 'pass' and
                           record.get('checks', 0) > 0 and
                           record.get('failed_checks') == 0 and
                           record.get('qualified') is True and executed.returncode == 0)
    record['exit_status'] = 0 if record['qualified'] else 1
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--target', choices=('freebsd',), default='freebsd')
    parser.add_argument('--firmware', required=True, help='FreeBSD release (11.0, 11.4, 14.4)')
    parser.add_argument('--tier', required=True)
    parser.add_argument('--collector', required=True, help='host:port; collector must ACK every record')
    parser.add_argument('--output', required=True, type=Path, help='new unique local evidence directory')
    parser.add_argument('--run-id', required=True)
    parser.add_argument('--cli', required=True)
    parser.add_argument('--mock', action='store_true', help='host-only CLI regression mode')
    parser.add_argument('--id', action='append', dest='selected')
    args = parser.parse_args()
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]{0,63}', args.run_id):
        parser.error('invalid run ID')
    try:
        host, number = args.collector.rsplit(':', 1)
        port = int(number)
        if not host or port <= 0 or port > 65535:
            raise ValueError('invalid collector address')
        args.output.mkdir(parents=True, exist_ok=False)
        if os.environ.get('IFACE_GUEST_SLOT') and not args.mock:
            stage_native_guest(args.cli, args.output)
        rows = catalog(args.cli)
        known = {ident for ident, _, _ in rows}
        if args.selected and any(ident not in known for ident in args.selected):
            raise ValueError('requested interface ID is not in the compiled catalog')
        ids = args.selected or [ident for ident, _, _ in rows]
        seq = 0
        failures = 0
        for ident in ids:
            common = dict(run_id=args.run_id, inventory_id=ident, target='freebsd',
                          build_target='freebsd', firmware=args.firmware, tier=args.tier)
            stream(args.output, host, port, dict(common, seq=seq, kind='BEGIN'))
            seq += 1
            result = run_one(args.cli, ident, args.tier, args.mock,
                             args.output / f'case-{(seq - 1) // 2:06d}.jsonl')
            result.update(common, seq=seq, kind='RESULT')
            stream(args.output, host, port, result)
            failures += not result['qualified']
            seq += 1
        print(json.dumps(dict(kind='interface_run', run_id=args.run_id,
                              target='freebsd', firmware=args.firmware,
                              selected=len(ids), failures=failures,
                              exit_status=int(bool(failures)), output=str(args.output))))
        return int(bool(failures))
    except (OSError, ValueError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
        print(f'interface run stopped before advancing to next test: {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
