#!/usr/bin/env python3
"""Check Linux bind conflicts, or the hosted FreeBSD contract with --hosted-freebsd.

The hosted profile reports the known SO_REUSEADDR difference explicitly.
The default profile remains a strict native Linux reference. Prints one
ok/FAIL/KNOWN line per check and `NET_BIND_CONFLICT_RESULT PASS|FAIL`.
Cases: TCP/UDP, v4/v6, exact vs wildcard addresses (both directions), SO_REUSEADDR (TCP listener blocks it, UDP and TCP non-listening allow it), SO_REUSEPORT, close
releases the port, asyncio start_server twice (test_create_server_addr_in_use), multiprocessing-style second bind (test_multiple_bind)."""
import argparse
import asyncio
import errno
import socket
import sys

fails = 0
known_differences = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail)
    if not ok:
        fails += 1


def bind_error(family, kind, address, *options, port=None):
    """errno of bind(address:port) after setting the options, or 0; the socket is returned open on success."""
    s = socket.socket(family, kind)
    for level, option in options:
        s.setsockopt(level, option, 1)
    try:
        s.bind((address, port))
    except OSError as e:
        s.close()
        return e.errno, None
    return 0, s


def holder(family, kind, address, listen=False, *options):
    s = socket.socket(family, kind)
    for level, option in options:
        s.setsockopt(level, option, 1)
    s.bind((address, 0))
    if listen:
        s.listen(4)
    return s, s.getsockname()[1]


REUSEADDR = (socket.SOL_SOCKET, socket.SO_REUSEADDR)
REUSEPORT = (socket.SOL_SOCKET, getattr(socket, 'SO_REUSEPORT', 15))


def case(label, family, loop, any_address, hosted_freebsd):
    global known_differences
    for kind, kname in ((socket.SOCK_STREAM, 'tcp'), (socket.SOCK_DGRAM, 'udp')):
        tag = f'{label} {kname}'
        a, port = holder(family, kind, loop, kind == socket.SOCK_STREAM)
        e, b = bind_error(family, kind, loop, port=port)
        check(f'{tag}: second bind to the same address:port is EADDRINUSE', e == errno.EADDRINUSE, f'errno={e}')
        if b: b.close()
        e, b = bind_error(family, kind, any_address, port=port)
        check(f'{tag}: wildcard bind over a specific holder is EADDRINUSE', e == errno.EADDRINUSE, f'errno={e}')
        if b: b.close()
        e, b = bind_error(family, kind, any_address, REUSEADDR, port=port)
        expect = errno.EADDRINUSE if kind == socket.SOCK_STREAM else errno.EADDRINUSE   # the holder has no SO_REUSEADDR: both must have it
        check(f'{tag}: SO_REUSEADDR on one side only is EADDRINUSE', e == expect, f'errno={e}')
        if b: b.close()
        a.close()
        e, b = bind_error(family, kind, loop, port=port)
        check(f'{tag}: close releases the port (bind succeeds again)', e == 0, f'errno={e}')
        if b: b.close()
        # wildcard holder blocks a specific bind
        a, port = holder(family, kind, any_address, kind == socket.SOCK_STREAM)
        e, b = bind_error(family, kind, loop, port=port)
        check(f'{tag}: specific bind under a wildcard holder is EADDRINUSE', e == errno.EADDRINUSE, f'errno={e}')
        if b: b.close()
        a.close()
        # SO_REUSEADDR on both
        a, port = holder(family, kind, any_address, False, REUSEADDR)
        e, b = bind_error(family, kind, any_address, REUSEADDR, port=port)
        description = f'{tag}: SO_REUSEADDR on both sockets, holder not listening'
        if hosted_freebsd and e == errno.EADDRINUSE:
            print(f'KNOWN {description}: Linux permits the bind, native FreeBSD rejects it')
            known_differences += 1
        else:
            actual_port = b.getsockname()[1] if b else None
            check(f'{description}: bind allowed', e == 0 and actual_port == port,
                  f'errno={e} port={actual_port} expected_port={port}')
        if b: b.close()
        a.close()
        if kind == socket.SOCK_STREAM:
            a, port = holder(family, kind, any_address, True, REUSEADDR)
            e, b = bind_error(family, kind, any_address, REUSEADDR, port=port)
            check(f'{tag}: SO_REUSEADDR on both but the holder LISTENs: EADDRINUSE', e == errno.EADDRINUSE, f'errno={e}')
            if b: b.close()
            a.close()
        # SO_REUSEPORT on both
        a, port = holder(family, kind, loop, kind == socket.SOCK_STREAM, REUSEPORT)
        e, b = bind_error(family, kind, loop, REUSEPORT, port=port)
        check(f'{tag}: SO_REUSEPORT on both (same uid): bind allowed', e == 0, f'errno={e}')
        if b: b.close()
        e, b = bind_error(family, kind, loop, port=port)
        check(f'{tag}: SO_REUSEPORT on the holder only: EADDRINUSE', e == errno.EADDRINUSE, f'errno={e}')
        if b: b.close()
        a.close()
        # an ephemeral bind never conflicts and gets distinct ports
        x, px = holder(family, kind, loop)
        y, py = holder(family, kind, loop)
        check(f'{tag}: two ephemeral binds get distinct ports', px != py, f'{px} {py}')
        x.close(); y.close()


def asyncio_case():
    async def run():
        server = await asyncio.start_server(lambda r, w: None, '127.0.0.1', 0)
        port = server.sockets[0].getsockname()[1]
        try:
            second = await asyncio.start_server(lambda r, w: None, '127.0.0.1', port)
            second.close()
            return 0
        except OSError as e:
            return e.errno
        finally:
            server.close()
            await server.wait_closed()
    return asyncio.run(run())


