#!/usr/bin/env python3
"""Linux argument-validation / flag semantics of the INET socket calls, the cases LTP's accept01 bind01 connect01 getsockopt01 send01 sendto01 sendmsg01 send02
epoll_wait05 check (v16.3 host sockets).  Raw libc calls so bad lengths / pointers / families reach the kernel unchanged.  The same script runs on native Linux
(the reference) and in the LKL guest; every check prints "ok"/"FAIL" and the run ends with NET_VALIDATION_RESULT PASS|FAIL."""
import ctypes
import errno
import os
import mmap
import select
import signal
import socket
import struct
import sys
import time

libc = ctypes.CDLL(None, use_errno=True)
fails = 0
signal.signal(signal.SIGPIPE, signal.SIG_IGN)


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail, flush=True)
    if not ok:
        fails += 1


def call(fn, *args):
    """(retval, errno) of a libc call."""
    ctypes.set_errno(0)
    r = fn(*args)
    return r, ctypes.get_errno()


def expect(name, result, want):
    r, e = result
    if want == 0:
        check(name, r >= 0, f'ret={r} errno={e}')
    else:
        check(name, r == -1 and e == want, f'ret={r} errno={e} want {errno.errorcode.get(want, want)}')


def sockaddr_in(port=0, addr='0.0.0.0', family=socket.AF_INET):
    return ctypes.create_string_buffer(struct.pack('=HH4s8x', family, socket.htons(port), socket.inet_aton(addr)), 16)


def listener(bind_addr='0.0.0.0'):
    s = socket.socket()
    s.bind((bind_addr, 0))
    s.listen(10)
    return s


def unused_port():
    s = socket.socket()
    s.bind(('0.0.0.0', 0))
    p = s.getsockname()[1]
    s.close()
    return p


def bind_cases():
    s = socket.socket()
    dev_null = os.open('/dev/null', os.O_WRONLY)
    expect('bind: salen 3 is EINVAL', call(libc.bind, s.fileno(), sockaddr_in(unused_port()), 3), errno.EINVAL)
    expect('bind: /dev/null is ENOTSOCK', call(libc.bind, dev_null, sockaddr_in(unused_port()), 16), errno.ENOTSOCK)
    expect('bind: bad fd is EBADF', call(libc.bind, 400, sockaddr_in(unused_port()), 16), errno.EBADF)
    sun = ctypes.create_string_buffer(struct.pack('=H108s', socket.AF_UNIX, b'.'), 110)
    expect('bind: AF_UNIX address on an inet socket is EAFNOSUPPORT', call(libc.bind, s.fileno(), sun, 110), errno.EAFNOSUPPORT)
    expect('bind: non-local 10.255.254.253 is EADDRNOTAVAIL', call(libc.bind, s.fileno(), sockaddr_in(0, '10.255.254.253'), 16), errno.EADDRNOTAVAIL)
    expect('bind: INADDR_ANY port 0 succeeds', call(libc.bind, s.fileno(), sockaddr_in(0), 16), 0)
    s2 = socket.socket()
    expect('bind: 127.0.0.1 succeeds', call(libc.bind, s2.fileno(), sockaddr_in(0, '127.0.0.1'), 16), 0)
    s3 = socket.socket()
    expect('bind: 127.5.6.7 (all of 127/8 is local) succeeds', call(libc.bind, s3.fileno(), sockaddr_in(0, '127.5.6.7'), 16), 0)
    s4 = socket.socket()
    expect('bind: 255.255.255.255 (broadcast) succeeds', call(libc.bind, s4.fileno(), sockaddr_in(0, '255.255.255.255'), 16), 0)
    s5 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    expect('bind(udp): 224.0.0.1 (multicast) succeeds', call(libc.bind, s5.fileno(), sockaddr_in(0, '224.0.0.1'), 16), 0)
    s6 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    expect('bind(udp): non-local 10.255.254.253 is EADDRNOTAVAIL', call(libc.bind, s6.fileno(), sockaddr_in(0, '10.255.254.253'), 16), errno.EADDRNOTAVAIL)
    s7 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    expect('bind(udp): salen 3 is EINVAL', call(libc.bind, s7.fileno(), sockaddr_in(0), 3), errno.EINVAL)
    s8 = socket.socket()
    # family 47 with a nonzero address: Linux inet_bind: only AF_UNSPEC+INADDR_ANY is accepted besides AF_INET
    expect('bind: family 47 is EAFNOSUPPORT', call(libc.bind, s8.fileno(), sockaddr_in(0, '0.0.0.0', 47), 16), errno.EAFNOSUPPORT)
    try:
        s9 = socket.socket(socket.AF_INET6)
        expect('bind6: salen 3 is EINVAL', call(libc.bind, s9.fileno(), ctypes.create_string_buffer(28), 3), errno.EINVAL)
        buf = ctypes.create_string_buffer(struct.pack('=HHI16sI', socket.AF_INET6, 0, 0, socket.inet_pton(socket.AF_INET6, '2001:db8::dead'), 0), 28)
        expect('bind6: non-local 2001:db8::dead is EADDRNOTAVAIL', call(libc.bind, s9.fileno(), buf, 28), errno.EADDRNOTAVAIL)
        s10 = socket.socket(socket.AF_INET6)
        expect('bind6: :: succeeds', call(libc.bind, s10.fileno(), ctypes.create_string_buffer(struct.pack('=HHI16sI', socket.AF_INET6, 0, 0, b'\0' * 16, 0), 28), 28), 0)
    except OSError:
        print('note: no IPv6; bind6 cases skipped')


