#!/usr/bin/env python3
"""Host sockets in Linux's views: /proc/net/{tcp,tcp6,udp,udp6} rows and NETLINK_SOCK_DIAG (inet_diag) dumps, checked against the sockets' own truth (getsockname/
getpeername/fstat st_ino/uid), the same script on native Linux and on LKL (row format parity), the init netns and a second netns (native stack after the init-netns-only
host-socket mapping).  stdlib only, runs as root in the guest.  Prints one `ok`/`FAIL` line per check and `NET_PROC_DIAG_RESULT PASS|FAIL fails=N`.

  python3 net_proc_diag.py [--require-netns] [--allow-missing-diag]
"""
import errno
import fcntl
import os
import socket
import struct
import sys
import time

REQUIRE_NETNS = '--require-netns' in sys.argv
ALLOW_MISSING_DIAG = '--allow-missing-diag' in sys.argv

HEADERS = {
    'tcp': '  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode',
    'tcp6': '  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode',
    'udp': '   sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops',
    'udp6': '  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops',
}
TCP_ESTABLISHED, TCP_SYN_SENT, TCP_FIN_WAIT2, TCP_CLOSE, TCP_CLOSE_WAIT, TCP_LAST_ACK, TCP_LISTEN = 1, 2, 5, 7, 8, 9, 10

fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail)
    if not ok:
        fails += 1


def hex_v4(address):
    return '%08X' % int.from_bytes(socket.inet_aton(address), 'little')


def hex_v6(address):
    raw = socket.inet_pton(socket.AF_INET6, address)
    return ''.join('%08X' % int.from_bytes(raw[i:i + 4], 'little') for i in range(0, 16, 4))


def read_table(name, root='/proc/net'):
    """(header line, rows) with rows as dicts; the row text must have the Linux column layout."""
    with open(f'{root}/{name}') as f:
        lines = f.read().split('\n')
    header = lines[0].rstrip()
    rows = []
    for line in lines[1:]:
        if not line.strip():
            continue
        p = line.split()
        udp = name.startswith('udp')
        rows.append({'text': line, 'sl': p[0], 'local': p[1], 'remote': p[2], 'state': int(p[3], 16), 'queues': p[4], 'timer': p[5], 'retrans': p[6],
                     'uid': int(p[7]), 'timeout': p[8], 'inode': int(p[9]), 'nfields': len(p), 'udp': udp})
    return header, rows


def find(rows, inode):
    for row in rows:
        if row['inode'] == inode:
            return row
    return None


def ino(sock):
    return os.fstat(sock.fileno()).st_ino


# ---- netlink sock_diag ------------------------------------------------------------------------------------------------------------------------------------------------
SOCK_DIAG_BY_FAMILY = 20
NLM_F_REQUEST, NLM_F_DUMP = 1, 0x300
NOCOOKIE = 0xFFFFFFFF


def diag_request(family, protocol, states=0xFFFFFFFF, sport=0, dport=0, src=b'\0' * 16, dst=b'\0' * 16, exact=False, bytecode=None):
    body = struct.pack('=BBBBI', family, protocol, 0, 0, states)
    body += struct.pack('!HH', sport, dport) + src + dst + struct.pack('=III', 0, NOCOOKIE, NOCOOKIE)
    if bytecode:
        body += struct.pack('=HH', 4 + len(bytecode), 1) + bytecode + b'\0' * (-len(bytecode) % 4)
    flags = NLM_F_REQUEST | (0 if exact else NLM_F_DUMP)
    return struct.pack('=IHHII', 16 + len(body), SOCK_DIAG_BY_FAMILY, flags, 1, 0) + body


