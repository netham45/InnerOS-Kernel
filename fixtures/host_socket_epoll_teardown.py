#!/usr/bin/env python3
"""Stress host-bridged TCP poll waiters against close, SIGKILL and memcg OOM.

Run as root in an SMP LKL guest with cgroup v2 and active swap:
    python3 host_socket_epoll_teardown.py [rounds=2]
The parent keeps network traffic flowing while child processes repeatedly replace
registered sockets, block in epoll, and die by normal close, SIGKILL or OOM.
"""
import os
import select
import signal
import socket
import subprocess
import sys
import threading
import time

NCLIENTS = 24
POLL_EVENTS = select.EPOLLIN | select.EPOLLRDHUP | select.EPOLLERR


def server(listener, stop, counts):
    listener.setblocking(False)
    peers = []
    while not stop.is_set():
        try:
            while True:
                conn, _ = listener.accept()
                conn.setblocking(False)
                peers.append(conn)
        except BlockingIOError:
            pass
        for conn in peers[:]:
            try:
                if conn.send(b'x' * 1024):
                    counts[0] += 1
            except (BlockingIOError, InterruptedError):
                continue
            except OSError:
                peers.remove(conn)
                conn.close()
        time.sleep(0.002)
    for conn in peers:
        conn.close()


def connect(port):
    conn = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    conn.connect(('127.0.0.1', port))
    conn.setblocking(False)
    return conn


def child(mode, port, cgroup):
    if cgroup != '-':
        with open(os.path.join(cgroup, 'cgroup.procs'), 'w') as f:
            f.write(str(os.getpid()))
    ep = select.epoll()
    stop = threading.Event()
    sockets = []
    for _ in range(NCLIENTS):
        conn = connect(port)
        ep.register(conn, POLL_EVENTS)
        sockets.append(conn)

    def wait():
        while not stop.is_set():
            for fd, _ in ep.poll(0.05):
                try:
                    os.read(fd, 4096)
                except (BlockingIOError, OSError):
                    pass

    def replace():
        index = 0
        while not stop.is_set():
            old = sockets[index]
            # Deliberately leave the epoll entry registered: close / __fput
            # must remove it while a different CPU can be waking this wq.
            old.close()
            new = connect(port)
            ep.register(new, POLL_EVENTS)
            sockets[index] = new
            index = (index + 1) % len(sockets)
            time.sleep(0.001)

    waiters = [threading.Thread(target=wait, daemon=True) for _ in range(4)]
    for thread in waiters:
        thread.start()
    closer = threading.Thread(target=replace, daemon=True)
    closer.start()
    print('READY', flush=True)
    if mode == 'oom':
        time.sleep(0.5)
        held = []
        while True:
            block = bytearray(8 << 20)
            block[::4096] = b'\x5a' * (len(block) // 4096)
            held.append(block)
    else:
        time.sleep(1.0 if mode == 'close' else 60.0)
        stop.set()
        closer.join()
        for thread in waiters:
            thread.join()
        for conn in sockets:
            conn.close()
        ep.close()
    return 0


def events(cgroup):
    with open(os.path.join(cgroup, 'memory.events')) as f:
        return {k: int(v) for k, v in (line.split() for line in f)}


def read_int(path):
    with open(path) as f:
        return int(f.read())


def run(mode, port, cgroup, counts):
    start_traffic = counts[0]
    before = events(cgroup) if mode == 'oom' else None
    proc = subprocess.Popen([sys.executable, __file__, 'child', mode, str(port),
                             cgroup if mode == 'oom' else '-'],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        ready, _, _ = select.select([proc.stdout], [], [], 12)
        if not ready or proc.stdout.readline().strip() != 'READY':
            raise RuntimeError('worker did not register epoll sockets')
        swap_peak = 0
        if mode == 'kill':
            time.sleep(0.5)
            proc.kill()
        deadline = time.monotonic() + (25 if mode == 'oom' else 6)
        while proc.poll() is None and time.monotonic() < deadline:
            if mode == 'oom':
                swap_peak = max(swap_peak, read_int(os.path.join(cgroup, 'memory.swap.current')))
            time.sleep(0.01)
        if proc.poll() is None:
            proc.kill()
            raise RuntimeError('worker did not exit before deadline')
        out, err = proc.communicate(timeout=2)
        if mode == 'close' and proc.returncode != 0:
            raise RuntimeError('normal close failed: ' + err[-400:])
        if mode == 'kill' and proc.returncode != -signal.SIGKILL:
            raise RuntimeError('SIGKILL did not reap epoll worker')
        if mode == 'oom':
            killed = events(cgroup)['oom_kill'] - before['oom_kill']
            if proc.returncode != -signal.SIGKILL or killed < 1:
                raise RuntimeError(f'no memcg OOM kill: status={proc.returncode} oom_kill={killed} {err[-400:]}')
            if not swap_peak:
                raise RuntimeError('OOM happened without exercising active swap')
        sent = counts[0] - start_traffic
        if sent < 10:
            raise RuntimeError(f'no continuing socket traffic: writes={sent}')
        print(f'{mode}: status={proc.returncode} writes={sent} swap_peak={swap_peak}', flush=True)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.communicate(timeout=2)


def main(rounds):
    with open('/proc/swaps') as f:
        if len(f.readlines()) < 2:
            raise RuntimeError('enable guest swap before running this pressure/teardown test')
    cgroup = '/sys/fs/cgroup/host-socket-epoll-' + str(os.getpid())
    os.mkdir(cgroup)
    try:
        for name, value in (('memory.max', '128M'), ('memory.swap.max', '64M')):
            with open(os.path.join(cgroup, name), 'w') as f:
                f.write(value)
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(('127.0.0.1', 0))
        listener.listen(256)
        stop = threading.Event()
        counts = [0]
        thread = threading.Thread(target=server, args=(listener, stop, counts), daemon=True)
        thread.start()
        try:
            for _ in range(rounds):
                for mode in ('close', 'kill', 'oom'):
                    run(mode, listener.getsockname()[1], cgroup, counts)
            print('HOST_SOCKET_EPOLL_TEARDOWN PASS', flush=True)
        finally:
            stop.set()
            thread.join()
            listener.close()
    finally:
        os.rmdir(cgroup)


if __name__ == '__main__':
    try:
        if len(sys.argv) >= 2 and sys.argv[1] == 'child':
            sys.exit(child(sys.argv[2], int(sys.argv[3]), sys.argv[4]))
        main(int(sys.argv[1]) if len(sys.argv) > 1 else 2)
    except Exception as exc:
        print(f'HOST_SOCKET_EPOLL_TEARDOWN FAIL: {exc}', file=sys.stderr, flush=True)
        sys.exit(1)
