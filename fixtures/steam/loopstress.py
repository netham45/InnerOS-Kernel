#!/usr/bin/env python3
"""Loopback request/response stress in the Wine/Steam WebUITransport pattern: a server process accepts (non-blocking, poll/epoll) and answers an HTTP-upgrade-like
request; client processes connect non-blocking (poll for POLLOUT), send the request, wait for the reply with poll/epoll.  Reports any exchange slower than STALL s
(default 3) and a final LOOPSTRESS_RESULT PASS|FAIL line.  usage: loopstress.py [conns=3000] [clients=3] [mode=poll|epoll|mixed]"""
import os, select, socket, sys, time, errno
N = int(sys.argv[1]) if len(sys.argv) > 1 else 3000
C = int(sys.argv[2]) if len(sys.argv) > 2 else 3
MODE = sys.argv[3] if len(sys.argv) > 3 else "mixed"
STALL = float(os.environ.get("STALL", "3"))
REQ = b"GET /transportsocket/ HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"
RSP = b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n" + b"x" * 300

def waitfd(fd, ev, timeout, how):
    if how == "epoll":
        ep = select.epoll(); ep.register(fd, ev)
        try: return bool(ep.poll(timeout))
        finally: ep.close()
    p = select.poll(); p.register(fd, ev)
    return bool(p.poll(timeout * 1000))

def server(lsock, nclients_total):
    lsock.setblocking(False)
    ep = select.epoll(); ep.register(lsock.fileno(), select.EPOLLIN)
    conns = {}; served = 0; t0 = time.time()
    while served < nclients_total and time.time() - t0 < 600:
        for fd, ev in ep.poll(1):
            if fd == lsock.fileno():
                while True:
                    try: c, _ = lsock.accept()
                    except BlockingIOError: break
                    c.setblocking(False); conns[c.fileno()] = (c, b""); ep.register(c.fileno(), select.EPOLLIN)
            else:
                c, buf = conns[fd]
                try: d = c.recv(4096)
                except BlockingIOError: continue
                except OSError: d = b""
                buf += d
                if b"\r\n\r\n" in buf:
                    c.sendall(RSP); ep.unregister(fd); c.close(); del conns[fd]; served += 1
                elif not d:
                    ep.unregister(fd); c.close(); del conns[fd]
                else: conns[fd] = (c, buf)
    return served

def client(port, n, idx):
    slow = 0; worst = 0.0; errs = 0
    for i in range(n):
        how = ("poll" if (i + idx) % 2 else "epoll") if MODE == "mixed" else MODE
        t = time.time(); s = socket.socket(); s.setblocking(False)
        try:
            s.connect_ex(("127.0.0.1", port))
            if not waitfd(s.fileno(), select.POLLOUT, STALL * 3, how) or s.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR):
                errs += 1; slow += 1; s.close(); print(f"STALL client{idx} #{i} connect/POLLOUT {time.time()-t:.1f}s", flush=True); continue
            s.sendall(REQ); got = b""
            while len(got) < len(RSP):
                if not waitfd(s.fileno(), select.POLLIN, STALL, how):
                    errs += 1; print(f"STALL client{idx} #{i} no reply after {time.time()-t:.1f}s ({how}) got={len(got)}", flush=True); break
                try: d = s.recv(4096)
                except BlockingIOError: continue
                if not d: break
                got += d
        finally: s.close()
        dt = time.time() - t; worst = max(worst, dt); slow += dt > STALL
    return slow, worst, errs

if __name__ == "__main__":
    l = socket.socket(); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); l.bind(("127.0.0.1", 0)); l.listen(128); port = l.getsockname()[1]
    per = N // C; pids = []; rs = []
    t0 = time.time()
    for k in range(C):
        r, w = os.pipe(); pid = os.fork()
        if pid == 0:
            os.close(r); res = client(port, per, k); os.write(w, ("%d %f %d" % res).encode()); os._exit(0)
        os.close(w); pids.append(pid); rs.append(r)
    served = server(l, per * C)
    tot_slow = 0; worst = 0.0; errs = 0
    for pid, r in zip(pids, rs):
        os.waitpid(pid, 0); s, wv, e = os.read(r, 100).decode().split(); tot_slow += int(s); worst = max(worst, float(wv)); errs += int(e)
    print(f"served={served}/{per*C} slow(>{STALL}s)={tot_slow} errs={errs} worst={worst:.2f}s elapsed={time.time()-t0:.1f}s mode={MODE}")
    print("LOOPSTRESS_RESULT", "PASS" if served == per * C and errs == 0 and tot_slow == 0 else "FAIL")