def connect_cases():
    srv = listener()
    sa = sockaddr_in(srv.getsockname()[1], '127.0.0.1')
    s = socket.socket()
    expect('connect: bad fd is EBADF', call(libc.connect, 400, sa, 16), errno.EBADF)
    expect('connect: NULL address is EFAULT', call(libc.connect, s.fileno(), None, 16), errno.EFAULT)
    expect('connect: salen 3 is EINVAL', call(libc.connect, s.fileno(), sa, 3), errno.EINVAL)
    expect('connect: /dev/null is ENOTSOCK', call(libc.connect, os.open('/dev/null', os.O_WRONLY), sa, 16), errno.ENOTSOCK)
    expect('connect: family 47 is EAFNOSUPPORT', call(libc.connect, s.fileno(), sockaddr_in(1, '10.255.254.253', 47), 16), errno.EAFNOSUPPORT)
    expect('connect: nothing listening is ECONNREFUSED', call(libc.connect, s.fileno(), sockaddr_in(unused_port(), '127.0.0.1'), 16), errno.ECONNREFUSED)
    c = socket.socket()
    c.connect(srv.getsockname())
    expect('connect: already connected is EISCONN', call(libc.connect, c.fileno(), sa, 16), errno.EISCONN)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    expect('connect(udp): salen 3 is EINVAL', call(libc.connect, u.fileno(), sa, 3), errno.EINVAL)
    expect('connect(udp): family 47 is EAFNOSUPPORT', call(libc.connect, u.fileno(), sockaddr_in(1, '127.0.0.1', 47), 16), errno.EAFNOSUPPORT)
    expect('connect(udp): valid succeeds', call(libc.connect, u.fileno(), sa, 16), 0)


def accept_cases():
    t = socket.socket()
    t.bind(('0.0.0.0', 0))
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.bind(('0.0.0.0', 0))
    out = sockaddr_in()
    for name, fd, ptr, ln, want in (
            ('bad fd', 400, out, 16, errno.EBADF),
            ('unbound-to-listen TCP (no queued connections)', t.fileno(), out, 16, errno.EINVAL),
            ('UDP', u.fileno(), out, 16, errno.EOPNOTSUPP)):
        n = ctypes.c_uint(ln)
        expect(f'accept: {name} is {errno.errorcode[want]}', call(libc.accept, fd, ptr, ctypes.byref(n)), want)
    n = ctypes.c_uint(1)
    expect('accept: salen 1 on a non-listening TCP socket is EINVAL', call(libc.accept, t.fileno(), out, ctypes.byref(n)), errno.EINVAL)
    expect('accept: /dev/null is ENOTSOCK', call(libc.accept, os.open('/dev/null', os.O_WRONLY), out, ctypes.byref(ctypes.c_uint(16))), errno.ENOTSOCK)


