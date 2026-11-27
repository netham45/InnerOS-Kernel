#!/usr/bin/env python3
"""MSG_MORE / TCP_CORK / UDP_CORK semantics (v16.3 host sockets keep the held data guest-side): flush on the next plain send, uncork, shutdown and close (stream),
discard on close (datagram), the 200 ms stream timer, the buffer cap, ordering, getsockopt values.  Same script on native Linux (the reference) and in the LKL guest.
Prints "ok"/"FAIL" lines and NET_CORK_RESULT PASS|FAIL."""
import select
import socket
import sys
import time

fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail, flush=True)
    if not ok:
        fails += 1


def pair(kind):
    srv = socket.socket(socket.AF_INET, kind)
    srv.bind(('127.0.0.1', 0))
    if kind == socket.SOCK_STREAM:
        srv.listen(5)
    c = socket.socket(socket.AF_INET, kind)
    c.connect(srv.getsockname())
    peer = srv.accept()[0] if kind == socket.SOCK_STREAM else srv
    return c, peer


def got(sock, wait=0.3):
    """Everything readable within `wait` seconds (stream: concatenated; datagram: list of datagrams)."""
    out = []
    end = time.time() + wait
    while time.time() < end:
        r, _, _ = select.select([sock], [], [], max(0.0, end - time.time()))
        if not r:
            break
        try:
            out.append(sock.recv(1 << 17, socket.MSG_DONTWAIT))
        except BlockingIOError:
            continue
        if sock.type == socket.SOCK_STREAM and out[-1] == b'':
            break
    return out


def tcp_cases():
    c, p = pair(socket.SOCK_STREAM)
    c.send(b'a' * 16, socket.MSG_MORE)
    check('tcp MSG_MORE: held (nothing readable for 100 ms)', got(p, 0.1) == [])
    c.send(b'b')
    d = b''.join(got(p))
    check('tcp: the next plain send releases 17 bytes in order', d == b'a' * 16 + b'b', f'len={len(d)}')

    c, p = pair(socket.SOCK_STREAM)
    c.send(b'x' * 10, socket.MSG_MORE)
    t0 = time.time()
    r = select.select([p], [], [], 1.0)[0]
    dt = time.time() - t0
    check('tcp MSG_MORE: the 200 ms timer releases the data (150..600 ms)', bool(r) and 0.15 < dt < 0.6, f'after {dt:.3f}s')
    check('tcp: timer-flushed data intact', b''.join(got(p)) == b'x' * 10)

    c, p = pair(socket.SOCK_STREAM)
    c.setsockopt(socket.IPPROTO_TCP, socket.TCP_CORK, 1)
    check('tcp TCP_CORK getsockopt reads 1', c.getsockopt(socket.IPPROTO_TCP, socket.TCP_CORK) == 1)
    c.send(b'1' * 5)
    c.send(b'2' * 5)
    check('tcp TCP_CORK: sends held', got(p, 0.1) == [])
    c.setsockopt(socket.IPPROTO_TCP, socket.TCP_CORK, 0)
    check('tcp TCP_CORK getsockopt reads 0', c.getsockopt(socket.IPPROTO_TCP, socket.TCP_CORK) == 0)
    d = b''.join(got(p))
    check('tcp: uncork releases both sends together, in order', d == b'1' * 5 + b'2' * 5, f'got {d!r}')

    c, p = pair(socket.SOCK_STREAM)
    c.send(b'tail', socket.MSG_MORE)
    c.shutdown(socket.SHUT_WR)
    d = b''.join(got(p, 0.5))
    check('tcp: shutdown(SHUT_WR) flushes held data before the FIN', d == b'tail', f'got {d!r}')

    c, p = pair(socket.SOCK_STREAM)
    c.send(b'bye', socket.MSG_MORE)
    c.close()
    d = b''.join(got(p, 0.5))
    check('tcp: close() sends the held data', d == b'bye', f'got {d!r}')

    c, p = pair(socket.SOCK_STREAM)
    big = b'z' * 70000
    n = c.send(big, socket.MSG_MORE)
    time.sleep(0.1)
    data = b''.join(got(p, 0.3))
    check('tcp MSG_MORE beyond the cap: the data goes out without waiting', n > 0 and len(data) >= 1, f'sent {n}, received {len(data)}')

    c, p = pair(socket.SOCK_STREAM)
    c.send(b'A' * 8, socket.MSG_MORE)
    c.send(b'B' * 8, socket.MSG_MORE)
    c.send(b'C' * 8)
    d = b''.join(got(p))
    check('tcp: several MSG_MORE sends then a plain one arrive in order', d == b'A' * 8 + b'B' * 8 + b'C' * 8)
    c.send(b'k')
    check('tcp: nothing held after a flush (a later plain send is immediate)', b''.join(got(p, 0.1)) == b'k')

    c, p = pair(socket.SOCK_STREAM)
    c.send(b'q' * 16, socket.MSG_MORE)
    p.send(b'reply')
    check('tcp: held data does not block the reverse direction', b''.join(got(c, 0.3)) == b'reply')
    c.send(b'r')
    check('tcp: ... and the flush still works afterwards', b''.join(got(p)) == b'q' * 16 + b'r')


