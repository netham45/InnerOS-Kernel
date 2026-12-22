#!/usr/bin/env python3
"""Linux stream send / MSG_WAITALL semantics with a tiny send buffer and a slow reader, over TCP loopback.

Run it inside the guest (its sockets are hosted by the core); any Linux host is the reference. socket.send() is exactly one sendmsg(2).
Exit status 0: every case behaved like Linux.
"""
import errno
import random
import signal
import socket
import struct
import sys
import threading
import time

SIZE = 4 << 20
failures = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + (f"  [{detail}]" if detail else ""), flush=True)
    if not ok:
        failures.append(name)


def pattern(n):
    return bytes((i * 7 + (i >> 8) + (i >> 16)) & 255 for i in range(4096)) * (n // 4096)


def pair(small=True):
    srv = socket.socket()
    if small:
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
    srv.bind(("127.0.0.1", 0))
    srv.listen(1)
    a = socket.socket()
    if small:
        a.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
    a.connect(srv.getsockname())
    b, _ = srv.accept()
    srv.close()
    return a, b


class Reader(threading.Thread):
    """Reads slowly until `want` bytes or EOF."""

    def __init__(self, sock, want, chunk=65536, pause=0.002, delay=0.1):
        super().__init__(daemon=True)
        self.sock, self.want, self.chunk, self.pause, self.delay, self.data = sock, want, chunk, pause, delay, bytearray()
        self.start()

    def run(self):
        time.sleep(self.delay)
        while len(self.data) < self.want:
            got = self.sock.recv(min(self.chunk, self.want - len(self.data)))
            if not got:
                break
            self.data += got
            time.sleep(self.pause)


def blocking_sends():
    for size in (131120, SIZE, 8 << 20):
        data = pattern(size - size % 4096)
        a, b = pair()
        r = Reader(b, len(data))
        n = a.send(data)
        r.join(120)
        check(f"blocking send of {len(data)} returns everything", n == len(data), f"sent {n}")
        check(f"blocking send of {len(data)} data intact", bytes(r.data) == data[:len(r.data)] and len(r.data) == n, f"read {len(r.data)}")
        a.close()
        b.close()
    data = pattern(1 << 20)
    a, b = pair()
    r = Reader(b, len(data))
    parts = [data[:48], data[48:70000], data[70000:]]
    n = a.sendmsg(parts)
    r.join(60)
    check("blocking sendmsg with three iovecs", n == len(data) and bytes(r.data) == data, f"sent {n} read {len(r.data)}")
    a.close()
    b.close()


def nonblocking_sends():
    data = pattern(SIZE)
    for name, flags, blocking in (("O_NONBLOCK", 0, False), ("MSG_DONTWAIT", socket.MSG_DONTWAIT, True)):
        a, b = pair()
        a.setblocking(blocking)
        total = a.send(data, flags)
        check(f"{name} returns a partial count", 0 < total < len(data), f"sent {total}")
        err = None
        for _ in range(10000):
            try:
                total += a.send(data, flags)
            except OSError as e:
                err = e.errno
                break
        check(f"{name} then EAGAIN", err == errno.EAGAIN, f"errno {err} after {total}")
        a.close()
        b.close()


def datagrams():
    a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    b.bind(("127.0.0.1", 0))
    n = a.sendto(b"x" * 8000, b.getsockname())
    b.settimeout(5)
    check("datagram goes whole", n == 8000 and len(b.recv(65536)) == 8000, f"sent {n}")
    try:
        a.sendto(b"x" * 70000, b.getsockname())
        err = None
    except OSError as e:
        err = e.errno
    check("oversized datagram is EMSGSIZE", err == errno.EMSGSIZE, f"errno {err}")
    a.close()
    b.close()


def send_timeout():
    data = pattern(SIZE)
    a, b = pair()
    a.setsockopt(socket.SOL_SOCKET, socket.SO_SNDTIMEO, struct.pack("ll", 1, 0))
    t0 = time.monotonic()
    n = a.send(data)
    dt = time.monotonic() - t0
    check("SO_SNDTIMEO returns the partial count", 0 < n < len(data) and 0.8 < dt < 5, f"sent {n} in {dt:.2f}s")
    err = None
    for _ in range(50):
        try:
            a.send(data)
        except OSError as e:
            err = e.errno
            break
    check("SO_SNDTIMEO with no progress is EAGAIN", err == errno.EAGAIN, f"errno {err}")
    a.close()
    b.close()


class Alarm(Exception):
    pass


def signals():
    data = pattern(SIZE)
    a, b = pair()
    hits = []
    signal.signal(signal.SIGALRM, lambda *_: hits.append(1))
    signal.setitimer(signal.ITIMER_REAL, 0.5)
    n = a.send(data)
    check("signal during a blocked send returns the partial count", 0 < n < len(data) and hits == [1], f"sent {n}")
    while True:     # fill what is left
        try:
            a.send(data, socket.MSG_DONTWAIT)
        except BlockingIOError:
            break

    def raise_alarm(*_):
        raise Alarm()

    signal.signal(signal.SIGALRM, raise_alarm)
    signal.setitimer(signal.ITIMER_REAL, 0.5)
    got = None
    try:
        got = a.send(data)
        time.sleep(0.1)
        got = a.send(data)
    except Alarm:
        got = "EINTR"
    check("signal with nothing sent interrupts the send", got == "EINTR", f"got {got}")
    signal.setitimer(signal.ITIMER_REAL, 0)
    signal.signal(signal.SIGALRM, signal.SIG_DFL)
    a.close()
    b.close()


def peer_close():
    data = pattern(SIZE)
    a, b = pair()

    def reset():
        time.sleep(0.2)
        b.recv(8192)
        b.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        b.close()

    t = threading.Thread(target=reset, daemon=True)
    t.start()
    try:
        n = a.send(data)
    except OSError as e:
        n = -e.errno
    check("reset during a blocked send returns the partial count", 0 < n < len(data), f"sent {n}")
    errs = []
    for _ in range(2):
        try:
            a.send(data)
            errs.append(0)
        except OSError as e:
            errs.append(e.errno)
    check("then the reset, then EPIPE", errs == [errno.ECONNRESET, errno.EPIPE], f"errnos {errs}")
    a.close()

    a, b = pair()

    def shut():
        time.sleep(0.5)
        a.shutdown(socket.SHUT_WR)

    threading.Thread(target=shut, daemon=True).start()
    try:
        n = a.send(data)
    except OSError as e:
        n = -e.errno
    check("shutdown during a blocked send wakes it with the partial count", 0 < n < len(data), f"sent {n}")
    a.close()
    b.close()


def writer(sock, data, step, pause, close=False):
    def run():
        for off in range(0, len(data), step):
            sock.sendall(data[off:off + step])
            time.sleep(pause)
        if close:
            sock.shutdown(socket.SHUT_WR)

    t = threading.Thread(target=run, daemon=True)
    t.start()
    return t


def waitall_pieces():
    """MSG_WAITALL fed in random pieces, into one and several buffers: every round leaves a partly consumed iovec."""
    rng = random.Random(1)
    for round_ in range(40):
        size = rng.choice((5000, 70000, 131072, 400000))
        data = bytes(rng.getrandbits(8) for _ in range(251)) * (size // 251 + 1)
        data = data[:size]
        a, b = pair(small=False)

        def feed(a=a, data=data):
            off = 0
            while off < len(data):
                n = rng.randrange(1, 9000)
                a.sendall(data[off:off + n])
                off += n
                time.sleep(0.001)

        t = threading.Thread(target=feed, daemon=True)
        t.start()
        if round_ % 2:
            cuts = sorted(rng.sample(range(1, size), 3))
            bufs = [bytearray(e - s) for s, e in zip([0] + cuts, cuts + [size])]
            n = b.recvmsg_into(bufs, 0, socket.MSG_WAITALL)[0]
            got = b"".join(bufs)
        else:
            buf = bytearray(size)
            n = b.recv_into(buf, size, socket.MSG_WAITALL)
            got = bytes(buf)
        t.join(60)
        a.close()
        b.close()
        if n != size or got != data:
            bad = next((i for i in range(size) if got[i] != data[i]), None)
            check(f"MSG_WAITALL in pieces, round {round_} size {size}", False, f"got {n}, first wrong byte {bad}")
            return
    check("MSG_WAITALL in random pieces, one and four buffers, 40 rounds", True)


def waitall():
    for size in (131072, SIZE, 8 << 20):
        data = pattern(size)
        a, b = pair(small=False)
        writer(a, data, 50000, 0.001)
        buf = bytearray(size)
        n = b.recv_into(buf, size, socket.MSG_WAITALL)
        check(f"MSG_WAITALL of {size} fills the buffer", n == size and bytes(buf) == data, f"got {n}")
        a.close()
        b.close()
    data = pattern(1 << 20)
    a, b = pair(small=False)
    writer(a, data, 50000, 0.001, close=True)
    buf = bytearray(SIZE)
    n = b.recv_into(buf, SIZE, socket.MSG_WAITALL)
    check("MSG_WAITALL returns what arrived before EOF", n == len(data) and buf[:n] == data, f"got {n}")
    check("then EOF", b.recv(16) == b"")
    a.close()
    b.close()
    a, b = pair(small=False)
    b.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, struct.pack("ll", 1, 0))
    a.sendall(b"y" * 100000)
    n = len(b.recv(SIZE, socket.MSG_WAITALL))
    check("MSG_WAITALL with SO_RCVTIMEO returns the partial count", n == 100000, f"got {n}")
    a.close()
    b.close()


def main():
    signal.signal(signal.SIGPIPE, signal.SIG_IGN)
    cases = (waitall_pieces, blocking_sends, nonblocking_sends, datagrams, send_timeout, signals, peer_close, waitall)
    for case in [c for c in cases if not sys.argv[1:] or c.__name__ in sys.argv[1:]]:
        try:
            case()
        except Exception as e:      # a case that dies is a failure, the others still run
            check(case.__name__, False, repr(e))
    print(f"{len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
