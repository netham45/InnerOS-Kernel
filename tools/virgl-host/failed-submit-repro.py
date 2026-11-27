#!/usr/bin/env python3
"""Exercise failed virgl SUBMIT_CMD2 with an explicit fence on a live vtest server."""
import argparse
import array
import os
import select
import socket
import struct


def recv_exact(sock, count):
    data = bytearray()
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise RuntimeError(f"vtest EOF after {len(data)}/{count} bytes")
        data.extend(chunk)
    return bytes(data)


def send(sock, opcode, *words, data=b""):
    payload = data or struct.pack(f"<{len(words)}I", *words)
    sock.sendall(struct.pack("<II", len(payload) if data else len(words), opcode) + payload)


def response(sock, opcode):
    count, found = struct.unpack("<II", recv_exact(sock, 8))
    if found != opcode or count > 1 << 20:
        raise RuntimeError(f"response opcode={found}, words={count}, wanted={opcode}")
    return recv_exact(sock, count * 4)

def recv_fd(sock):
    marker, ancillary, _, _ = sock.recvmsg(1, socket.CMSG_SPACE(struct.calcsize("i")))
    if marker != b"\0":
        raise RuntimeError("SYNC_WAIT did not send descriptor marker")
    fds = array.array("i")
    for level, kind, payload in ancillary:
        if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
            fds.frombytes(payload[:struct.calcsize("i")])
    if len(fds) != 1:
        raise RuntimeError(f"SYNC_WAIT sent {len(fds)} descriptors")
    return fds[0]


def connect(path, name, capset):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(10)
    sock.connect(path)
    send(sock, 8, data=name.encode("utf-8") + b"\0")
    send(sock, 11, 4)
    (version,) = struct.unpack("<I", response(sock, 11))
    if version != 4:
        raise RuntimeError(f"protocol={version}, expected=4")
    send(sock, 17, capset)
    return sock

def main(path, expected):
    with connect(path, "failed-submit-fence-probe", 2) as sock:
        sock.settimeout(3)
        send(sock, 19, 0, 0)
        (sync_id,) = struct.unpack("<I", response(sock, 19))
        # VIRGL_CCMD_CLEAR has opcode 7 but requires eight payload words.
        # This two-word command fails in vrend with positive EINVAL (22).
        bad_stream = (0x00010007, 0)
        tail = (sync_id, 1, 0)
        send(sock, 24, 1, 1, 9, len(bad_stream), 9 + len(bad_stream),
             1, 0, 0, 0, *bad_stream, *tail)
        send(sock, 23, 0, 5000, sync_id, 1, 0)
        try:
            response(sock, 23)
        except RuntimeError as exc:
            if "EOF" not in str(exc):
                raise
            actual = "closed"
        else:
            fd = recv_fd(sock)
            try:
                ready = bool(select.select([fd], [], [], 0.5)[0])
                if ready:
                    raise RuntimeError("failed virgl submit incorrectly signaled its fence")
            finally:
                os.close(fd)
            actual = "open-unsignaled"
    print(f"RESULT actual={actual} expected={expected} sync_id={sync_id}")
    if actual != expected:
        raise RuntimeError(f"vtest failed-submit handling: {actual} != {expected}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", default="/var/run/lkl-desktop/gpu-0")
    parser.add_argument("--expect", choices=("closed", "open-unsignaled"), required=True)
    args = parser.parse_args()
    main(args.socket, args.expect)
