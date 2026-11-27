#!/usr/bin/env python3
"""Loopback accept-then-reject stress under real CPU parallelism (the CEF<->steam.exe websocket pattern seen failing on a 2-CPU LKL guest): a server process accepts
and, for a random share of connections, closes/shuts down IMMEDIATELY (a rejected connection) while the others get a reply; C client processes (+ S CPU spinners) connect
non-blocking, register the socket in epoll (sometimes masked events=0 first, as wineserver does), and every attempt must end within STALL s with a reply or EOF/RST.
Any attempt that sees neither (the observed client-ESTAB / server-FIN-WAIT-2 hang) is reported.   usage: loopreject.py [seconds=20] [clients=6] [spinners=2]
prints LOOPREJECT_RESULT PASS|FAIL"""
import os, random, select, socket, sys, time, errno
SECS = float(sys.argv[1]) if len(sys.argv) > 1 else 20
C = int(sys.argv[2]) if len(sys.argv) > 2 else 6
S = int(sys.argv[3]) if len(sys.argv) > 3 else 2
STALL = 3.0
REQ = b"GET / HTTP/1.1\r\nHost: x\r\n\r\n"; RSP = b"HTTP/1.1 101 ok\r\n\r\n" + b"y" * 200

def server(l, deadline):
    ep = select.epoll(); ep.register(l.fileno(), select.EPOLLIN); conns = {}; n = rej = 0
    while time.time() < deadline:
        for fd, ev in ep.poll(0.2):
            if fd == l.fileno():
                while True:
                    try: c, _ = l.accept()
                    except BlockingIOError: break
                    n += 1; r = random.random()
                    if r < 0.4: rej += 1; c.close(); continue
                    if r < 0.5: rej += 1; c.shutdown(socket.SHUT_RDWR); c.close(); continue
                    c.setblocking(False); conns[c.fileno()] = c; ep.register(c.fileno(), select.EPOLLIN)
            else:
                c = conns.get(fd)
                if c is None: continue
                try: d = c.recv(4096)
                except OSError: d = b""
                if d: 
                    try: c.sendall(RSP)
                    except OSError: pass
                ep.unregister(fd); c.close(); del conns[fd]
    return n, rej

def client(port, deadline, idx):
    random.seed(idx * 7919 + os.getpid()); n = stalls = 0; worst = 0.0
    while time.time() < deadline:
        n += 1; t = time.time(); s = socket.socket(); s.setblocking(False); s.connect_ex(("127.0.0.1", port))
        ep = select.epoll(); masked = random.random() < 0.5
        ep.register(s.fileno(), 0 if masked else (select.EPOLLIN | select.EPOLLOUT | select.EPOLLRDHUP))
        if masked:
            time.sleep(random.random() * 0.002); ep.modify(s.fileno(), select.EPOLLIN | select.EPOLLOUT | select.EPOLLRDHUP)
        sent = False; done = False; end = t + STALL
        while time.time() < end and not done:
            for fd, ev in ep.poll(0.5):
                if ev & select.EPOLLOUT and not sent:
                    sent = True
                    try: s.send(REQ)
                    except OSError: done = True; break
                    ep.modify(s.fileno(), select.EPOLLIN | select.EPOLLRDHUP)
                if ev & (select.EPOLLIN | select.EPOLLHUP | select.EPOLLERR | select.EPOLLRDHUP):
                    try: d = s.recv(4096)
                    except BlockingIOError: continue
                    except OSError: d = b""
                    if d == b"" or len(d) > 0: done = True
        dt = time.time() - t; worst = max(worst, dt)
        if not done: stalls += 1; print(f"STALL client{idx} #{n}: no reply/EOF within {STALL}s (sent={sent})", flush=True)
        ep.close(); s.close()
    return n, stalls, worst

if __name__ == "__main__":
    l = socket.socket(); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); l.bind(("127.0.0.1", 0)); l.listen(128); l.setblocking(False); port = l.getsockname()[1]
    deadline = time.time() + SECS; kids = []
    for i in range(S):
        pid = os.fork()
        if pid == 0:
            while time.time() < deadline + 1: pass
            os._exit(0)
        kids.append((pid, None))
    for i in range(C):
        r, w = os.pipe(); pid = os.fork()
        if pid == 0:
            os.close(r); res = client(port, deadline, i); os.write(w, ("%d %d %f" % res).encode()); os._exit(0)
        os.close(w); kids.append((pid, r))
    n, rej = server(l, deadline + 0.5)
    tot = st = 0; worst = 0.0
    for pid, r in kids:
        os.waitpid(pid, 0)
        if r is not None: a, b, c = os.read(r, 100).decode().split(); tot += int(a); st += int(b); worst = max(worst, float(c))
    print(f"accepted={n} rejected_by_server={rej} client_attempts={tot} stalls={st} worst={worst:.2f}s")
    print("LOOPREJECT_RESULT", "PASS" if st == 0 else "FAIL"); sys.exit(1 if st else 0)
