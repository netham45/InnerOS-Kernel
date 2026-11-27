#!/usr/bin/env python3
"""Send-side ancillary data (cmsg) on UDP sockets (v16.3): IPV6_HOPLIMIT / IPV6_TCLASS (RFC 3542) and IP_TTL / IP_TOS on sendmsg(), received back through IPV6_RECVHOPLIMIT /
IPV6_RECVTCLASS / IP_RECVTTL / IP_RECVTOS (python's test_socket Recvmsg*RFC3542Ancillary*Test).  Same script on native Linux and in the LKL guest; prints NET_CMSG_RESULT PASS|FAIL."""
import array
import socket
import struct
import sys

fails = 0
SIZEOF_INT = 4


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail, flush=True)
    if not ok:
        fails += 1


def ints(data):
    return int.from_bytes(bytes(data)[:SIZEOF_INT], 'little')            # IPv6 delivers an int, IPv4 TTL/TOS one byte


def recv_all(sock, want_levels):
    sock.settimeout(3)
    try:
        msg, anc, flags, addr = sock.recvmsg(100, 200)
    except socket.timeout:
        return None, {}
    got = {}
    for level, typ, data in anc:
        got[(level, typ)] = ints(data)
    return msg, got


def v6_cases(proto, label):
    try:
        srv = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM, proto)
        srv.bind(('::1', 0))
        cli = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM, proto)
        cli.bind(('::1', 0))
    except OSError as e:
        print('note: skip', label, e)
        return
    srv.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_RECVHOPLIMIT, 1)
    srv.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_RECVTCLASS, 1)
    addr = srv.getsockname()
    n = cli.sendmsg([b'hl'], [(socket.IPPROTO_IPV6, socket.IPV6_HOPLIMIT, array.array('i', [2]))], 0, addr)
    msg, got = recv_all(srv, None)
    check(f'{label}: sendmsg with IPV6_HOPLIMIT=2 is received with hop limit 2', n == 2 and got.get((socket.IPPROTO_IPV6, socket.IPV6_HOPLIMIT)) == 2, f'got={got}')
    n = cli.sendmsg([b'tc'], [(socket.IPPROTO_IPV6, socket.IPV6_TCLASS, array.array('i', [0x2a])), (socket.IPPROTO_IPV6, socket.IPV6_HOPLIMIT, array.array('i', [3]))], 0, addr)
    msg, got = recv_all(srv, None)
    check(f'{label}: IPV6_TCLASS=0x2a and IPV6_HOPLIMIT=3 together', got.get((socket.IPPROTO_IPV6, socket.IPV6_TCLASS)) == 0x2a and got.get((socket.IPPROTO_IPV6, socket.IPV6_HOPLIMIT)) == 3, f'got={got}')
    cli.sendto(b'plain', addr)
    msg, got = recv_all(srv, None)
    check(f'{label}: a later plain send is back to the default hop limit (the cmsg value does not stick)', got.get((socket.IPPROTO_IPV6, socket.IPV6_HOPLIMIT)) == 64, f'got={got}')
    try:
        hops = cli.getsockopt(socket.IPPROTO_IPV6, socket.IPV6_UNICAST_HOPS)
    except OSError as e:
        hops = e.errno
    check(f'{label}: the socket option IPV6_UNICAST_HOPS is untouched by the cmsg', hops in (-1, 64), f'{hops}')
    n = cli.sendmsg([b'odd'], [(socket.IPPROTO_IPV6, socket.IPV6_HOPLIMIT, array.array('i', [5]).tobytes() + b'\0' * 0)], 0, addr)
    msg, got = recv_all(srv, None)
    check(f'{label}: hop limit 5 via a raw bytes cmsg', got.get((socket.IPPROTO_IPV6, socket.IPV6_HOPLIMIT)) == 5, f'got={got}')


def v4_cases():
    srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    srv.bind(('127.0.0.1', 0))
    srv.setsockopt(socket.IPPROTO_IP, getattr(socket, "IP_RECVTTL", 12), 1)
    srv.setsockopt(socket.IPPROTO_IP, socket.IP_RECVTOS, 1)
    cli = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    n = cli.sendmsg([b'v4'], [(socket.IPPROTO_IP, socket.IP_TTL, array.array('i', [7])), (socket.IPPROTO_IP, socket.IP_TOS, array.array('i', [0x10]))], 0, srv.getsockname())
    msg, got = recv_all(srv, None)
    check('ipv4: sendmsg with IP_TTL=7 / IP_TOS=0x10 is received as such', got.get((socket.IPPROTO_IP, socket.IP_TTL)) == 7 and got.get((socket.IPPROTO_IP, socket.IP_TOS)) == 0x10, f'got={got}')


def main():
    v6_cases(0, 'udp6')
    v6_cases(getattr(socket, 'IPPROTO_UDPLITE', 136), 'udplite6')
    v4_cases()
    print('NET_CMSG_RESULT', 'PASS' if not fails else 'FAIL', f'fails={fails}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