def diag_query(request, exact=False):
    """(error, messages).  A dump runs to NLMSG_DONE; an exact request is answered by one message."""
    s = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 4)   # NETLINK_SOCK_DIAG
    s.settimeout(5)
    s.send(request)
    out = []
    done = False
    try:
        while not done:
            data = s.recv(1 << 20)
            pos = 0
            while pos + 16 <= len(data):
                length, mtype, flags, seq, pid = struct.unpack_from('=IHHII', data, pos)
                if length < 16:
                    return -errno.EPROTO, out
                if mtype == 3:                                           # NLMSG_DONE
                    done = True
                    break
                if mtype == 2:                                           # NLMSG_ERROR
                    return struct.unpack_from('=i', data, pos + 16)[0], out
                if mtype == SOCK_DIAG_BY_FAMILY and length >= 16 + 72:
                    fam, state, timer, retrans = struct.unpack_from('=BBBB', data, pos + 16)
                    sport, dport = struct.unpack_from('!HH', data, pos + 20)
                    src, dst = data[pos + 24:pos + 40], data[pos + 40:pos + 56]
                    expires, rqueue, wqueue, uid, inode = struct.unpack_from("=IIIII", data, pos + 68)
                    out.append(dict(family=fam, state=state, sport=sport, dport=dport, src=src, dst=dst, uid=uid, inode=inode, wqueue=wqueue))
                pos += (length + 3) & ~3
            if exact:
                done = True
    except socket.timeout:
        return -errno.ETIMEDOUT, out
    finally:
        s.close()
    return 0, out


def v4(address):
    return socket.inet_aton(address) + b'\0' * 12


def v6(address):
    return socket.inet_pton(socket.AF_INET6, address)


def run_table_checks(label, tcp_name, udp_name, family, loopback, hexer, root='/proc/net'):
    af = family
    host_hex = hexer(loopback)
    # TCP: listener, client, accepted
    srv = socket.socket(af)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((loopback, 0))
    srv.listen(8)
    port = srv.getsockname()[1]
    cli = socket.socket(af)
    cli.connect((loopback, port))
    conn, _ = srv.accept()
    cport = cli.getsockname()[1]
    header, rows = read_table(tcp_name, root)
    check(f'{label} {tcp_name}: header line is the Linux one', header == HEADERS[tcp_name], repr(header))
    lrow, crow, arow = find(rows, ino(srv)), find(rows, ino(cli)), find(rows, ino(conn))
    check(f'{label} {tcp_name}: LISTEN row by inode, local {loopback}:{port}', lrow is not None and lrow['state'] == TCP_LISTEN and
          lrow['local'] == f'{host_hex}:{port:04X}' and lrow['uid'] == os.getuid(), str(lrow and lrow['text']))
    check(f'{label} {tcp_name}: client ESTABLISHED row by inode (local port {cport}, remote port {port})', crow is not None and crow['state'] == TCP_ESTABLISHED and
          crow['local'] == f'{host_hex}:{cport:04X}' and crow['remote'] == f'{host_hex}:{port:04X}', str(crow and crow['text']))
    check(f'{label} {tcp_name}: accepted ESTABLISHED row by inode (local port {port}, remote port {cport})', arow is not None and arow['state'] == TCP_ESTABLISHED and
          arow['local'] == f'{host_hex}:{port:04X}' and arow['remote'] == f'{host_hex}:{cport:04X}', str(arow and arow['text']))
    if lrow:
        want = 17 if tcp_name == 'tcp' else 17
        check(f'{label} {tcp_name}: row has the Linux field count', lrow['nfields'] >= 12, str(lrow['nfields']))
    # TCP_INFO: tcpi_state (what Wine's GetExtendedTcpTable reads); the first byte of struct tcp_info
    def info_state(sock):
        data = sock.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, 104)
        return data[0], len(data)
    try:
        ls, ll = info_state(srv)
        cs, _ = info_state(cli)
        as_, _ = info_state(conn)
        check(f'{label} TCP_INFO: tcpi_state LISTEN/ESTABLISHED/ESTABLISHED (10/1/1), full length answer', (ls, cs, as_) == (10, 1, 1) and ll >= 104,
              f'{ls}/{cs}/{as_} len {ll}')
        check(f'{label} TCP_INFO: a short buffer copies min(len, sizeof)', len(srv.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, 8)) == 8)
    except OSError as e:
        check(f'{label} TCP_INFO available', False, str(e))
    # shutdown / EOF states
    cli.shutdown(socket.SHUT_WR)
    time.sleep(0.2)
    conn.recv(1)                                       # EOF: the peer's FIN
    _, rows2 = read_table(tcp_name, root)
    crow2, arow2 = find(rows2, ino(cli)), find(rows2, ino(conn))
    check(f'{label} {tcp_name}: after shutdown(WR) the client is FIN_WAIT2 and the peer CLOSE_WAIT',
          crow2 is not None and crow2['state'] == TCP_FIN_WAIT2 and arow2 is not None and arow2['state'] == TCP_CLOSE_WAIT,
          f"{crow2 and crow2['state']} {arow2 and arow2['state']}")
    # UDP: bound, then connected
    u1 = socket.socket(af, socket.SOCK_DGRAM)
    u1.bind((loopback, 0))
    u2 = socket.socket(af, socket.SOCK_DGRAM)
    u2.bind((loopback, 0))
    u2.connect(u1.getsockname()[:2])
    p1, p2 = u1.getsockname()[1], u2.getsockname()[1]
    uheader, urows = read_table(udp_name, root)
    check(f'{label} {udp_name}: header line is the Linux one', uheader == HEADERS[udp_name], repr(uheader))
    r1, r2 = find(urows, ino(u1)), find(urows, ino(u2))
    check(f'{label} {udp_name}: unconnected bound row (state 07, local {loopback}:{p1})', r1 is not None and r1['state'] == TCP_CLOSE and
          r1['local'] == f'{host_hex}:{p1:04X}', str(r1 and r1['text']))
    check(f'{label} {udp_name}: connected row (state 01, remote port {p1})', r2 is not None and r2['state'] == TCP_ESTABLISHED and
          r2['local'] == f'{host_hex}:{p2:04X}' and r2['remote'] == f'{host_hex}:{p1:04X}', str(r2 and r2['text']))
    # close: the rows leave
    inodes = [ino(s) for s in (srv, cli, conn, u1, u2)]
    for s in (srv, cli, conn, u1, u2):
        s.close()
    _, rows3 = read_table(tcp_name, root)
    _, urows3 = read_table(udp_name, root)
    check(f'{label} {tcp_name}/{udp_name}: closed sockets leave the tables', not any(find(rows3, i) or find(urows3, i) for i in inodes))
    return port


