#!/usr/bin/env python3
"""Print the whole life of host sockets from a /proc/net/lkl_host_socket_trace dump (HOST_SOCKET_TRACE blobs).

usage: ring_life.py RING[.gz] --ino N [--ino M ...] [--port P ...] [--follow-accept] [--since-us T] [--max N]
Line format (HostOps ring): `ts_us cN pPID comm OP h=<handle> ino=<inode|0> <state-before>-><after> rc= arg= port= addr=`; host-op lines carry ino=0,
the guest-level g.* lines carry the inode, so the handle<->inode map is built from any g.* line.  With --follow-accept every handle produced by an ACCEPT on a
selected handle (arg=new handle) is selected too (a listener's accepted connections).  --port selects handles that ever reported that port (GETSOCKNAME/PEERNAME/BIND/CONNECT).
"""
import argparse
import gzip
import re
import sys

LINE = re.compile(r'^(\d+) c(\d+) p(\d+) (\S+) (\S+) h=(-?\d+) ino=(\d+) (\S+) rc=(-?\d+) arg=(-?\d+) port=(\d+) addr=(\S+)')


def parse(path):
    op = gzip.open if path.endswith('.gz') else open
    rows = []
    with op(path, 'rt', errors='replace') as f:
        for l in f:
            m = LINE.match(l)
            if m:
                ts, cpu, pid, comm, o, h, ino, st, rc, arg, port, addr = m.groups()
                rows.append(dict(ts=int(ts), cpu=int(cpu), pid=int(pid), comm=comm, op=o, h=int(h), ino=int(ino), st=st, rc=int(rc), arg=int(arg), port=int(port), addr=addr, raw=l.rstrip()))
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ring')
    ap.add_argument('--ino', type=int, action='append', default=[])
    ap.add_argument('--port', type=int, action='append', default=[])
    ap.add_argument('--follow-accept', action='store_true')
    ap.add_argument('--since-us', type=int, default=0)
    ap.add_argument('--max', type=int, default=400)
    a = ap.parse_args()
    rows = parse(a.ring)
    h_of_ino = {}
    for r in rows:
        if r['ino']:
            h_of_ino.setdefault(r['ino'], set()).add(r['h'])
    sel = set()
    for i in a.ino:
        sel |= h_of_ino.get(i, set())
    for r in rows:
        if r['port'] in a.port and r['h'] >= 0:
            sel.add(r['h'])
    if a.follow_accept:
        changed = True
        while changed:
            changed = False
            for r in rows:
                if r['op'] == 'ACCEPT' and r['h'] in sel and r['rc'] == 0 and r['arg'] not in sel:
                    sel.add(r['arg']); changed = True
    print(f'# handles selected: {sorted(sel)}  ({len(rows)} ring rows, first ts {rows[0]["ts"] if rows else 0} last {rows[-1]["ts"] if rows else 0})')
    n = 0
    t0 = None
    for r in rows:
        if r['h'] in sel and r['ts'] >= a.since_us:
            if t0 is None:
                t0 = r['ts']
            print(f'+{(r["ts"] - t0) / 1e3:10.3f} ms {r["raw"]}')
            n += 1
            if n >= a.max:
                print('# ... truncated'); break


if __name__ == '__main__':
    main()