def udp_cases():
    c, p = pair(socket.SOCK_DGRAM)
    c.send(b'a' * 16, socket.MSG_MORE)
    check('udp MSG_MORE: held', got(p, 0.1) == [])
    c.send(b'b')
    d = got(p)
    check('udp: the next plain send emits ONE 17-byte datagram', d == [b'a' * 16 + b'b'], f'got {[len(x) for x in d]}')

    c, p = pair(socket.SOCK_DGRAM)
    c.setsockopt(socket.IPPROTO_UDP, 1, 1)
    check('udp UDP_CORK getsockopt reads 1', c.getsockopt(socket.IPPROTO_UDP, 1) == 1)
    c.send(b'1' * 4)
    c.send(b'2' * 4)
    check('udp UDP_CORK: held', got(p, 0.1) == [])
    c.setsockopt(socket.IPPROTO_UDP, 1, 0)
    d = got(p)
    check('udp: uncork emits one 8-byte datagram', d == [b'1' * 4 + b'2' * 4], f'got {[len(x) for x in d]}')
    check('udp UDP_CORK getsockopt reads 0', c.getsockopt(socket.IPPROTO_UDP, 1) == 0)

    c, p = pair(socket.SOCK_DGRAM)
    c.send(b'dropped', socket.MSG_MORE)
    c.close()
    check('udp: close() discards the held datagram', got(p, 0.3) == [])

    a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    a.bind(('127.0.0.1', 0))
    b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    b.sendto(b'p' * 16, socket.MSG_MORE, a.getsockname())
    check('udp sendto(MSG_MORE): held', got(a, 0.1) == [])
    b.sendto(b'q', 0, a.getsockname())
    d = got(a)
    check('udp: sendto after MSG_MORE emits one 17-byte datagram', d == [b'p' * 16 + b'q'], f'got {[len(x) for x in d]}')

    c, p = pair(socket.SOCK_DGRAM)
    try:
        c.send(b'x' * 40000, socket.MSG_MORE)
        c.send(b'y' * 40000, socket.MSG_MORE)
        r = 'accepted'
    except OSError as e:
        r = e.errno
    import errno
    check('udp: held datagram beyond 65507 bytes is EMSGSIZE', r == errno.EMSGSIZE, f'{r}')

    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        u.send(b'x', socket.MSG_MORE)
        r = 'accepted'
    except OSError as e:
        r = e.errno
    check('udp: MSG_MORE on an unconnected socket without a destination is EDESTADDRREQ', r == errno.EDESTADDRREQ, f'{r}')


def tail_under_backpressure():
    """Held MSG_MORE bytes must survive close()/shutdown(SHUT_WR) while the host's send buffer is full (sendfile(2) sends MSG_MORE until its last chunk: Go's net.TestSendfile lost the
    tail, 524168 of 567198 bytes arrived): fill the pipe non-blockingly, hold 30000 more bytes, close at once; a slow reader must receive every byte, then EOF."""
    for how in ('close', 'shutdown'):
        c, p = pair(socket.SOCK_STREAM)
        c.setblocking(False)
        total = 0
        chunk = b'f' * 65536
        while True:
            try:
                total += c.send(chunk)
            except BlockingIOError:
                break
        try:
            total += c.send(b't' * 30000, socket.MSG_MORE)
        except BlockingIOError:
            pass
        if how == 'close':
            c.close()
        else:
            c.shutdown(socket.SHUT_WR)
        time.sleep(0.5)
        received = 0
        p.settimeout(10)
        try:
            while True:
                b = p.recv(1 << 16)
                if not b:
                    break
                received += len(b)
        except socket.timeout:
            pass
        check(f'tcp: {how}() with held MSG_MORE bytes and a full send buffer delivers every byte, then EOF', received == total, f'sent {total} received {received}')


def main():
    tcp_cases()
    tail_under_backpressure()
    udp_cases()
    print('NET_CORK_RESULT', 'PASS' if not fails else 'FAIL', f'fails={fails}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
