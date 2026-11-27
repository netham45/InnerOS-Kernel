#!/usr/bin/env python3
"""A peer that reads a little and closes in the middle of a big transfer must make the sender fail with a ConnectionError (python test_asyncio test_sendfile_close_peer_in_the_middle_of_receiving).
Three senders: os.sendfile() in a loop, socket.sendfile() and sendall() of a big buffer, each to a TCP peer that reads 4 KiB and closes.  Same script on native Linux (the reference) and in the LKL guest.
Prints "ok"/"FAIL" lines and NET_SENDFILE_PEER_CLOSE_RESULT PASS|FAIL."""
import os
import socket
import sys
import tempfile
import threading
import time

SIZE = 64 * 1024 * 1024
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail, flush=True)
    if not ok:
        fails += 1


def peer_that_closes(listener):
    conn, _ = listener.accept()
    conn.recv(4096)
    conn.close()


def run(name, sender):
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(1)
    thread = threading.Thread(target=peer_that_closes, args=(listener,), daemon=True)
    thread.start()
    client = socket.socket()
    client.connect(listener.getsockname())
    signal_ignored = True
    start = time.monotonic()
    error = None
    try:
        sender(client)
    except ConnectionError as e:
        error = type(e).__name__
    except OSError as e:
        error = 'OSError errno=%d' % e.errno
    elapsed = time.monotonic() - start
    check(f'{name}: the sender fails with a ConnectionError', error is not None and error != 'OSError' and error.startswith(('Connection', 'Broken')), f'error={error} elapsed={elapsed:.2f}s')
    client.close()
    listener.close()
    thread.join(5)


def main():
    import signal
    signal.signal(signal.SIGPIPE, signal.SIG_IGN)
    with tempfile.TemporaryFile() as f:
        f.truncate(SIZE)
        fd = f.fileno()

        def loop_sendfile(sock):
            offset = 0
            while offset < SIZE:
                offset += os.sendfile(sock.fileno(), fd, offset, 1 << 20)

        run('os.sendfile loop', loop_sendfile)
        run('socket.sendfile', lambda sock: sock.sendfile(f))
        run('sendall', lambda sock: sock.sendall(b'x' * SIZE))
    print('NET_SENDFILE_PEER_CLOSE_RESULT ' + ('PASS' if not fails else 'FAIL') + f' fails={fails}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