def getsockopt_cases():
    s = socket.socket()
    s.bind(('0.0.0.0', 0))
    val = ctypes.c_int(0)
    ln = ctypes.c_uint(4)
    g = lambda fd, level, name, v, l: call(libc.getsockopt, fd, level, name, v, l)
    expect('getsockopt: bad fd is EBADF', g(400, socket.SOL_SOCKET, socket.SO_OOBINLINE, ctypes.byref(val), ctypes.byref(ln)), errno.EBADF)
    expect('getsockopt: /dev/null is ENOTSOCK', g(os.open('/dev/null', os.O_WRONLY), socket.SOL_SOCKET, socket.SO_OOBINLINE, ctypes.byref(val), ctypes.byref(ln)), errno.ENOTSOCK)
    expect('getsockopt: NULL optval is EFAULT', g(s.fileno(), socket.SOL_SOCKET, socket.SO_OOBINLINE, None, ctypes.byref(ln)), errno.EFAULT)
    expect('getsockopt: NULL optlen is EFAULT', g(s.fileno(), socket.SOL_SOCKET, socket.SO_OOBINLINE, ctypes.byref(val), None), errno.EFAULT)
    expect('getsockopt: level 500 is EOPNOTSUPP', g(s.fileno(), 500, socket.SO_OOBINLINE, ctypes.byref(val), ctypes.byref(ln)), errno.EOPNOTSUPP)
    expect('getsockopt: SOL_UDP on a TCP socket is EOPNOTSUPP', g(s.fileno(), socket.IPPROTO_UDP, socket.SO_OOBINLINE, ctypes.byref(val), ctypes.byref(ln)), errno.EOPNOTSUPP)
    expect('getsockopt: IP level option -1 is ENOPROTOOPT', g(s.fileno(), socket.IPPROTO_IP, -1, ctypes.byref(val), ctypes.byref(ln)), errno.ENOPROTOOPT)
    expect('getsockopt: TCP level option -1 is ENOPROTOOPT', g(s.fileno(), socket.IPPROTO_TCP, -1, ctypes.byref(val), ctypes.byref(ln)), errno.ENOPROTOOPT)
    bad = ctypes.c_uint(0xffffffff)
    expect('getsockopt: optlen -1 is EINVAL', g(s.fileno(), socket.SOL_SOCKET, socket.SO_OOBINLINE, ctypes.byref(val), ctypes.byref(bad)), errno.EINVAL)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    expect('getsockopt: SOL_TCP on a UDP socket is EOPNOTSUPP', g(u.fileno(), socket.IPPROTO_TCP, socket.TCP_NODELAY, ctypes.byref(val), ctypes.byref(ln)), errno.EOPNOTSUPP)
    expect('getsockopt: SOL_UDP on a UDP socket works', g(u.fileno(), socket.IPPROTO_UDP, 1, ctypes.byref(val), ctypes.byref(ln)), 0)


def connected_pair(kind):
    srv = socket.socket(socket.AF_INET, kind)
    srv.bind(('127.0.0.1', 0))
    if kind == socket.SOCK_STREAM:
        srv.listen(5)
    c = socket.socket(socket.AF_INET, kind)
    c.connect(srv.getsockname())
    peer = srv.accept()[0] if kind == socket.SOCK_STREAM else srv
    return srv, c, peer