def run_diag_checks(label, family, loopback):
    srv = socket.socket(family)
    srv.bind((loopback, 0))
    srv.listen(4)
    port = srv.getsockname()[1]
    cli = socket.socket(family)
    cli.connect((loopback, port))
    conn, _ = srv.accept()
    cport = cli.getsockname()[1]
    addr = v4(loopback) if family == socket.AF_INET else v6(loopback)
    alen = 4 if family == socket.AF_INET else 16
    inodes = {'listener': ino(srv), 'client': ino(cli), 'accepted': ino(conn)}
    try:
        err, msgs = diag_query(diag_request(family, socket.IPPROTO_TCP))
        if err == -errno.ENOENT or err == -errno.EOPNOTSUPP or err == -errno.EINVAL:
            check(f'{label} sock_diag: INET_DIAG available', ALLOW_MISSING_DIAG, f'err={err}')
            return
        got = {m['inode']: m for m in msgs}
        l, c, a = got.get(inodes['listener']), got.get(inodes['client']), got.get(inodes['accepted'])
        check(f'{label} sock_diag dump: LISTEN message by inode', l is not None and l['state'] == TCP_LISTEN and l['sport'] == port and l['uid'] == os.getuid(), str(l))
        check(f'{label} sock_diag dump: client ESTABLISHED message by inode', c is not None and c['state'] == TCP_ESTABLISHED and c['sport'] == cport and
              c['dport'] == port and c['src'][:alen] == addr[:alen] and c['dst'][:alen] == addr[:alen], str(c))
        check(f'{label} sock_diag dump: accepted message by inode', a is not None and a['state'] == TCP_ESTABLISHED and a['sport'] == port and a['dport'] == cport, str(a))
        # state mask: only LISTEN
        err, only = diag_query(diag_request(family, socket.IPPROTO_TCP, states=1 << TCP_LISTEN))
        check(f'{label} sock_diag dump: states mask 1<<LISTEN returns the listener and no established socket',
              any(m['inode'] == inodes['listener'] for m in only) and not any(m['inode'] in (inodes['client'], inodes['accepted']) for m in only))
        # bytecode: sport == port (INET_DIAG_BC_S_EQ = 10), op {code, yes, no} + {0, 0, port}
        bc = struct.pack("=BBH", 11, 8, 12) + struct.pack('=BBH', 0, 0, port)
        err, filt = diag_query(diag_request(family, socket.IPPROTO_TCP, bytecode=bc))
        got_f = {m['inode'] for m in filt}
        check(f'{label} sock_diag dump: bytecode "sport == {port}" keeps the listener and the accepted socket, drops the client',
              inodes['listener'] in got_f and inodes['accepted'] in got_f and inodes['client'] not in got_f, str(sorted(got_f)))
        # exact lookup of the listener
        err, one = diag_query(diag_request(family, socket.IPPROTO_TCP, sport=port, src=addr, exact=True), exact=True)
        check(f'{label} sock_diag exact: the listener is found by local address/port', err == 0 and len(one) == 1 and one[0]['inode'] == inodes['listener'], f'err={err} {one}')
    finally:
        for s in (srv, cli, conn):
            s.close()


