#!/usr/bin/env python3
"""Wine-wineserver epoll patterns for FIN/data readiness on translated loopback sockets (wineserver registers a socket fd, toggles EPOLL_CTL_MOD events=0 <-> EPOLLIN
(|EPOLLRDHUP) while a request is in flight, and the peer end is closed/shut down in between).  Variants:
  A  register(EPOLLIN|RDHUP), epoll_wait blocked in another thread, peer shutdown(WR) later         -> must wake
  B  register(0)  [masked], peer shutdown(WR), then MOD(EPOLLIN|RDHUP)                               -> must report at once (level-triggered)
  C  register(EPOLLIN), data arrives while masked(0), MOD(EPOLLIN)                                   -> must report at once
  D  as B but the FIN arrives between ADD(IN) and MOD(0) (event consumed then masked)             -> after MOD(IN) must still report (level)
  E  same as A with poll() (not epoll) in a thread
usage: loopeof3.py [rounds=300]   prints LOOPEOF3_RESULT PASS|FAIL"""
import select, socket, sys, threading, time
R = int(sys.argv[1]) if len(sys.argv) > 1 else 300
fails = {}
def note(k, m): fails.setdefault(k, []).append(m)
def pair():
    l = socket.socket(); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); l.bind(("127.0.0.1", 0)); l.listen(8)
    c = socket.socket(); c.setblocking(False); c.connect_ex(l.getsockname()); s, _ = l.accept(); l.close(); return s, c
IN = select.EPOLLIN | select.EPOLLRDHUP
for i in range(R):
    # A
    s, c = pair(); ep = select.epoll(); ep.register(c.fileno(), IN); res = []
    th = threading.Thread(target=lambda: res.append(ep.poll(2))); th.start(); time.sleep(0.005 * (i % 5)); s.shutdown(socket.SHUT_WR); th.join()
    if not res or not res[0]: note("A", f"#{i} blocked epoll_wait not woken by peer FIN within 2 s")
    ep.close(); c.close(); s.close()
    # B
    s, c = pair(); ep = select.epoll(); ep.register(c.fileno(), 0); s.shutdown(socket.SHUT_WR); time.sleep(0.002 * (i % 3)); ep.modify(c.fileno(), IN)
    if not ep.poll(0.5): note("B", f"#{i} MOD(0)->MOD(IN) after FIN: no event")
    ep.close(); c.close(); s.close()
    # C
    s, c = pair(); ep = select.epoll(); ep.register(c.fileno(), select.EPOLLIN); ep.modify(c.fileno(), 0); s.sendall(b"x"); time.sleep(0.002 * (i % 3)); ep.modify(c.fileno(), select.EPOLLIN)
    if not ep.poll(0.5): note("C", f"#{i} data while masked: no event after MOD(IN)")
    ep.close(); c.close(); s.close()
    # D
    s, c = pair(); ep = select.epoll(); ep.register(c.fileno(), IN); s.shutdown(socket.SHUT_WR); first = ep.poll(0.5); ep.modify(c.fileno(), 0); ep.modify(c.fileno(), IN)
    if not first: note("D", f"#{i} no event after FIN with ADD(IN)")
    if not ep.poll(0.5): note("D", f"#{i} re-armed after consumed event: no event (level-triggered)")
    ep.close(); c.close(); s.close()
    # E
    s, c = pair(); res = []; th = threading.Thread(target=lambda: res.append(select.poll())) ; p = select.poll(); p.register(c.fileno(), select.POLLIN | select.POLLRDHUP)
    th = threading.Thread(target=lambda: res.append(p.poll(2000))); th.start(); time.sleep(0.005 * (i % 5)); s.close(); th.join()
    if not res or not res[0]: note("E", f"#{i} blocked poll() not woken by peer close within 2 s")
    c.close()
for k in "ABCDE": print(k, "failures:", len(fails.get(k, [])), fails.get(k, [])[:2])
print("LOOPEOF3_RESULT", "PASS" if not fails else "FAIL")