def privileged_port_case():
    """Linux: an unprivileged user (no CAP_NET_BIND_SERVICE, ip_unprivileged_port_start 1024) gets EACCES for a port < 1024 (Node's test-cluster-bind-privileged-port)."""
    import os
    result = []
    for family, address in ((socket.AF_INET, '127.0.0.1'), (socket.AF_INET6, '::1')):
        for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
            def attempt():
                try:
                    s = socket.socket(family, kind)
                except OSError:
                    return 'skip'
                try:
                    s.bind((address, 81))
                    return 0
                except OSError as e:
                    return e.errno
                finally:
                    s.close()
            if os.getuid() == 0:
                read, write = os.pipe()
                pid = os.fork()
                if pid == 0:
                    try:
                        os.setgid(65534)
                        os.setuid(65534)
                        os.write(write, str(attempt()).encode())
                    finally:
                        os._exit(0)
                os.waitpid(pid, 0)
                got = os.read(read, 20).decode()
            else:
                got = str(attempt())
            result.append((family, kind, got))
    for family, kind, got in result:
        if got == 'skip':
            continue
        check(f'unprivileged bind to port 81 ({"v4" if family == socket.AF_INET else "v6"} {"tcp" if kind == socket.SOCK_STREAM else "udp"}) is EACCES', got == str(errno.EACCES), f'errno={got}')


def v6only_case():
    """systemd's ssh.socket (Ubuntu): ListenStream=0.0.0.0:22 then [::]:22 with BindIPv6Only=ipv6-only: IPV6_V6ONLY makes [::] not overlap IPv4."""
    V6ONLY = (socket.IPPROTO_IPV6, socket.IPV6_V6ONLY)
    try:
        socket.socket(socket.AF_INET6).close()
    except OSError:
        return
    for label, first_v4 in (('v4 first', True), ('v6 first', False)):
        if first_v4:
            a, port = holder(socket.AF_INET, socket.SOCK_STREAM, '0.0.0.0', True)
            e, b = bind_error(socket.AF_INET6, socket.SOCK_STREAM, '::', V6ONLY, port=port)
        else:
            a, port = holder(socket.AF_INET6, socket.SOCK_STREAM, '::', True, V6ONLY)
            e, b = bind_error(socket.AF_INET, socket.SOCK_STREAM, '0.0.0.0', port=port)
        check(f'{label}: V6ONLY [::] and 0.0.0.0 on one port coexist', e == 0, f'errno={e}')
        if b: b.close()
        a.close()
    a, port = holder(socket.AF_INET, socket.SOCK_STREAM, '0.0.0.0', True)
    e, b = bind_error(socket.AF_INET6, socket.SOCK_STREAM, '::', port=port)
    check('dual-stack [::] over a 0.0.0.0 listener is EADDRINUSE', e == errno.EADDRINUSE, f'errno={e}')
    if b: b.close()
    a.close()


def reuseaddr_restart_case():
    """systemd's `systemctl restart ssh.socket`: the old listener closes while a connection it accepted is still open, the new listener (SO_REUSEADDR) binds the same port."""
    def lis(port, reuse):
        s = socket.socket()
        if reuse:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(('0.0.0.0', port))
        s.listen(8)
        return s
    l = lis(0, True)
    port = l.getsockname()[1]
    c = socket.create_connection(('127.0.0.1', port))
    a, _ = l.accept()
    l.close()
    try:
        l2 = lis(port, True)
        check('SO_REUSEADDR listener rebinds the port while a connection of the old listener is open', True)
        l2.close()
    except OSError as e:
        check('SO_REUSEADDR listener rebinds the port while a connection of the old listener is open', False, f'errno={e.errno}')
    try:
        lis(port, False)
        check('a listener WITHOUT SO_REUSEADDR on that port is EADDRINUSE', False, 'bound')
    except OSError as e:
        check('a listener WITHOUT SO_REUSEADDR on that port is EADDRINUSE', e.errno == errno.EADDRINUSE, f'errno={e.errno}')
    a.close()
    c.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--hosted-freebsd', action='store_true',
                        help='report native FreeBSD exact-bind EADDRINUSE with SO_REUSEADDR as a known difference')
    args = parser.parse_args()
    case('v4', socket.AF_INET, '127.0.0.1', '0.0.0.0', args.hosted_freebsd)
    try:
        probe = socket.socket(socket.AF_INET6)
        probe.bind(('::1', 0))
        probe.close()
    except OSError as e:
        print('note: no IPv6 loopback; v6 cases skipped', e)
    else:
        case('v6', socket.AF_INET6, '::1', '::', args.hosted_freebsd)
    privileged_port_case()
    v6only_case()
    reuseaddr_restart_case()
    check('asyncio.start_server twice on one port: second raises EADDRINUSE (test_create_server_addr_in_use)', asyncio_case() == errno.EADDRINUSE)
    a, port = holder(socket.AF_INET, socket.SOCK_STREAM, '127.0.0.1', True)
    e, b = bind_error(socket.AF_INET, socket.SOCK_STREAM, '127.0.0.1', port=port)
    check('multiprocessing-style listener bound twice: second EADDRINUSE (test_multiple_bind)', e == errno.EADDRINUSE, f'errno={e}')
    if b: b.close()
    e, c = bind_error(socket.AF_INET, socket.SOCK_STREAM, '0.0.0.0', REUSEADDR, port=port)
    check('SO_REUSEADDR wildcard bind over a LISTENing holder is EADDRINUSE', e == errno.EADDRINUSE, f'errno={e}')
    if c: c.close()
    a.close()
    print('NET_BIND_CONFLICT_RESULT', 'PASS' if not fails else 'FAIL',
          f'fails={fails} known_differences={known_differences}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
