#!/usr/bin/env python3
"""Durable per-interface TCP evidence collector; ACK means file and directory fsync."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import socketserver
import threading

RUN_ID = re.compile(r'[A-Za-z0-9][A-Za-z0-9_.-]{0,63}\Z')
TARGETS = {'freebsd', 'ps5'}
MAX_RECORD = 16384


class CollectorError(ValueError):
    pass


def canonical(record):
    return (json.dumps(record, sort_keys=True, separators=(',', ':')) + '\n').encode()


def durable_new(path, payload):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, 'wb') as output:
            output.write(payload)
            output.flush()
            os.fsync(output.fileno())
    except BaseException:
        path.unlink(missing_ok=True)
        raise
    directory = os.open(path.parent, os.O_RDONLY | getattr(os, 'O_DIRECTORY', 0))
    try:
        os.fsync(directory)
    finally:
        os.close(directory)


def accept(root, record, sequences):
    if not isinstance(record, dict):
        raise CollectorError('record must be an object')
    run = record.get('run_id')
    seq = record.get('seq')
    kind = record.get('kind')
    ident = record.get('inventory_id')
    target = record.get('target')
    firmware = record.get('firmware')
    if (not isinstance(run, str) or not RUN_ID.fullmatch(run) or
            type(seq) is not int or seq < 0 or seq >= 1000000 or
            kind not in ('BEGIN', 'RESULT') or
            kind != ('BEGIN' if seq % 2 == 0 else 'RESULT') or
            not isinstance(ident, str) or not ident or len(ident) > 127 or
            target not in TARGETS or not isinstance(firmware, str) or
            not firmware or len(firmware) > 32):
        raise CollectorError('invalid run, sequence, test ID or target metadata')
    if kind == 'RESULT':
        status = record.get('status')
        checks = record.get('checks')
        failed = record.get('failed_checks')
        qualified = record.get('qualified')
        exit_code = record.get('exit_status')
        if (status not in ('pass', 'fail', 'NOT_IMPLEMENTED', 'NOT_RUN',
                          'STATIC_ONLY', 'FORBIDDEN') or
                type(checks) is not int or checks < 0 or
                type(failed) is not int or failed < 0 or
                type(qualified) is not bool or type(exit_code) is not int or
                qualified != (status == 'pass' and checks > 0 and failed == 0 and exit_code == 0) or
                (status == 'NOT_IMPLEMENTED' and exit_code == 0)):
            raise CollectorError('result is inconsistent or counts an unimplemented ID as a pass')
        if status in ('STATIC_ONLY', 'FORBIDDEN') and (
                target != 'ps5' or checks != 0 or failed != 0 or
                exit_code != 0 or qualified):
            raise CollectorError('PS5 host-only proof cannot masquerade as an executed result')
        if status == 'NOT_RUN' and (
                target != 'ps5' or checks != 0 or failed != 0 or
                exit_code == 0 or qualified or record.get('origin') != 'host_ledger' or
                record.get('observed_on_console') is not False):
            raise CollectorError('skipped callback must fail and retain host-only origin')
    directory = root / run
    fresh = not directory.exists()
    directory.mkdir(mode=0o700, parents=False, exist_ok=True)
    if fresh:
        parent = os.open(root, os.O_RDONLY | getattr(os, 'O_DIRECTORY', 0))
        try:
            os.fsync(parent)
        finally:
            os.close(parent)
    path = directory / f'{seq:06d}-{kind}.json'
    data = canonical(record)
    if run not in sequences:
        existing = sorted(int(p.name[:6]) for p in directory.glob('??????-*.json'))
        if existing != list(range(len(existing))):
            raise CollectorError('run directory contains a sequence gap')
        sequences[run] = len(existing)
    if path.exists():
        if path.read_bytes() != data or seq > sequences[run]:
            raise CollectorError('evidence path collision with different contents')
        # If fsync of the parent failed after the exclusive write, a retry
        # must establish durability and advance the in-memory sequence.
        if seq == sequences[run]:
            with path.open('rb') as existing:
                os.fsync(existing.fileno())
            directory_fd = os.open(directory, os.O_RDONLY | getattr(os, 'O_DIRECTORY', 0))
            try:
                os.fsync(directory_fd)
            finally:
                os.close(directory_fd)
            sequences[run] += 1
        return dict(ack=seq, sha256=hashlib.sha256(data).hexdigest(), path=str(path))
    if seq != sequences[run]:
        raise CollectorError(f'out-of-order record: expected {sequences[run]}, got {seq}')
    if seq > 0:
        previous_kind = 'RESULT' if kind == 'BEGIN' else 'BEGIN'
        previous = json.loads((directory / f'{seq-1:06d}-{previous_kind}.json').read_text())
        if kind == 'RESULT' and previous['inventory_id'] != ident:
            raise CollectorError('RESULT ID differs from preceding BEGIN')
        if previous['target'] != target or previous['firmware'] != firmware:
            raise CollectorError('target or firmware changed within one run')
    durable_new(path, data)
    sequences[run] += 1
    return dict(ack=seq, sha256=hashlib.sha256(data).hexdigest(), path=str(path))


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, address, root):
        super().__init__(address, Handler)
        self.root = root
        self.lock = threading.Lock()
        self.sequences = {}


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        self.connection.settimeout(10)
        line = self.rfile.readline(MAX_RECORD + 1)
        try:
            if not line.endswith(b'\n') or len(line) > MAX_RECORD:
                raise CollectorError('record is truncated or too large')
            record = json.loads(line)
            with self.server.lock:
                reply = accept(self.server.root, record, self.server.sequences)
        except (CollectorError, OSError, ValueError, KeyError, TypeError) as error:
            reply = dict(error=str(error))
        self.wfile.write(canonical(reply))
        self.wfile.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--host', default='127.0.0.1')
    parser.add_argument('--port', type=int, default=0)
    args = parser.parse_args()
    args.output.mkdir(mode=0o700, parents=True, exist_ok=False)
    with Server((args.host, args.port), args.output) as server:
        print(json.dumps(dict(host=server.server_address[0], port=server.server_address[1],
                              output=str(args.output))), flush=True)
        server.serve_forever()


if __name__ == '__main__':
    main()
