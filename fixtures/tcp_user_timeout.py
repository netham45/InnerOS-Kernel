#!/usr/bin/env python3
"""Run inside a booted Linux guest; test a stalled receiver, not a firewall."""
import errno
import socket
import struct
import time


def stalled_receiver(family, host, ms):
    with socket.socket(family) as listener, socket.socket(family) as client:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        listener.setsockopt(socket.IPPROTO_TCP, socket.TCP_USER_TIMEOUT, 120000)
        listener.bind((host, 0))
        listener.listen(1)
        client.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
        assert client.getsockopt(socket.IPPROTO_TCP, socket.TCP_USER_TIMEOUT) == 0
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_USER_TIMEOUT, ms)
        assert client.getsockopt(socket.IPPROTO_TCP, socket.TCP_USER_TIMEOUT) == ms
        client.connect(listener.getsockname())
        peer, _ = listener.accept()
        with peer:
            assert peer.getsockopt(socket.IPPROTO_TCP, socket.TCP_USER_TIMEOUT) == 120000
            time.sleep(ms / 1000 + 0.05)
            client.sendall(b"idle is not a stall")
            assert peer.recv(64) == b"idle is not a stall"

            # Stop reading and fill both the advertised window and send queue.
            client.setblocking(False)
            payload = b"x" * 8192
            start = time.monotonic()
            sent = 0
            while sent < 1 << 20:
                try:
                    sent += client.send(payload)
                except BlockingIOError:
                    break
            else:
                raise AssertionError("send queue never filled")
            assert sent > 0
            client.setblocking(True)
            # SO_RCVTIMEO bounds a true blocking recv, unlike socket.settimeout().
            client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, struct.pack("@ll", 8, 0))
            try:
                client.recv(1)
            except OSError as error:
                assert error.errno == errno.ETIMEDOUT, error
            else:
                raise AssertionError("TCP_USER_TIMEOUT did not surface on recv")
            elapsed = time.monotonic() - start
            assert ms / 1000 - 0.025 <= elapsed < 8, (ms, elapsed)
            assert client.getsockopt(socket.IPPROTO_TCP, socket.TCP_USER_TIMEOUT) == ms
            assert client.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) == 0
            print(f"TCP_USER_TIMEOUT {host} {ms}ms: ETIMEDOUT after {elapsed:.3f}s")


if __name__ == "__main__":
    stalled_receiver(socket.AF_INET, "127.0.0.1", 1000)
    stalled_receiver(socket.AF_INET6, "::1", 250)
