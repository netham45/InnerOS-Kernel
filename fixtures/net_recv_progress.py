#!/usr/bin/env python3
"""Blocking socket syscalls must make progress or fail, never spin: recv(MSG_ERRQUEUE) with unread data pending (the LTP recv01 livelock), blocking
accept/recv/send completing with a delayed peer, and a signal ending a blocked recv.  Every case runs in a forked child under alarm() so a hang is a FAIL.
Runs unchanged on native Linux (the reference) and in the LKL guest.  Prints one "ok"/"FAIL" line per check and NET_RECV_PROGRESS_RESULT PASS|FAIL."""
import errno
import os
import signal
import socket
import sys
import threading
import time

FAILS = 0


def report(name, passed, detail=''):
    global FAILS
    FAILS += 0 if passed else 1
    print(('ok   ' if passed else 'FAIL ') + name + (' ' + detail if detail else ''), flush=True)


def child(name, body, seconds=20):
    """Run body() in a forked child; body returns (passed, detail).  alarm turns a wedge into SIGALRM -> FAIL."""
    pid = os.fork()
    if pid == 0:
        signal.alarm(seconds)
        try:
            passed, detail = body()
            os._exit(0 if passed else 1)
        except BaseException as error:  # noqa: BLE001
            sys.stderr.write(f'{name}: {error!r}\n')
            os._exit(2)
    _, status = os.waitpid(pid, 0)
    if os.WIFSIGNALED(status):
        report(name, False, f'killed by signal {os.WTERMSIG(status)} (hang)')
    else:
        report(name, os.WEXITSTATUS(status) == 0, f'exit={os.WEXITSTATUS(status)}')


def tcp_pair():
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(8)
    client = socket.socket()
    client.connect(listener.getsockname())
    server, _ = listener.accept()
    return listener, client, server


def tcp_errqueue():
    _, client, server = tcp_pair()
    server.sendall(b'hoser\n')
    time.sleep(0.2)  # unread data pending: the socket is readable
    try:
        client.recv(1024, socket.MSG_ERRQUEUE)
    except OSError as error:
        return error.errno in (errno.EAGAIN, errno.EINVAL, errno.EOPNOTSUPP, errno.ENOMSG), f'errno={error.errno}'
    return False, 'returned data'


def udp_errqueue():
    a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    a.bind(('127.0.0.1', 0))
    b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    b.sendto(b'x', a.getsockname())
    time.sleep(0.2)
    try:
        a.recv(64, socket.MSG_ERRQUEUE)
    except OSError as error:
        return error.errno in (errno.EAGAIN, errno.EINVAL, errno.ENOMSG), f'errno={error.errno}'
    return False, 'returned data'


def oob_without_data():
    _, client, server = tcp_pair()
    server.sendall(b'hoser\n')
    time.sleep(0.2)
    try:
        client.recv(64, socket.MSG_OOB)
    except OSError as error:
        return error.errno in (errno.EINVAL, errno.EAGAIN), f'errno={error.errno}'
    return False, 'returned data'


def blocking_accept():
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(1)
    address = listener.getsockname()
    threading.Timer(0.5, lambda: socket.create_connection(address).close()).start()
    connection, _ = listener.accept()
    return True, 'accepted'


def blocking_recv():
    _, client, server = tcp_pair()
    threading.Timer(0.5, lambda: server.sendall(b'late')).start()
    return client.recv(16) == b'late', 'late data'

def waitall_split_write():
    peer = os.environ.get('NET_WAITALL_PEER')
    if peer:
        client = socket.create_connection((peer, 52139))
        ping = socket.create_connection((peer, 52139))
        if client.recv(2, socket.MSG_PEEK) != b'ab':
            return False, 'external sender did not deliver the first fragment'
    else:
        _, client, server = tcp_pair()
        _, ping, pong = tcp_pair()
        server.sendall(b'ab')
    received = []
    started = threading.Event()

    def reader():
        started.set()
        received.append(client.recv(4, socket.MSG_WAITALL))

    thread = threading.Thread(target=reader)
    thread.start()
    started.wait()
    time.sleep(0.05)
    # An external sender guarantees the second fragment arrives even if the
    # native worker blocks. The other hosted socket should answer beforehand.
    start = time.monotonic()
    if peer:
        ping.sendall(b'x')
    else:
        pong.sendall(b'x')
    ping.settimeout(2)
    live = ping.recv(1) == b'x'
    elapsed = time.monotonic() - start
    if peer:
        print(f'WAITALL_OTHER_SOCKET_S={elapsed:.6f}', flush=True)
    if not peer:
        server.sendall(b'cd')
    thread.join(2)
    return live and received == [b'abcd'] and (not peer or elapsed < 0.25), (
        f'other socket live={live}, latency={elapsed:.3f}s, WAITALL={received}')


