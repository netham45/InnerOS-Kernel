#!/usr/bin/env python3
"""Receive one framed /dev/fcram dump from a PS5 payload."""

import argparse
import hashlib
import json
from pathlib import Path
import socket
import struct
import time

FRAME = struct.Struct("<I")


def receive_exact(connection, amount):
    data = bytearray()
    while len(data) < amount:
        part = connection.recv(amount - len(data))
        if not part:
            raise RuntimeError(f"stream ended at {len(data):#x} of {amount:#x} bytes")
        data.extend(part)
    return bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--host", default="192.168.3.211")
    parser.add_argument("--port", type=int, default=9632)
    parser.add_argument("--retry", type=int, default=120)
    parser.add_argument("--offset", type=lambda v: int(v, 0), default=0,
                        help="skip this many bytes of the stream before saving")
    parser.add_argument("--len", dest="length", type=lambda v: int(v, 0), default=None,
                        help="save at most this many bytes (after --offset)")
    args = parser.parse_args()
    if args.output.exists():
        parser.error(f"output already exists: {args.output}")

    deadline = time.monotonic() + args.retry
    connection = None
    while connection is None:
        try:
            connection = socket.create_connection((args.host, args.port), timeout=5)
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.1)
    connection.settimeout(180)

    temporary = args.output.with_suffix(args.output.suffix + ".partial")
    if temporary.exists():
        temporary.unlink()
    digest = hashlib.sha256()
    total = 0
    position = 0
    with connection, temporary.open("xb") as output:
        while True:
            length = FRAME.unpack(receive_exact(connection, FRAME.size))[0]
            if length == 0:
                break
            if length > 0x10000:
                raise RuntimeError(f"invalid frame length {length:#x}")
            data = receive_exact(connection, length)
            position += length
            if position <= args.offset:
                continue
            if position - length < args.offset:
                data = data[args.offset - (position - length):]
            if args.length is not None:
                data = data[:max(0, args.length - total)]
            output.write(data)
            digest.update(data)
            total += len(data)
            if args.length is not None and total >= args.length:
                continue  # keep draining so the sender sees a clean end of stream
            if total > 0x80000000:
                raise RuntimeError("FCRAM stream exceeds 2 GiB limit")
    temporary.replace(args.output)
    print(json.dumps({
        "status": "COMPLETE",
        "path": str(args.output),
        "length": total,
        "sha256": digest.hexdigest(),
    }, sort_keys=True))


if __name__ == "__main__":
    main()
