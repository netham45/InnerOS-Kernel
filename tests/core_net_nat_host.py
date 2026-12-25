#!/usr/bin/env python3
"""The guest's router (core/net/net_nat.c) between two Linux network namespaces: see tests/core_net_nat_host.c.

Runs unprivileged (a user namespace); needs /dev/net/tun and iproute2.  Usage: tests/core_net_nat_host.py [--asan | --tsan] [--speed] [TEST...]
--speed also prints transfer rates and round-trip times.
"""
import ctypes, errno, fcntl, hashlib, json, os, random, select, socket, struct, subprocess, sys, threading, time, unittest
from contextlib import contextmanager
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/core-net-nat-host'
INC = ['core/include', 'core/host', 'core/dev', 'core/net', 'core/bridge', 'kernel/arch/lkl/include']
SRC = ['tests/core_net_nat_host.c', 'core/net/net_nat.c', 'core/dev/dev_net_nic.c']
HOST, HOST6, GW = '10.99.0.1', '2001:db8:99::1', '10.0.2.2'
libc = ctypes.CDLL(None, use_errno=True)
CLONE_NEWNET = 0x40000000


def sh(*args):
    subprocess.run(args, check=True, capture_output=True)


def setns(fd):
    if libc.setns(fd, CLONE_NEWNET):
        raise OSError(ctypes.get_errno(), 'setns')


class Net:
    """The router between a fresh guest namespace and this one."""

    def __init__(self, *args, v6=False):
        self.host = os.open('/proc/thread-self/ns/net', os.O_RDONLY)
        if libc.unshare(CLONE_NEWNET):
            raise OSError(ctypes.get_errno(), 'unshare')
        self.guest = os.open('/proc/thread-self/ns/net', os.O_RDONLY)
        try:
            tap = os.open('/dev/net/tun', os.O_RDWR)
            fcntl.ioctl(tap, 0x400454ca, struct.pack('16sH22x', b'eth0', 0x2 | 0x1000 | 0x4000))      # IFF_TAP | IFF_NO_PI | IFF_VNET_HDR
            sh('ip', 'link', 'set', 'lo', 'up')
            sh('ip', 'link', 'set', 'eth0', 'address', '02:4c:4b:4c:00:01')
            Path('/proc/sys/net/ipv6/conf/eth0/accept_dad').write_text('0')
            sh('ip', 'link', 'set', 'eth0', 'up')
            sh('ip', 'addr', 'add', '10.0.2.15/24', 'dev', 'eth0')
            sh('ip', 'route', 'add', 'default', 'via', GW)
        finally:
            setns(self.host)
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', TSAN_OPTIONS='halt_on_error=1')
        self.proc = subprocess.Popen([*PREFIX, str(EXE), str(tap), *args], pass_fds=[tap], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env)
        os.close(tap)
        assert self.proc.stdout.readline() == 'up\n'

    @contextmanager
    def inside(self):
        setns(self.guest)
        try:
            yield
        finally:
            setns(self.host)

    def socket(self, *args):
        with self.inside():
            return socket.socket(*args)

    def ask(self, line):
        self.proc.stdin.write(line + '\n')
        self.proc.stdin.flush()
        return self.proc.stdout.readline()

    def stats(self):
        return json.loads(self.ask('stats'))

    def close(self):
        self.proc.stdin.write('quit\n')
        self.proc.stdin.flush()
        last = json.loads(self.proc.stdout.readline())
        code = self.proc.wait(20)
        self.proc.stdin.close(), self.proc.stdout.close()
        os.close(self.guest)
        os.close(self.host)
        return code, last


