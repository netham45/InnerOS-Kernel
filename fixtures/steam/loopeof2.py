#!/usr/bin/env python3
"""Race variants of loopeof.py: the server end is shut down / closed IMMEDIATELY after accept(), before the non-blocking client ever polled its connect (Wine's
wineserver pattern: socket pair created and torn down inside one request).  Checks the client end reaches CLOSE_WAIT (TCP_INFO 8, /proc/net/tcp 08), recv()==0 and
POLLIN|POLLRDHUP within 2 s, and getsockopt(SO_ERROR)==0.  usage: loopeof2.py [rounds=500]    prints LOOPEOF2_RESULT PASS|FAIL"""
import os, select, socket, struct, sys, time
R = int(sys.argv[1]) if len(sys.argv) > 1 else 500
fails = {}
def note(k, m): fails.setdefault(k, []).append(m)
def tcpi_state(s):
    try: return s.getsockopt(socket.IPPROTO_TCP, 11, 104)[0]
    except OSError as e: return -e.errno
def proc_state(s):
    ino = os.fstat(s.fileno()).st_ino
    for ln in open("/proc/net/tcp"):
        f = ln.split()
        if len(f) > 9 and f[9] == str(ino): return int(f[3], 16)
    return -1
variants = {
    "shutdown_wr_nowait": lambda srv: srv.shutdown(socket.SHUT_WR),
    "shutdown_rdwr_nowait": lambda srv: srv.shutdown(socket.SHUT_RDWR),
    "shutdown_rd_then_wr": lambda srv: (srv.shutdown(socket.SHUT_RD), srv.shutdown(socket.SHUT_WR)),
    "close_nowait": lambda srv: srv.close(),
}
for name, act in variants.items():
    for i in range(R):
        l = socket.socket(); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); l.bind(("127.0.0.1", 0)); l.listen(8)
        c = socket.socket(); c.setblocking(False); c.connect_ex(l.getsockname())
        l.setblocking(True); l.settimeout(2)
        try: srv, _ = l.accept()
        except OSError as e: note(name, f"#{i} accept {e}"); c.close(); l.close(); continue
        act(srv)
        t = time.time(); p = select.poll(); p.register(c.fileno(), select.POLLIN | select.POLLRDHUP | select.POLLOUT)
        ev = dict(p.poll(2000)); want = select.POLLIN
        ok = False
        for _ in range(40):                      # up to ~2 s for the FIN to be mirrored
            p = select.poll(); p.register(c.fileno(), select.POLLIN | select.POLLRDHUP)
            if p.poll(50): ok = True; break
        if not ok: note(name, f"#{i} no POLLIN/RDHUP within 2 s (first poll {ev})")
        else:
            try: n = c.recv(10)
            except BlockingIOError: n = b"EAGAIN"
            if n != b"": note(name, f"#{i} recv {n!r}")
        err = c.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR)
        st, ps = tcpi_state(c), proc_state(c)
        if st != 8: note(name, f"#{i} TCP_INFO {st} want 8")
        if ps != 8: note(name, f"#{i} /proc/net/tcp {ps} want 8")
        if err: note(name, f"#{i} SO_ERROR {err}")
        c.close(); l.close()
    print(name, "failures:", len(fails.get(name, [])), fails.get(name, [])[:3], flush=True)
print("LOOPEOF2_RESULT", "PASS" if not fails else "FAIL")