def send_cases():
    snd = lambda fd, buf, n, flags: call(libc.send, fd, buf, n, flags)
    data = ctypes.create_string_buffer(b'x' * 1024, 1024)
    _, c, _p = connected_pair(socket.SOCK_STREAM)
    expect('send: bad fd is EBADF', snd(400, data, 10, 0), errno.EBADF)
    expect('send: /dev/null is ENOTSOCK', snd(os.open('/dev/null', os.O_WRONLY), data, 10, 0), errno.ENOTSOCK)
    expect('send: bad buffer is EFAULT', snd(c.fileno(), ctypes.c_void_p(-1), 10, 0), errno.EFAULT)
    _, u, _up = connected_pair(socket.SOCK_DGRAM)
    expect('send(udp): 70000 bytes is EMSGSIZE', snd(u.fileno(), ctypes.create_string_buffer(70000), 70000, 0), errno.EMSGSIZE)
    expect('send(udp): MSG_OOB is EOPNOTSUPP', snd(u.fileno(), data, 10, socket.MSG_OOB), errno.EOPNOTSUPP)
    _, c2, _p2 = connected_pair(socket.SOCK_STREAM)
    c2.shutdown(socket.SHUT_WR)
    expect('send: after shutdown(SHUT_WR) is EPIPE', snd(c2.fileno(), data, 10, 0), errno.EPIPE)
    t = socket.socket()
    expect('send: unconnected TCP is EPIPE', snd(t.fileno(), data, 10, 0), errno.EPIPE)
    sa = sockaddr_in(1, '127.0.0.1')
    r = call(libc.sendto, t.fileno(), data, 10, 0, sa, 16)
    expect('sendto: unconnected TCP with a destination is EPIPE', r, errno.EPIPE)
    srv, c3, _p3 = connected_pair(socket.SOCK_STREAM)
    bad = sockaddr_in(1, '127.0.0.1', 47)
    # Vendor kernels backport connected-TCP sendto address validation
    # independently of release numbers.  Both success (ignored destination)
    # and the exact address/length errors are valid Linux behaviours.
    bogus = call(libc.sendto, c3.fileno(), data, 10, 0, bad, 16)
    short = call(libc.sendto, c3.fileno(), data, 10, 0, sa, 3)
    check('sendto: connected TCP bogus destination',
          bogus[0] >= 0 or bogus == (-1, errno.EAFNOSUPPORT),
          f'ret={bogus[0]} errno={bogus[1]}')
    check('sendto: connected TCP short destination length',
          short[0] >= 0 or short == (-1, errno.EINVAL),
          f'ret={short[0]} errno={short[1]}')
    ua = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ua.bind(('127.0.0.1', 0))
    ub = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ub.connect(ua.getsockname())
    to = sockaddr_in(ua.getsockname()[1], '127.0.0.1')
    expect('sendto(udp): connected socket with an explicit destination works', call(libc.sendto, ub.fileno(), data, 10, 0, to, 16), 0)
    expect('sendto(udp): connected socket, MSG_OOB is EOPNOTSUPP', call(libc.sendto, ub.fileno(), data, 10, socket.MSG_OOB, to, 16), errno.EOPNOTSUPP)
    expect('sendto(udp): salen -1 is EINVAL', call(libc.sendto, ub.fileno(), data, 10, 0, to, 0xffffffff), errno.EINVAL)
    un = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    expect('sendto(udp): unconnected, family 47 is EAFNOSUPPORT', call(libc.sendto, un.fileno(), data, 10, 0, sockaddr_in(1, '127.0.0.1', 47), 16), errno.EAFNOSUPPORT)
    expect('sendto(udp): unconnected, salen 3 is EINVAL', call(libc.sendto, un.fileno(), data, 10, 0, to, 3), errno.EINVAL)


def pinned_pages_cases():
    """Three bytes in three disjoint pages need three pin slots, not two."""
    srv, sender, receiver = connected_pair(socket.SOCK_DGRAM)
    source = [mmap.mmap(-1, mmap.PAGESIZE) for _ in range(3)]
    target = [mmap.mmap(-1, mmap.PAGESIZE) for _ in range(3)]
    try:
        receiver.settimeout(2)
        for i, page in enumerate(source):
            page[0] = ord('A') + i
        sent = sender.sendmsg([memoryview(page)[:1] for page in source])
        check('pages: three one-byte sends across distinct pages', sent == 3, f'sent={sent}')
        received, _, _, _ = receiver.recvmsg_into([memoryview(page)[:1] for page in target])
        check('pages: three one-byte receives across distinct pages',
              received == 3 and bytes(page[0] for page in target) == b'ABC',
              f'received={received} bytes={bytes(page[0] for page in target)!r}')
    finally:
        sender.close()
        srv.close()
        for page in source + target:
            page.close()

def native_segment_limit_cases():
    """1024 legal guest iovecs straddle pages and become 2048 native segments."""
    count, page = 1024, mmap.PAGESIZE
    span, total = page * 2, count * 2
    source = mmap.mmap(-1, count * span)
    target = mmap.mmap(-1, count * span)
    sendv = [memoryview(source)[i * span + page - 1:i * span + page + 1]
             for i in range(count)]
    recvv = [memoryview(target)[i * span + page - 1:i * span + page + 1]
             for i in range(count)]

    def remaining(views, used):
        index, offset = divmod(used, 2)
        return [views[index][offset:]] + views[index + 1:]

    try:
        for i, view in enumerate(sendv):
            view[:] = bytes((i & 255, (i + 1) & 255))
        for kind, label in ((socket.SOCK_STREAM, 'stream'),
                            (socket.SOCK_DGRAM, 'datagram')):
            for view in recvv:
                view[:] = b'\0\0'
            srv, sender, receiver = connected_pair(kind)
            try:
                sender.settimeout(2)
                receiver.settimeout(2)
                sent = 0
                if kind == socket.SOCK_STREAM:
                    while sent < total:
                        n = sender.sendmsg(remaining(sendv, sent))
                        if not n:
                            break
                        sent += n
                else:
                    sent = sender.sendmsg(sendv)
                check(f'segments: {label} 1024 straddled iovecs send',
                      sent == total, f'sent={sent}')
                received = 0
                if kind == socket.SOCK_STREAM:
                    while received < total:
                        n, _, _, _ = receiver.recvmsg_into(remaining(recvv, received))
                        if not n:
                            break
                        received += n
                else:
                    received, _, _, _ = receiver.recvmsg_into(recvv)
                check(f'segments: {label} 1024 straddled iovecs receive',
                      received == total and b''.join(sendv) == b''.join(recvv),
                      f'received={received}')
            finally:
                sender.close()
                receiver.close()
                srv.close()
    finally:
        sendv.clear()
        del view
        recvv.clear()
        source.close()
        target.close()