def listener(address, port=0, family=socket.AF_INET, make=socket.socket):
    s = make(family, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((address, port))
    s.listen(256)
    s.settimeout(20)
    return s


def run(*targets):
    failures = []

    def wrap(fn):
        try:
            fn()
        except BaseException as e:
            failures.append(e)
    threads = [threading.Thread(target=wrap, args=(t,), daemon=True) for t in targets]
    for t in threads:
        t.start()
    for t in threads:
        t.join(60)
        if t.is_alive():
            raise TimeoutError('a transfer hangs')
    if failures:
        raise failures[0]


def send_all(s, data):
    s.sendall(data)
    s.shutdown(socket.SHUT_WR)


def receive(s, digest, slow=0):
    n = 0
    while True:
        b = s.recv(1 << 18)
        if not b:
            return n
        digest.update(b)
        n += len(b)
        if slow:
            time.sleep(slow)


class Router(unittest.TestCase):
    ARGS = ()
    void = False                                        # a driver reset voids requests: nobody gives them back

    def setUp(self):
        self.net = Net(*self.ARGS)
        self.open = []

    def tearDown(self):
        for s in self.open:
            s.close()
        deadline = time.time() + 5
        while ((st := self.net.stats())['tx_live'] and not self.void) or st['mbufs'] or st['posted'] != 256:
            if time.time() > deadline:
                self.fail(f'left behind: {st}')
            time.sleep(.02)
        code, last = self.net.close()
        self.assertEqual((code, last['mbufs']), (0, 0))

    def keep(self, s):
        s.settimeout(20)
        self.open.append(s)
        return s

    def pair(self, family=socket.AF_INET, address=HOST):
        l = self.keep(listener(address, family=family))
        c = self.keep(self.net.socket(family, socket.SOCK_STREAM))
        c.connect(l.getsockname()[:2])
        s, peer = l.accept()
        return c, self.keep(s), peer

    def exchange(self, a, b, size, slow=0):
        data = random.randbytes(size)
        want = hashlib.sha256(data).digest()
        for x, y in ((a, b), (b, a)):
            h = hashlib.sha256()
            got = []
            t = time.time()
            run(lambda: send_all(x, data), lambda: got.append(receive(y, h, slow)))
            t = time.time() - t
            self.assertEqual(got, [size])
            self.assertEqual(h.digest(), want)
            if SPEED:
                print(f'{self.id()}: {"guest to host" if x is a else "host to guest"} {size / t / 1e6:.0f} MB/s', file=sys.stderr)

    def wait_live(self, n):
        deadline = time.time() + 10
        while self.net.stats()['live'] != n:
            self.assertLess(time.time(), deadline, self.net.stats())
            time.sleep(.02)

    # ---- TCP ----

    def test_bulk_both_ways(self):
        c, s, _ = self.pair()
        self.exchange(c, s, 200_000_000 if SPEED else 40_000_000)
        c.close(), s.close()
        self.wait_live(self.raw())

    def raw(self):
        return 0

    def test_full_duplex(self):
        c, s, _ = self.pair()
        a, b = random.randbytes(20_000_000), random.randbytes(20_000_000)
        ha, hb = hashlib.sha256(), hashlib.sha256()
        run(lambda: send_all(c, a), lambda: send_all(s, b), lambda: receive(s, ha), lambda: receive(c, hb))
        self.assertEqual((ha.digest(), hb.digest()), (hashlib.sha256(a).digest(), hashlib.sha256(b).digest()))

    def test_many_connections(self):
        l = self.keep(listener(HOST))
        stop = []

        def serve(s):
            with s:
                while b := s.recv(65536):
                    s.sendall(b)

        def accept():
            while not stop:
                try:
                    s = l.accept()[0]
                except TimeoutError:
                    return
                except OSError:
                    return
                s.settimeout(20)
                threading.Thread(target=serve, args=(s,), daemon=True).start()
        threading.Thread(target=accept, daemon=True).start()

        def client(seed):
            r = random.Random(seed)
            for _ in range(4):
                with self.net_socket() as c:
                    c.settimeout(20)
                    c.connect(l.getsockname())
                    data = r.randbytes(r.choice((1, 100, 1460, 5000, 200_000)))
                    out = bytearray()
                    run(lambda: send_all(c, data), lambda: out.extend(self.drain(c)))
                    self.assertEqual(bytes(out), data)
        self.pool = [self.net.socket(socket.AF_INET, socket.SOCK_STREAM) for _ in range(400)]
        run(*[lambda i=i: client(i) for i in range(100)])
        stop.append(1)
        self.wait_live(0)

    def net_socket(self):
        return self.pool.pop()

    @staticmethod
    def drain(c):
        out = bytearray()
        while b := c.recv(65536):
            out += b
        return out

    def test_latency_of_small_messages(self):
        c, s, _ = self.pair()
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        t = time.time()
        for i in range(500):
            c.sendall(b'%4d' % i)
            self.assertEqual(s.recv(64), b'%4d' % i)
            s.sendall(b'%4d' % i)
            self.assertEqual(c.recv(64), b'%4d' % i)
        self.assertLess(time.time() - t, 2)

    # What a round trip wakes once everything between the two programs has gone to sleep: the worker for the question and for the answer.
    WAKES = 2.2, .1

    def round_trips(self, kind, ask, answer, back, pause=.002):
        def serve():
            for _ in range(n):
                got = answer()
                time.sleep(pause)
                got()
        n, times = 300, []
        t = threading.Thread(target=serve, daemon=True)
        t.start()
        for i in range(n):
            if i == 50:
                before = self.net.stats()
            time.sleep(pause)
            start = time.perf_counter()
            ask(), back()
            times.append(time.perf_counter() - start - pause)
        after = self.net.stats()
        t.join()
        worker, pump = ((after[k] - before[k]) / (n - 50) for k in ('worker_wakes', 'pump_wakes'))
        if SPEED:
            times = sorted(times[50:])
            print(f'{self.id()}: {kind} {worker:.2f} worker and {pump:.2f} interrupt thread wakes a round trip, '
                  f'median {times[len(times) // 2] * 1e6:.0f} us, 90 % {times[len(times) * 9 // 10] * 1e6:.0f} us', file=sys.stderr)
        self.assertGreater(worker, 1)                   # or nothing was counted
        self.assertLessEqual(worker, self.WAKES[0])
        self.assertLessEqual(pump, self.WAKES[1])

    def test_wakes_of_a_round_trip(self):
        c, s, _ = self.pair()
        for x in (c, s):
            x.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.round_trips('TCP', lambda: c.sendall(b'x' * 64), lambda: s.recv(64) and (lambda: s.sendall(b'y' * 64)), lambda: c.recv(64))
        s = self.keep(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        s.bind((HOST, 0))
        c = self.keep(self.net.socket(socket.AF_INET, socket.SOCK_DGRAM))
        c.connect(s.getsockname())

        def answer():
            data, peer = s.recvfrom(64)
            return lambda: s.sendto(data, peer)
        self.round_trips('UDP', lambda: c.send(b'x' * 64), answer, lambda: c.recv(64))

    def test_refused(self):
        l = listener(HOST)
        address = l.getsockname()
        l.close()
        with self.net.socket(socket.AF_INET, socket.SOCK_STREAM) as c:
            c.settimeout(5)
            self.assertRaises(ConnectionRefusedError, c.connect, address)

    def test_no_route(self):
        with self.net.socket(socket.AF_INET, socket.SOCK_STREAM) as c:
            c.settimeout(5)
            with self.assertRaises(OSError) as e:
                c.connect(('192.0.2.1', 80))
            self.assertIn(e.exception.errno, (errno.ENETUNREACH, errno.EHOSTUNREACH))

    def test_reset_from_either_side(self):
        for guest in (True, False):
            c, s, _ = self.pair()
            a, b = (c, s) if guest else (s, c)
            a.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            a.close()
            self.assertRaises(ConnectionResetError, b.recv, 1)
        self.wait_live(0)

    def test_half_close(self):
        c, s, _ = self.pair()
        c.sendall(b'question')
        c.shutdown(socket.SHUT_WR)
        self.assertEqual(self.drain(s), b'question')
        time.sleep(.3)
        s.sendall(b'answer')
        s.close()
        self.assertEqual(self.drain(c), b'answer')

    def test_slow_reader_holds_the_sender(self):
        c, s, _ = self.pair()
        s.setblocking(False)
        sent = 0
        block = random.randbytes(1 << 16)
        idle = time.time() + 1
        while time.time() < idle:                       # until nothing goes out any more
            try:
                sent += s.send(block)
                idle = time.time() + 1
            except BlockingIOError:
                time.sleep(.01)
        self.assertLess(sent, 40_000_000)
        s.settimeout(20)
        got = []
        run(lambda: s.shutdown(socket.SHUT_WR), lambda: got.append(len(self.drain(c))))
        self.assertEqual(got, [sent])

    def test_the_other_reader_is_slow(self):
        c, s, _ = self.pair()
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
        data = random.randbytes(3_000_000)
        h = hashlib.sha256()
        run(lambda: send_all(c, data), lambda: receive(s, h, .001))
        self.assertEqual(h.digest(), hashlib.sha256(data).digest())

    def test_the_hosts_loopback_is_out_of_reach(self):
        inner = self.keep(listener('127.0.0.1'))
        port = inner.getsockname()[1]
        with self.net.inside():
            sh('ip', 'route', 'add', '0.0.0.0/8', 'via', GW)
        for address in (GW, '10.0.2.3', '0.1.2.3'):
            with self.net.socket(socket.AF_INET, socket.SOCK_STREAM) as c:
                c.settimeout(3)
                self.assertRaises(OSError, c.connect, (address, port))
        # raw segments, whatever the guest's own kernel thinks of them
        with self.net.inside():
            raw = self.keep(socket.socket(socket.AF_PACKET, socket.SOCK_RAW, 0))
            raw.bind(('eth0', 0))
        for dst in ('127.0.0.1', '127.1.2.3', '0.0.0.0', '10.0.2.2', '224.0.0.1', '255.255.255.255'):
            tcp = struct.pack('!HHIIBBHHH', 4444, port, 1, 0, 0x50, 2, 65535, 0, 0)
            ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 40, 0, 0, 64, 6, 0, bytes([10, 0, 2, 15]), socket.inet_aton(dst))
            raw.send(bytes.fromhex('52550a000202') + bytes.fromhex('024c4b4c0001') + b'\x08\x00' + ip + tcp)
        inner.settimeout(.5)
        self.assertRaises(TimeoutError, inner.accept)

    # ---- UDP and ICMP ----

    def test_datagrams(self):
        s = self.keep(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        s.bind((HOST, 0))
        c = self.keep(self.net.socket(socket.AF_INET, socket.SOCK_DGRAM))
        for size in (0, 1, 1000, 1472, 1473, 3000, 9000, 40000, 65507):
            data = random.randbytes(size)
            c.sendto(data, s.getsockname())
            got, peer = s.recvfrom(70000)
            self.assertEqual(got, data)
            s.sendto(data, peer)
            got, back = c.recvfrom(70000)
            self.assertEqual((got, back), (data, s.getsockname()))

    def test_datagrams_that_never_become_whole(self):
        with self.net.inside():
            raw = self.keep(socket.socket(socket.AF_PACKET, socket.SOCK_RAW, 0))
            raw.bind(('eth0', 0))

        def fragment(ident, offset, more):
            ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 100, ident, more << 13 | offset // 8, 64, 17, 0, bytes([10, 0, 2, 15]), socket.inet_aton(HOST))
            raw.send(bytes.fromhex('52550a000202') + bytes.fromhex('024c4b4c0001') + b'\x08\x00' + ip + bytes(80))
        for ident in range(1, 8):                       # more than are put together at a time
            fragment(ident, 0, 1)
        fragment(7, 160, 1)                             # not the next one
        fragment(99, 80, 0)                             # of a datagram nobody has begun
        fragment(6, 0, 1)                               # begun again
        # tearDown: every request goes back to the guest, the last ones after a second

    def test_a_window_shut_over_lost_data(self):
        """A guest that says "window 0" because it had to drop data, and keeps silent about an empty probe, as Linux 6.12 does."""
        me, port = '10.0.2.16', 4321                    # not the namespace's own address, or its stack would answer too
        with self.net.inside():
            raw = self.keep(socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(0x800)))
            raw.bind(('eth0', 0x800))
        l = self.keep(listener(HOST))
        data = random.randbytes(200_000)

        def tell(flags, seq, ack, window, options=b''):
            tcp = struct.pack('!HHIIBBHHH', port, l.getsockname()[1], seq, ack, (20 + len(options)) << 2, flags, window, 0, 0) + options
            ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(tcp), 1, 0, 64, 6, 0, socket.inet_aton(me), socket.inet_aton(HOST))
            raw.send(bytes.fromhex('52550a000202') + bytes.fromhex('024c4b4c0001') + b'\x08\x00' + ip + tcp)

        def hear(seconds=5):
            deadline = time.time() + seconds
            while time.time() < deadline:
                raw.settimeout(max(deadline - time.time(), .001))
                try:
                    f = raw.recv(70000)
                except TimeoutError:
                    break
                if f[30:34] == socket.inet_aton(me) and f[23] == 6:
                    return struct.unpack_from('!I', f, 38)[0], f[34 + (f[46] >> 4) * 4:14 + struct.unpack_from('!H', f, 16)[0]]
            self.fail('silence')
        tell(2, 1000, 0, 30000, struct.pack('!BBH', 2, 4, 1460))
        first = hear()[0] + 1
        tell(16, 1001, first, 30000)
        s = self.keep(l.accept()[0])
        s.sendall(data)
        got = b''
        while len(got) < 5000:
            seq, part = hear()
            got += part if seq == first + len(got) & 0xffffffff else b''
        got = got[:3000]                                # the rest was dropped
        tell(16, 1001, first + len(got) & 0xffffffff, 0)
        while True:
            seq, part = hear()
            if part and seq == first + len(got) & 0xffffffff and len(part) <= 1460:
                break                                   # data, for which it has room by now
        while True:
            if seq == first + len(got) & 0xffffffff:
                got += part
            tell(16, 1001, first + len(got) & 0xffffffff, 30000)
            if len(got) >= len(data):
                break
            seq, part = hear()
        self.assertEqual(got, data)
        tell(4, 1001, 0, 0)

    def test_one_host_port_per_guest_port(self):
        a, b = (self.keep(socket.socket(socket.AF_INET, socket.SOCK_DGRAM)) for _ in range(2))
        a.bind((HOST, 0)), b.bind((HOST, 0))
        c = self.keep(self.net.socket(socket.AF_INET, socket.SOCK_DGRAM))
        c.sendto(b'x', a.getsockname())
        peer = a.recvfrom(10)[1]
        c.sendto(b'y', b.getsockname())
        self.assertEqual(b.recvfrom(10)[1], peer)
        b.sendto(b'stranger', peer)
        self.assertEqual(c.recvfrom(10), (b'stranger', b.getsockname()))

    def test_port_unreachable(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind((HOST, 0))
            address = s.getsockname()
        c = self.keep(self.net.socket(socket.AF_INET, socket.SOCK_DGRAM))
        with self.net.inside():
            subprocess.run(['ping', '-c1', '-W2', HOST], capture_output=True)      # opens the raw socket that hears errors
        c.connect(address)
        c.send(b'anyone?')
        self.assertRaises(ConnectionRefusedError, c.recv, 10)

    def test_ping(self):
        with self.net.inside():
            for args in ((GW,), (HOST,), (HOST, '-s', '1472')):
                r = subprocess.run(['ping', '-c2', '-i', '.2', '-W2', *args], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stdout)
            r = subprocess.run(['ping', '-c1', '-W2', '-t1', HOST], capture_output=True, text=True)
            self.assertIn('exceeded', r.stdout)

    # ---- into the guest ----

    def test_a_listening_port_is_the_hosts_too(self):
        with self.net.inside():
            l = self.keep(listener('0.0.0.0', 8123))
        self.net.ask('open tcp 8123')
        for _ in range(3):
            deadline = time.time() + 5
            while True:
                s = socket.socket()
                try:
                    s.connect((HOST, 8123))
                    break
                except ConnectionRefusedError:
                    self.assertLess(time.time(), deadline)
                    time.sleep(.02)
            c, peer = l.accept()
            self.assertEqual(peer, s.getsockname())
            self.exchange(self.keep(c), self.keep(s), 3_000_000)
        s = self.keep(socket.create_connection(('127.0.0.1', 8123)))
        c, peer = l.accept()
        self.keep(c)
        self.assertEqual(peer[0], GW)
        self.net.ask('close tcp 8123')
        time.sleep(.2)
        self.assertRaises(ConnectionRefusedError, socket.create_connection, (HOST, 8123))

    def test_nobody_answers_in_the_guest(self):
        self.net.ask('open tcp 8124')
        time.sleep(.2)
        s = self.keep(socket.create_connection((HOST, 8124)))
        self.assertRaises(ConnectionResetError, s.recv, 1)

    def test_a_datagram_port_is_the_hosts_too(self):
        l = self.keep(self.net.socket(socket.AF_INET, socket.SOCK_DGRAM))
        l.bind(('0.0.0.0', 8125))
        self.net.ask('open udp 8125')
        time.sleep(.2)
        s = self.keep(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        s.bind((HOST, 0))
        s.sendto(b'hello', (HOST, 8125))
        got, peer = l.recvfrom(10)
        self.assertEqual((got, peer), (b'hello', s.getsockname()))
        l.sendto(b'there', peer)
        self.assertEqual(s.recvfrom(10), (b'there', (HOST, 8125)))

    def test_multicast(self):
        l = self.keep(self.net.socket(socket.AF_INET, socket.SOCK_DGRAM))
        l.bind(('0.0.0.0', 8126))
        l.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton('239.1.2.3') + socket.inet_aton('10.0.2.15'))
        self.net.ask('open udp 8126')
        time.sleep(.5)
        s = self.keep(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(HOST))
        s.sendto(b'group', ('239.1.2.3', 8126))
        self.assertEqual(l.recvfrom(10)[0], b'group')

    def test_ipv6(self):
        deadline = time.time() + 8
        while True:                                     # the router advertises once the host has a route
            with self.net.inside():
                out = subprocess.run(['ip', '-6', 'addr', 'show', 'dev', 'eth0', 'scope', 'global'], capture_output=True, text=True).stdout
                route = subprocess.run(['ip', '-6', 'route', 'show', 'default'], capture_output=True, text=True).stdout
            if 'fd4c:4b4c:0:2:' in out and route and 'tentative' not in out:
                break
            self.assertLess(time.time(), deadline, out + route)
            time.sleep(.1)
        c, s, _ = self.pair(socket.AF_INET6, HOST6)
        self.exchange(c, s, 5_000_000)
        u = self.keep(socket.socket(socket.AF_INET6, socket.SOCK_DGRAM))
        u.bind((HOST6, 0))
        g = self.keep(self.net.socket(socket.AF_INET6, socket.SOCK_DGRAM))
        for size in (10, 1452, 5000):
            data = random.randbytes(size)
            g.sendto(data, u.getsockname()[:2])
            got, peer = u.recvfrom(9000)
            self.assertEqual(got, data)
            u.sendto(data, peer)
            self.assertEqual(g.recvfrom(9000)[0], data)
        with self.net.inside():
            c = self.keep(socket.socket(socket.AF_INET6, socket.SOCK_STREAM))
            c.settimeout(3)
            sh('ip', '-6', 'route', 'add', '::/96', 'via', 'fd4c:4b4c:0:2::2')
        port = self.keep(listener('::1', family=socket.AF_INET6)).getsockname()[1]
        self.assertRaises(OSError, c.connect, ('::2', port))

    def test_driver_reset(self):
        self.void = True
        c, s, _ = self.pair()
        for _ in range(20):
            c.sendall(b'x' * 100_000)
            self.net.ask('reset')
            got = 0
            while got < 100_000:
                got += len(s.recv(100_000))


class Lossy(Router):
    """Every 50th frame with data to the guest is lost on the way."""
    ARGS = ('drop=50',)

    def test_bulk_both_ways(self):
        c, s, _ = self.pair()
        self.exchange(c, s, 5_000_000)
        self.assertGreater(self.net.stats()['dropped'], 0)

    for name in [n for n in dir(Router) if n.startswith('test_') and n not in ('test_bulk_both_ways', 'test_many_connections', 'test_full_duplex')]:
        locals()[name] = None


class Pump(Router):
    """Every completion wakes the interrupt thread, as before the router took the guest's interrupts itself: the measure for it."""
    ARGS = ('pump=1',)
    WAKES = 9, 9

    for name in [n for n in dir(Router) if n.startswith('test_') and n != 'test_wakes_of_a_round_trip']:
        locals()[name] = None


class Merged(Router):
    """net.merge_loopback=1: the router's own address stands for the host's loopback."""
    ARGS = ('merge=1',)

    def test_the_hosts_loopback_answers(self):
        for address, family, inside in ((GW, socket.AF_INET, '127.0.0.1'), ('10.0.2.3', socket.AF_INET6, '::1')):
            l = self.keep(listener(inside, family=family))
            c = self.keep(self.net.socket(socket.AF_INET, socket.SOCK_STREAM))
            c.connect((address, l.getsockname()[1]))
            self.exchange(c, self.keep(l.accept()[0]), 100_000)

    def test_the_hosts_loopback_answers_datagrams(self):
        s = self.keep(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        s.settimeout(5)
        s.bind(('127.0.0.1', 0))
        c = self.keep(self.net.socket(socket.AF_INET, socket.SOCK_DGRAM))
        c.settimeout(5)
        c.connect((GW, s.getsockname()[1]))
        c.send(b'hello')
        data, peer = s.recvfrom(100)
        s.sendto(data[::-1], peer)
        self.assertEqual(c.recv(100), b'olleh')

    for name in [n for n in dir(Router) if n.startswith('test_')]:
        locals()[name] = None


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    flags = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if '--asan' in sys.argv else ['-fsanitize=thread'] if '--tsan' in sys.argv else []
    exe = OUT / ('nat' + ('-asan' if '--asan' in sys.argv else '-tsan' if '--tsan' in sys.argv else ''))
    subprocess.run(['gcc', '-std=gnu11', '-O2', '-g', '-pthread', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', *flags, *sum((['-I', str(ROOT / i)] for i in INC), []),
                    *[str(ROOT / s) for s in SRC], '-o', str(exe)], check=True)
    return exe


if __name__ == '__main__':
    if os.environ.get('NAT_HOST_NS') != '1':
        os.environ['NAT_HOST_EXE'] = str(build())
        os.environ['NAT_HOST_NS'] = '1'
        os.execvp('unshare', ['unshare', '-Urn', sys.executable, *sys.argv])
    EXE = os.environ['NAT_HOST_EXE']
    SPEED = '--speed' in sys.argv
    PREFIX = ['setarch', '-R'] if '--tsan' in sys.argv else []
    sh('ip', 'link', 'set', 'lo', 'up')
    sh('ip', 'link', 'add', 'dummy0', 'type', 'dummy')
    sh('ip', 'link', 'set', 'dummy0', 'up')
    sh('ip', 'addr', 'add', HOST + '/24', 'dev', 'dummy0')
    sh('ip', '-6', 'addr', 'add', HOST6 + '/64', 'dev', 'dummy0', 'nodad')
    sh('ip', '-6', 'route', 'add', 'default', 'dev', 'dummy0')
    sh('ip', 'route', 'add', 'unreachable', '192.0.2.0/24')
    sh('ip', 'route', 'add', '224.0.0.0/4', 'dev', 'dummy0')
    Path('/proc/sys/net/ipv4/ping_group_range').write_text('0 0')
    unittest.main(argv=[sys.argv[0], *[a for a in sys.argv[1:] if a not in ('--asan', '--tsan', '--speed')]])