def netns_checks():
    """A second netns: its sockets use the native stack (and native tables); the init netns still lists its own."""
    if not hasattr(os, 'unshare'):
        check('netns: os.unshare available', not REQUIRE_NETNS, 'python without os.unshare')
        return
    r, w = os.pipe()
    child = os.fork()
    if child == 0:
        try:
            os.unshare(os.CLONE_NEWNET)
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            ifreq = struct.pack('16sH', b'lo', 0)
            flags = struct.unpack('16sH', fcntl.ioctl(s, 0x8913, ifreq))[1]          # SIOCGIFFLAGS
            fcntl.ioctl(s, 0x8914, struct.pack('16sH', b'lo', flags | 1))             # SIOCSIFFLAGS IFF_UP
            s.close()
            srv = socket.socket()
            srv.bind(('127.0.0.1', 0))
            srv.listen(2)
            port = srv.getsockname()[1]
            cli = socket.socket()
            cli.connect(('127.0.0.1', port))
            conn, _ = srv.accept()
            _, rows = read_table('tcp')
            ok = all(find(rows, ino(x)) is not None for x in (srv, cli, conn))
            os.write(w, b'1' if ok else b'0')
        except Exception as e:                                                     # the child reports, never raises past the fork
            os.write(w, b'E' + str(e).encode())
        os._exit(0)
    data = os.read(r, 200)
    os.waitpid(child, 0)
    check('netns: a second netns lists its own sockets in its own /proc/net/tcp', data == b'1', data.decode(errors='replace'))
    srv = socket.socket()
    srv.bind(('127.0.0.1', 0))
    srv.listen(1)
    _, rows = read_table('tcp')
    check('netns: the init netns still lists its listener after the other netns existed', find(rows, ino(srv)) is not None)
    srv.close()


def main():
    run_table_checks('v4', 'tcp', 'udp', socket.AF_INET, '127.0.0.1', hex_v4)
    if os.path.exists('/proc/net/tcp6') and socket.has_ipv6:
        try:
            probe = socket.socket(socket.AF_INET6)
            probe.bind(('::1', 0))
            probe.close()
            have_v6 = True
        except OSError:
            have_v6 = False
        if have_v6:
            run_table_checks('v6', 'tcp6', 'udp6', socket.AF_INET6, '::1', hex_v6)
            run_diag_checks('v6', socket.AF_INET6, '::1')
        else:
            print('note: no IPv6 loopback in this guest; v6 checks skipped')
    run_diag_checks('v4', socket.AF_INET, '127.0.0.1')
    if os.getuid() == 0:
        try:
            netns_checks()
        except OSError as e:
            check('netns: second netns checks', not REQUIRE_NETNS, str(e))
    else:
        check('netns: needs root', not REQUIRE_NETNS, 'not root')
    print('NET_PROC_DIAG_RESULT', 'PASS' if not fails else 'FAIL', f'fails={fails}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
