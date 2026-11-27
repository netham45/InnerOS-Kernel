#!/usr/bin/env python3
"""Capture Phase 3 ARMED and post-wake result without a collector restart gap.

Start before loading the carrier; prompt for physical rest/wake only after
POSTWAKE_LISTENER_READY appears. No connection to the runtime's port 9634.
"""
import argparse
import os
from pathlib import Path
import re
import socket
import time


def durable_result(path, data):
    with path.open('xb') as output:
        output.write(data)
        output.flush()
        os.fsync(output.fileno())
    directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(directory)
    finally:
        os.close(directory)


def capture(host, port, seconds, name, path):
    print(f'{name}_LISTENER_READY host={host} port={port} timeout={seconds}', flush=True)
    deadline = time.monotonic() + seconds
    while True:
        try:
            connection = socket.create_connection((host, port), timeout=5)
            break
        except OSError:
            if time.monotonic() >= deadline:
                raise TimeoutError(f'{name}: no result before deadline')
            time.sleep(0.05)
    with connection:
        connection.settimeout(seconds)
        chunks = []
        while chunk := connection.recv(4096):
            chunks.append(chunk)
    result = b''.join(chunks)
    if not result:
        raise RuntimeError(f'{name}: result connection closed without data')
    durable_result(path, result)
    print(result.decode('utf-8', 'replace'), flush=True)
    return result.decode('ascii', 'replace')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', required=True)
    parser.add_argument('--port', type=int, default=9633)
    parser.add_argument('--output', type=Path, required=True,
                        help='existing launch directory; result names must not exist')
    parser.add_argument('--carrier-window', type=int, default=120)
    parser.add_argument('--wake-window', type=int, default=900)
    args = parser.parse_args()
    carrier = capture(args.host, args.port, args.carrier_window, 'CARRIER',
                      args.output / 'carrier-9633.log')
    if not carrier.startswith('BYEPERVISOR_1060_ARMED '):
        raise RuntimeError('carrier did not arm; refusing post-wake step')
    wake = capture(args.host, args.port, args.wake_window, 'POSTWAKE',
                   args.output / 'postwake-9633.log')
    if (not re.search(r'\bresult=0\s+phase=3\b', wake) or
            not re.search(r'\bp2_state=00000003\b', wake) or
            not re.search(r'\bp2_sum=(?!0{16}\b)[0-9a-f]{16}\b', wake)):
        raise RuntimeError('post-wake result failed Phase 3 state/checksum gate')
    print('PHASE3_WAKE_VERIFIED', flush=True)


if __name__ == '__main__':
    main()