def drain(sock, want, kind):
    """Bytes (stream) / one datagram length (dgram) readable right now, retrying briefly for delivery; 0 if nothing arrives."""
    deadline = time.time() + 1.0
    got = 0
    while time.time() < deadline:
        try:
            chunk = sock.recv(4096, socket.MSG_DONTWAIT)
        except BlockingIOError:
            if got >= want and (want or time.time() > deadline - 0.9):          # want == 0: a 100 ms window (the 200 ms stream cork timer must not race the check)
                break
            time.sleep(0.005)
            continue
        got += len(chunk)
        if kind == socket.SOCK_DGRAM or got >= want:
            break
    return got


def more_cases():
    for label, kind in (('tcp', socket.SOCK_STREAM), ('udp', socket.SOCK_DGRAM)):
        srv, c, peer = connected_pair(kind)
        c.send(b'a' * 16)
        check(f'{label} send: first 16 bytes arrive', drain(peer, 16, kind) == 16)
        c.send(b'b' * 16, socket.MSG_MORE)
        got = drain(peer, 0, kind)
        check(f'{label} send(MSG_MORE): nothing is delivered yet', got == 0, f'got={got}')
        c.send(b'c')
        got = drain(peer, 17, kind)
        check(f'{label} send after MSG_MORE: 17 bytes arrive (one datagram for udp)', got == 17, f'got={got}')
    ua = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ua.bind(('127.0.0.1', 0))
    ub = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ub.sendto(b'p' * 16, socket.MSG_MORE, ua.getsockname())
    check('udp sendto(MSG_MORE): nothing delivered yet', drain(ua, 0, socket.SOCK_DGRAM) == 0)
    ub.sendto(b'q', 0, ua.getsockname())
    check('udp sendto after MSG_MORE: one 17-byte datagram', drain(ua, 17, socket.SOCK_DGRAM) == 17)


def epoll_cases():
    srv, c, peer = connected_pair(socket.SOCK_STREAM)
    ep = select.epoll()
    ep.register(c.fileno(), select.EPOLLRDHUP)
    c.shutdown(socket.SHUT_RD)
    ev = ep.poll(2)
    check('epoll: shutdown(SHUT_RD) reports EPOLLRDHUP', len(ev) == 1 and ev[0][1] & select.EPOLLRDHUP, f'events={ev}')
    p = select.poll()
    p.register(c.fileno(), select.POLLIN)
    check('poll: shutdown(SHUT_RD) is POLLIN readable (recv gives 0)', bool(p.poll(1000)) and c.recv(10) == b'')
    srv2, c2, peer2 = connected_pair(socket.SOCK_STREAM)
    c2.shutdown(socket.SHUT_WR)
    p2 = select.poll()
    p2.register(c2.fileno(), select.POLLOUT)
    check('poll: after shutdown(SHUT_WR) the socket is still POLLOUT', bool(p2.poll(1000)))


def main():
    only = sys.argv[1:] or ['bind', 'connect', 'accept', 'getsockopt', 'send', 'more', 'epoll', 'pages', 'segments']
    for name, fn in (('bind', bind_cases), ('connect', connect_cases), ('accept', accept_cases), ('getsockopt', getsockopt_cases),
                     ('send', send_cases), ('more', more_cases), ('epoll', epoll_cases), ('pages', pinned_pages_cases),
                     ('segments', native_segment_limit_cases)):
        if name in only:
            print('==', name, flush=True)
            fn()
    print('NET_VALIDATION_RESULT', 'PASS' if not fails else 'FAIL', f'fails={fails}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
