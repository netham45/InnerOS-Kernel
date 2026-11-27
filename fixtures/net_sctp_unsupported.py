#!/usr/bin/env python3
"""IPPROTO_SCTP host sockets are not served on any tier (v16.3): socket() is EPROTONOSUPPORT like a Linux without SCTP, so test suites skip their SCTP tests.
FreeBSD 11.4 has SCTP built in, 14.4 does not; none of the Linux SCTP interface (sctp_sndrcvinfo, SCTP_* cmsgs, one-to-many sockets) is translated, so on 11.4 the socket was created
and only its data path failed (python test_socket: 21 SCTP stream tests).  LKL guest only (a native Linux with the sctp module would create the socket).
Prints "ok"/"FAIL" lines and NET_SCTP_UNSUPPORTED_RESULT PASS|FAIL."""
import errno
import socket
import sys

fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail, flush=True)
    if not ok:
        fails += 1


for family, fname in ((socket.AF_INET, 'AF_INET'), (socket.AF_INET6, 'AF_INET6')):
    for kind, kname in ((socket.SOCK_STREAM, 'SOCK_STREAM'), (socket.SOCK_DGRAM, 'SOCK_DGRAM')):
        try:
            s = socket.socket(family, kind, 132)
            s.close()
            check(f'{fname} {kname} IPPROTO_SCTP is EPROTONOSUPPORT', False, 'created')
        except OSError as e:
            check(f'{fname} {kname} IPPROTO_SCTP is EPROTONOSUPPORT', e.errno == errno.EPROTONOSUPPORT, errno.errorcode.get(e.errno, str(e.errno)))
for family, kind, name in ((socket.AF_INET, socket.SOCK_STREAM, 'tcp'), (socket.AF_INET, socket.SOCK_DGRAM, 'udp'), (socket.AF_INET6, socket.SOCK_STREAM, 'tcp6')):
    try:
        socket.socket(family, kind).close()
        check(f'{name} sockets are unaffected', True)
    except OSError as e:
        check(f'{name} sockets are unaffected', False, str(e))
print('NET_SCTP_UNSUPPORTED_RESULT ' + ('PASS' if not fails else 'FAIL') + f' fails={fails}')
sys.exit(1 if fails else 0)
