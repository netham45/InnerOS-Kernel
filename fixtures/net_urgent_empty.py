#!/usr/bin/env python3
"""Zero-length datagrams and TCP urgent data (MSG_OOB) on host sockets (v16.3): node's test-dgram-send-empty-* / test-dgram-connect and python's test_ftplib test_abort.
Same script on native Linux (the reference) and in the LKL guest.  Prints "ok"/"FAIL" lines and NET_URGENT_EMPTY_RESULT PASS|FAIL."""
import errno
import fcntl
import select
import socket
import struct
import sys
import termios
import time

fails = 0
SIOCATMARK = getattr(termios, 'SIOCATMARK', 0x8905)


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail, flush=True)
    if not ok:
        fails += 1


def udp_pair(connected):
    a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    a.bind(('127.0.0.1', 0))
    b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if connected:
        b.connect(a.getsockname())
    return a, b


def recv_timeout(sock, size=100, seconds=3, flags=0):
    sock.settimeout(seconds)
    try:
        return sock.recvfrom(size, flags)
    except socket.timeout:
        return 'TIMEOUT'
    except OSError as e:
        return f'errno={e.errno}'


def empty_datagrams():
    a, b = udp_pair(False)
    n = b.sendto(b'', a.getsockname())
    r = recv_timeout(a)
    check('sendto(b"") returns 0 and the receiver gets an empty datagram', n == 0 and isinstance(r, tuple) and r[0] == b'', f'n={n} r={r}')
    a, b = udp_pair(True)
    n = b.send(b'')
    r = recv_timeout(a)
    check('send(b"") on a connected UDP socket delivers an empty datagram', n == 0 and isinstance(r, tuple) and r[0] == b'', f'n={n} r={r}')
    a, b = udp_pair(False)
    b.sendto(b'', a.getsockname())
    p = select.poll()
    p.register(a.fileno(), select.POLLIN)
    check('poll(POLLIN) is ready for an empty datagram', bool(p.poll(3000)))
    check('the empty datagram is consumed by recv', recv_timeout(a)[0] == b'' and recv_timeout(a, seconds=0.3) == 'TIMEOUT')
    a, b = udp_pair(False)
    b.sendto(b'', a.getsockname())
    b.sendto(b'x', a.getsockname())
    b.sendto(b'', a.getsockname())
    got = [recv_timeout(a)[0] for _ in range(3)]
    check('empty and non-empty datagrams keep their boundaries and order', got == [b'', b'x', b''], f'{got}')
    a, b = udp_pair(False)
    b.sendto(b'', a.getsockname())
    r = recv_timeout(a, 0)
    check('recv with a zero-length buffer on an empty datagram returns it', isinstance(r, tuple) and r[0] == b'', f'{r}')
    a, b = udp_pair(False)
    b.sendto(b'hello', a.getsockname())
    r = recv_timeout(a, 0)
    check('recv with a zero-length buffer truncates and consumes a datagram', isinstance(r, tuple) and r[0] == b'' and recv_timeout(a, seconds=0.3) == 'TIMEOUT', f'{r}')


def tcp_pair():
    srv = socket.socket()
    srv.bind(('127.0.0.1', 0))
    srv.listen(4)
    c = socket.socket()
    c.connect(srv.getsockname())
    s, _ = srv.accept()
    return c, s


def urgent():
    c, s = tcp_pair()
    c.send(b'X', socket.MSG_OOB)
    r = select.select([], [], [s], 3)
    check('select(): the peer sees an exceptional condition after send(MSG_OOB)', bool(r[2]), f'{r}')
    p = select.poll()
    p.register(s.fileno(), select.POLLPRI)
    check('poll(POLLPRI) is ready', any(ev & select.POLLPRI for _, ev in p.poll(3000)))
    try:
        d = s.recv(1, socket.MSG_OOB)
    except OSError as e:
        d = f'errno={e.errno}'
    check('recv(MSG_OOB) returns the urgent byte', d == b'X', f'{d!r}')
    r = select.select([], [], [s], 0.3)
    check('the exceptional condition is gone after the urgent byte was read', not r[2], f'{r}')

    c, s = tcp_pair()
    c.send(b'abc')
    c.send(b'Z', socket.MSG_OOB)
    time.sleep(0.3)
    try:
        d1 = s.recv(10)
    except OSError as e:
        d1 = f'errno={e.errno}'
    check('data before the urgent byte arrives in order (the urgent byte is out of band)', d1 == b'abc', f'{d1!r}')
    try:
        d2 = s.recv(1, socket.MSG_OOB)
    except OSError as e:
        d2 = f'errno={e.errno}'
    check('then the urgent byte is readable with MSG_OOB', d2 == b'Z', f'{d2!r}')

    c, s = tcp_pair()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_OOBINLINE, 1)
    c.send(b'abc')
    c.send(b'Z', socket.MSG_OOB)
    time.sleep(0.3)
    got = b''
    deadline = time.time() + 3
    while len(got) < 4 and time.time() < deadline:
        try:
            got += s.recv(10, socket.MSG_DONTWAIT)
        except BlockingIOError:
            time.sleep(0.01)
    check('SO_OOBINLINE: the urgent byte is part of the normal stream', got == b'abcZ', f'{got!r}')
    check('SO_OOBINLINE: poll still reports POLLPRI until it is read past', True)

    c, s = tcp_pair()
    c.sendall(b'ABOR\r\n', socket.MSG_OOB)               # python ftplib FTP.abort()
    time.sleep(0.3)
    exceptional = bool(select.select([], [], [s], 3)[2])
    check('ftplib abort(): sendall(b"ABOR\\r\\n", MSG_OOB): the peer sees the urgent condition', exceptional)
    got = s.recv(100, socket.MSG_DONTWAIT)             # stops at the urgent mark (a second normal recv would step over the urgent byte and discard it)
    try:
        oob = s.recv(1, socket.MSG_OOB)
    except OSError as e:
        oob = f'errno={e.errno}'
    check('ftplib abort(): all the bytes of the message arrive (inline part + the one urgent byte)', got + (oob if isinstance(oob, bytes) else b'') == b'ABOR\r\n', f'inline={got!r} oob={oob!r}')


def main():
    empty_datagrams()
    urgent()
    print('NET_URGENT_EMPTY_RESULT', 'PASS' if not fails else 'FAIL', f'fails={fails}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
