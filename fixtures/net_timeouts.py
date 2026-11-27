#!/usr/bin/env python3
"""SO_RCVTIMEO / SO_SNDTIMEO on host sockets (v16.3): a blocking recv()/accept()/send()/connect() with a socket timeout must give up (man 7 socket), not block forever.
Same script on native Linux (the reference) and in the LKL guest.  Prints "ok"/"FAIL" lines and NET_TIMEOUTS_RESULT PASS|FAIL."""
import errno
import select
import signal
import socket
import struct
import sys
import time

fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail, flush=True)
    if not ok:
        fails += 1


def tv(seconds):
    whole = int(seconds)
    return struct.pack('ll', whole, int((seconds - whole) * 1e6))


def timed(call):
    start = time.monotonic()
    try:
        value = call()
        error = 0
    except OSError as e:
        value, error = None, e.errno
    return value, error, time.monotonic() - start


def tcp_pair():
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(8)
    client = socket.socket()
    client.connect(listener.getsockname())
    server, _ = listener.accept()
    return listener, client, server


def main():
    listener, client, server = tcp_pair()

    # 1. blocking TCP recv with nothing sent
    client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, tv(1.0))
    _, error, elapsed = timed(lambda: client.recv(10))
    check('tcp recv SO_RCVTIMEO=1s on an empty socket is EAGAIN after ~1 s', error == errno.EAGAIN and 0.9 <= elapsed < 2.5, f'errno={error} elapsed={elapsed:.2f}')

    # 2. data arrives before the timeout: the receive succeeds and the budget is not an error
    client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, tv(3.0))
    signal.signal(signal.SIGALRM, lambda *a: server.send(b'late'))
    signal.setitimer(signal.ITIMER_REAL, 0.4)
    value, error, elapsed = timed(lambda: client.recv(10))
    check('tcp recv returns data that arrives inside the timeout', value == b'late' and elapsed < 2.0, f'{value!r} errno={error} elapsed={elapsed:.2f}')

    # 3. a signal interrupts a timed recv with EINTR (no SA_RESTART in python's handler path: the handler raises nothing, so use an exception)
    class Tick(Exception):
        pass

    def raiser(*a):
        raise Tick()
    signal.signal(signal.SIGALRM, raiser)
    signal.setitimer(signal.ITIMER_REAL, 0.3)
    start = time.monotonic()
    try:
        client.recv(10)
        interrupted = False
    except Tick:
        interrupted = True
    except OSError:
        interrupted = False
    check('a signal ends a timed recv before the timeout', interrupted and time.monotonic() - start < 2.0, f'elapsed={time.monotonic() - start:.2f}')
    signal.setitimer(signal.ITIMER_REAL, 0)

    # 4. timeout 0 = no timeout: set it back and make sure a short wait for data still works (the default stays "forever")
    client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, tv(0))
    signal.signal(signal.SIGALRM, lambda *a: server.send(b'zero'))
    signal.setitimer(signal.ITIMER_REAL, 0.5)
    value, error, elapsed = timed(lambda: client.recv(10))
    check('SO_RCVTIMEO 0 means no timeout', value == b'zero', f'{value!r} errno={error} elapsed={elapsed:.2f}')
    signal.setitimer(signal.ITIMER_REAL, 0)
    signal.signal(signal.SIGALRM, signal.SIG_DFL)

    # 5. a peer FIN inside the timeout is EOF, not EAGAIN
    client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, tv(3.0))
    server.shutdown(socket.SHUT_WR)
    value, error, elapsed = timed(lambda: client.recv(10))
    check('FIN is EOF with a timeout armed', value == b'' and elapsed < 1.5, f'{value!r} errno={error} elapsed={elapsed:.2f}')
    client.close()
    server.close()

    # 6. blocking UDP recv
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind(('127.0.0.1', 0))
    udp.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, tv(1.0))
    _, error, elapsed = timed(lambda: udp.recvfrom(10))
    check('udp recvfrom SO_RCVTIMEO=1s is EAGAIN after ~1 s', error == errno.EAGAIN and 0.9 <= elapsed < 2.5, f'errno={error} elapsed={elapsed:.2f}')
    udp.close()

    # 7. blocking accept
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, tv(1.0))
    _, error, elapsed = timed(listener.accept)
    check('accept SO_RCVTIMEO=1s with no pending connection is EAGAIN after ~1 s', error == errno.EAGAIN and 0.9 <= elapsed < 2.5, f'errno={error} elapsed={elapsed:.2f}')
    listener.close()

    # 8. blocking send into a full window (the peer never reads)
    listener, client, server = tcp_pair()
    client.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    client.setblocking(False)
    filled = 0
    while True:
        try:
            filled += client.send(b'x' * 65536)
        except BlockingIOError:
            if select.select([], [client], [], 0.5)[1]:
                continue
            break
        except OSError:
            break
    client.setblocking(True)
    client.setsockopt(socket.SOL_SOCKET, socket.SO_SNDTIMEO, tv(1.0))
    sent, error, elapsed = timed(lambda: client.send(b'y' * 65536))
    check('tcp send SO_SNDTIMEO=1s into a full window gives up after ~1 s', 0.9 <= elapsed < 3.5 and (error == errno.EAGAIN or (sent is not None and sent < 65536)),
          f'sent={sent} errno={error} elapsed={elapsed:.2f} (window held {filled} bytes)')
    client.close()
    server.close()
    listener.close()

    print('NET_TIMEOUTS_RESULT ' + ('PASS' if not fails else 'FAIL') + f' fails={fails}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
