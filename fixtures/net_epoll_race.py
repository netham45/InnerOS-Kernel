#!/usr/bin/env python3
"""Peer-close readiness under real concurrency (Steam/CEF over apt Wine 9 on a 2-CPU guest: a loopback pair held by ONE process, the accepted end FIN-WAIT-2, the client end
never woken).  Many loopback TCP pairs; for each, one thread closes / shuts down the server end while another thread polls / epoll-registers / epoll-waits on the client end.
The client end MUST become readable (POLLIN|POLLRDHUP, recv()==0) within 3 s whatever the interleaving.  Modes per pair (random delays 0-4 ms between the steps):
  reg-before  client registered in the epoll set, then the server end is closed on another thread
  reg-after   server end closed first, the client end registered afterwards (the fd joins epoll after the FIN)
  shut-wr     shutdown(SHUT_WR) of the server end (both ends stay open in this process, like wineserver)
  mod         registered with events=0 (parked), peer closed, then EPOLL_CTL_MOD arms EPOLLIN|EPOLLRDHUP
  poll        plain poll() of the client from a third thread while the peer closes
  state-nb    NON-BLOCKING connect (wineserver's), the peer closes, recv()==0 BEFORE any poll, then poll: TCP_INFO state must be CLOSE_WAIT(8) (the mirror once stayed ESTABLISHED forever)
usage: net_epoll_race.py [pairs=1500] [threads=6]    prints one summary per mode and NET_EPOLL_RACE_RESULT PASS|FAIL.  Same script on native Linux and in the LKL guest."""
import os
import random
import select
import socket
import sys
import threading
import time

PAIRS = int(sys.argv[1]) if len(sys.argv) > 1 else 1500
THREADS = int(sys.argv[2]) if len(sys.argv) > 2 else 6
MODES = ('reg-before', 'reg-after', 'shut-wr', 'mod', 'poll', 'state-nb')
EV = select.EPOLLIN | select.EPOLLRDHUP
failures = {m: [] for m in MODES}
counts = {m: 0 for m in MODES}
lock = threading.Lock()


def pair(listener):
    c = socket.socket()
    c.connect(listener.getsockname())
    s, _ = listener.accept()
    return c, s


def jitter(rng):
    d = rng.random() * 0.004
    if d > 0.0005:
        time.sleep(d)


def state_nb(listener, rng, index):
    """The mirror of a client that connected non-blockingly must be CLOSE_WAIT after the peer's FIN whatever order recv()/poll/TCP_INFO happen in."""
    c = socket.socket(socket.AF_INET, socket.SOCK_STREAM | socket.SOCK_NONBLOCK)
    try:
        c.connect(listener.getsockname())
    except BlockingIOError:
        pass
    s, _ = listener.accept()
    jitter(rng)
    s.close()
    jitter(rng)
    ok = True
    detail = ''
    deadline = time.time() + 3
    got = None
    while time.time() < deadline:
        try:
            got = c.recv(10, socket.MSG_DONTWAIT)
            break
        except BlockingIOError:
            time.sleep(0.001)
    if got != b'':
        ok, detail = False, f'recv {got!r}'
    p = select.poll()
    p.register(c.fileno(), select.POLLOUT | select.POLLIN)
    p.poll(100)
    state = c.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, 104)[0]
    if ok and state != 8:
        ok, detail = False, f'TCP_INFO state {state} after EOF (want 8 CLOSE_WAIT)'
    with lock:
        counts['state-nb'] += 1
        if not ok:
            failures['state-nb'].append(f'#{index} {detail}')
    c.close()


def run_pair(listener, rng, mode, index):
    if mode == 'state-nb':
        return state_nb(listener, rng, index)
    c, s = pair(listener)
    ep = select.epoll()
    closer_done = threading.Event()

    def closer(how):
        jitter(rng)
        if how == 'shut':
            s.shutdown(socket.SHUT_WR)
        else:
            s.close()
        closer_done.set()

    how = 'shut' if mode == 'shut-wr' else 'close'
    try:
        if mode == 'reg-before':
            ep.register(c.fileno(), EV)
            t = threading.Thread(target=closer, args=(how,))
            t.start()
            ev = ep.poll(3)
        elif mode == 'reg-after':
            t = threading.Thread(target=closer, args=(how,))
            t.start()
            jitter(rng)
            ep.register(c.fileno(), EV)
            ev = ep.poll(3)
        elif mode == 'shut-wr':
            t = threading.Thread(target=closer, args=(how,))
            t.start()
            jitter(rng)
            ep.register(c.fileno(), EV)
            ev = ep.poll(3)
        elif mode == 'mod':
            ep.register(c.fileno(), 0)
            t = threading.Thread(target=closer, args=(how,))
            t.start()
            jitter(rng)
            ep.modify(c.fileno(), EV)
            ev = ep.poll(3)
        else:
            p = select.poll()
            p.register(c.fileno(), select.POLLIN | select.POLLRDHUP)
            t = threading.Thread(target=closer, args=(how,))
            t.start()
            ev = p.poll(3000)
        t.join()
        ok = bool(ev)
        detail = None
        if ok:
            try:
                got = c.recv(10, socket.MSG_DONTWAIT)
                ok = got == b''
                detail = f'recv {got!r}'
            except BlockingIOError:
                ok = False
                detail = 'recv EAGAIN after the event'
        else:
            detail = 'no event in 3 s'
            # one more look at what the socket says right now, to tell a lost wakeup from a lost state
            late = select.poll()
            late.register(c.fileno(), select.POLLIN | select.POLLRDHUP)
            detail += f'; poll(0) now: {late.poll(0)}'
        with lock:
            counts[mode] += 1
            if not ok:
                failures[mode].append(f'#{index} {detail}')
    finally:
        ep.close()
        c.close()
        try:
            s.close()
        except OSError:
            pass


def worker(seed, todo):
    rng = random.Random(seed)
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(64)
    for index in todo:
        run_pair(listener, rng, MODES[index % len(MODES)], index)
    listener.close()


def main():
    started = time.time()
    threads = [threading.Thread(target=worker, args=(1000 + i, range(i, PAIRS, THREADS))) for i in range(THREADS)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    bad = 0
    for mode in MODES:
        print(f'{mode:11} pairs={counts[mode]:5} failures={len(failures[mode])}', failures[mode][:3], flush=True)
        bad += len(failures[mode])
    print(f'cpus={os.cpu_count()} threads={THREADS} seconds={time.time() - started:.1f}')
    print('NET_EPOLL_RACE_RESULT', 'PASS' if not bad else 'FAIL', f'failures={bad}')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
