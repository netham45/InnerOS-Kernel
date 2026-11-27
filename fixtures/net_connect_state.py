#!/usr/bin/env python3
"""A non-blocking connect() whose socket is never polled: recv()/send() prove the connection completed, so TCP_INFO must leave SYN_SENT (v16.3).
Same script on native Linux (the reference) and in the LKL guest.  Prints "ok"/"FAIL" lines and NET_CONNECT_STATE_RESULT PASS|FAIL."""
import socket
import sys
import time

TCP_INFO = getattr(socket, 'TCP_INFO', 11)
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail, flush=True)
    if not ok:
        fails += 1


def state(sock):
    return sock.getsockopt(socket.IPPROTO_TCP, TCP_INFO, 8)[0]


def pair():
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(4)
    client = socket.socket()
    client.setblocking(False)
    try:
        client.connect(listener.getsockname())
    except BlockingIOError:
        pass
    server, _ = listener.accept()
    return listener, client, server


def recv_wait(client):
    for _ in range(100):
        try:
            return client.recv(16)
        except BlockingIOError:
            time.sleep(0.02)
    return None


def main():
    # 1. the peer's FIN, read without ever polling the connecting socket
    listener, client, server = pair()
    server.shutdown(socket.SHUT_WR)
    data = recv_wait(client)
    check('recv() == 0 after the peer FIN on a never-polled non-blocking connect', data == b'', repr(data))
    check('TCP_INFO is CLOSE_WAIT (8), not SYN_SENT', state(client) == 8, f'state={state(client)}')
    client.close(), server.close(), listener.close()

    # 2. data, read without polling
    listener, client, server = pair()
    server.send(b'hello')
    data = recv_wait(client)
    check('recv() returns the data of a never-polled non-blocking connect', data == b'hello', repr(data))
    check('TCP_INFO is ESTABLISHED (1)', state(client) == 1, f'state={state(client)}')
    client.close(), server.close(), listener.close()

    # 3. send() on the connecting socket
    listener, client, server = pair()
    time.sleep(0.05)
    try:
        sent = client.send(b'x')
    except BlockingIOError:
        sent = 0
    check('send() on a never-polled non-blocking connect', sent == 1, f'sent={sent}')
    check('TCP_INFO is ESTABLISHED (1) after send', state(client) == 1, f'state={state(client)}')
    client.close(), server.close(), listener.close()
    # 4. a non-blocking TCP connect() is never 0 (Linux: -EINPROGRESS even on loopback, completion by POLLOUT; Wine/Chromium wait for FD_CONNECT otherwise)
    import select
    import errno as errno_module
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(512)
    address = listener.getsockname()
    zero = 0
    other = {}
    bad_so_error = bad_state = 0
    rounds = 3000
    for _ in range(rounds):
        c = socket.socket()
        c.setblocking(False)
        code = c.connect_ex(address)
        if code == 0:
            zero += 1
        elif code != errno_module.EINPROGRESS:
            other[code] = other.get(code, 0) + 1
        poller = select.poll()
        poller.register(c, select.POLLOUT)
        ready = poller.poll(2000)
        if not ready:
            bad_so_error += 1
        else:
            if c.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) != 0:
                bad_so_error += 1
            if state(c) != 1:
                bad_state += 1
        c.close()
        server, _ = listener.accept()
        server.close()
    check(f'non-blocking connect() is never 0 ({rounds} loopback connects)', zero == 0 and not other, f'immediate_0={zero} other={other}')
    check('POLLOUT arrives, SO_ERROR is 0, TCP_INFO is ESTABLISHED after it', bad_so_error == 0 and bad_state == 0, f'bad_so_error={bad_so_error} bad_state={bad_state}')
    listener.close()
    print('NET_CONNECT_STATE_RESULT ' + ('PASS' if not fails else 'FAIL') + f' fails={fails}')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
