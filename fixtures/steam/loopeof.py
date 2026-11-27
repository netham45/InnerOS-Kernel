#!/usr/bin/env python3
"""Loopback peer-close/EOF delivery probe (the state a Steam WebUITransport websocket attempt was left in on LKL: server end FIN-WAIT-2, client end ESTABLISHED
forever).  For each case a listener+client pair is built in one process; the server end is closed / shutdown(SHUT_WR) / reset, then the client must see
(1) poll POLLIN|POLLRDHUP, (2) epoll EPOLLIN|EPOLLRDHUP (edge-triggered too), (3) recv()==0, (4) TCP_INFO state CLOSE_WAIT(8), (5) /proc/net/tcp state 08,
and the server end reaches FIN_WAIT2(5) -> the client's own close leads to TIME_WAIT/gone.  usage: loopeof.py [rounds=200]   prints LOOPEOF_RESULT PASS|FAIL"""
import select, socket, struct, sys, time, os
R = int(sys.argv[1]) if len(sys.argv) > 1 else 200
fails = {}
def note(k, msg):
    fails.setdefault(k, []).append(msg)

def pair():
    l = socket.socket(); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); l.bind(("127.0.0.1", 0)); l.listen(8)
    c = socket.socket(); c.setblocking(False); c.connect_ex(l.getsockname())
    p = select.poll(); p.register(c.fileno(), select.POLLOUT); p.poll(3000)
    s, _ = l.accept(); l.close(); return s, c

def tcp_state(sock):
    try: return struct.unpack("B", sock.getsockopt(socket.IPPROTO_TCP, 11, 104)[:1])[0]
    except OSError as e: return -e.errno

def proc_state(sock):
    ino = os.fstat(sock.fileno()).st_ino
    for ln in open("/proc/net/tcp"):
        f = ln.split()
        if len(f) > 9 and f[9] == str(ino): return int(f[3], 16)
    return -1

for case in ("close", "shutdown_wr", "close_after_data", "reset"):
    for i in range(R):
        s, c = pair(); t = time.time()
        if case == "close_after_data": s.sendall(b"hello")
        if case == "reset": s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); s.close()
        elif case == "shutdown_wr": s.shutdown(socket.SHUT_WR)
        else: s.close()
        p = select.poll(); p.register(c.fileno(), select.POLLIN | select.POLLRDHUP)
        ev = p.poll(2000)
        if not ev: note(case, f"#{i} poll: no event within 2 s"); c.close(); continue
        ep = select.epoll(); ep.register(c.fileno(), select.EPOLLIN | select.EPOLLRDHUP | select.EPOLLET)
        if not ep.poll(1): note(case, f"#{i} epoll(ET): no event")
        ep.close()
        if case == "close_after_data":
            d = c.recv(100)
            if d != b"hello": note(case, f"#{i} data {d!r}")
        try: n = c.recv(100)
        except ConnectionResetError: n = b"RST"
        except BlockingIOError: note(case, f"#{i} recv EAGAIN after POLLIN"); c.close(); continue
        want = b"RST" if case == "reset" else b""
        if n != want: note(case, f"#{i} recv {n!r} want {want!r}")
        if case in ("close", "shutdown_wr", "close_after_data"):
            st = tcp_state(c); ps = proc_state(c)
            if st != 8: note(case, f"#{i} TCP_INFO state {st} want 8 (CLOSE_WAIT)")
            if ps != 8: note(case, f"#{i} /proc/net/tcp state {ps} want 8")
        c.close()
    print(case, "failures:", len(fails.get(case, [])), fails.get(case, [])[:3])
print("LOOPEOF_RESULT", "PASS" if not fails else "FAIL")