def split_server(bind):
    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind((bind, 52139))
        listener.listen(2)
        print('ready', flush=True)
        with listener.accept()[0] as data, listener.accept()[0] as ping:
            data.sendall(b'ab')

            def answer():
                if ping.recv(1) == b'x':
                    ping.sendall(b'x')

            thread = threading.Thread(target=answer)
            thread.start()
            time.sleep(0.55)
            data.sendall(b'cd')
            thread.join(2)




def waitall_nonblocking():
    _, client, server = tcp_pair()
    server.sendall(b'ab')
    client.setblocking(False)
    data = client.recv(4, socket.MSG_WAITALL)
    return data == b'ab', f'partial={data!r}'


def waitall_peek():
    _, client, server = tcp_pair()
    server.sendall(b'ab')
    threading.Timer(0.2, lambda: server.sendall(b'cd')).start()
    data = client.recv(4, socket.MSG_WAITALL | socket.MSG_PEEK)
    consumed = client.recv(4, socket.MSG_WAITALL)
    return data == consumed == b'abcd', f'peek={data!r}, consumed={consumed!r}'



def blocking_send():
    _, client, server = tcp_pair()
    total = 8 << 20
    received = []

    def drain():
        time.sleep(0.5)
        count = 0
        while count < total:
            chunk = client.recv(1 << 16)
            if not chunk:
                break
            count += len(chunk)
        received.append(count)

    thread = threading.Thread(target=drain)
    thread.start()
    server.sendall(b'z' * total)  # fills the send buffer: blocks until the reader drains
    thread.join()
    return received == [total], f'received={received}'


def signal_interrupts_recv():
    _, client, _server = tcp_pair()
    def stop(*_):  # a handler that raises: PEP 475 would otherwise retry the interrupted recv
        raise TimeoutError('interrupted')
    signal.signal(signal.SIGUSR1, stop)
    threading.Timer(0.5, lambda: os.kill(os.getpid(), signal.SIGUSR1)).start()
    try:
        client.recv(16)
    except TimeoutError:
        return True, 'EINTR delivered'
    return False, 'recv returned'


def main():
    child('recv MSG_ERRQUEUE on a readable TCP socket returns, not spins', tcp_errqueue)
    child('recv MSG_ERRQUEUE on a readable UDP socket returns', udp_errqueue)
    child('recv MSG_OOB on TCP without urgent data returns', oob_without_data)
    child('blocking accept completes with a late peer', blocking_accept)
    child('blocking recv completes with late data', blocking_recv)
    child('split-write WAITALL leaves the other socket live', waitall_split_write, 4)
    child('nonblocking WAITALL returns partial data', waitall_nonblocking, 4)
    child('WAITALL PEEK waits for the second write without consuming', waitall_peek, 4)
    child('blocking send of 8 MiB completes while the peer drains', blocking_send, 60)
    child('a signal ends a blocked recv', signal_interrupts_recv)
    print('NET_RECV_PROGRESS_RESULT ' + ('PASS' if not FAILS else 'FAIL') + f' fails={FAILS}')
    return 1 if FAILS else 0


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'split-server':
        split_server(sys.argv[2])
    elif len(sys.argv) == 3 and sys.argv[1] == 'split-client':
        os.environ['NET_WAITALL_PEER'] = sys.argv[2]
        child('split-write WAITALL leaves the other socket live', waitall_split_write, 4)
        sys.exit(1 if FAILS else 0)
    else:
        sys.exit(main())
