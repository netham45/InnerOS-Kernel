#!/usr/bin/env python3
"""Model of the guest's lazy recv pinning (kernel/arch/lkl/kernel/host_socket.c host_recvmsg_impl, host_pin_io, host_unpin_written).

A stream recv pins a prefix of the user buffer (4 pages), asks the host to fill it, and pins the rest only when the prefix filled completely; only the pages the host wrote into are
dirtied, the others are released clean; the iterator is advanced past a finished chunk before the next pin.  The model replays the C control flow over random buffers (page offset,
length, single or two-segment iovec), random data arrival and MSG_WAITALL, and checks against an oracle:

  - the bytes land at buffer offsets 0 .. received-1, in order (an iterator not advanced past a finished chunk would overwrite chunk 1);
  - the dirty pages are exactly the pages that contain written bytes (never a page the host did not touch);
  - every pin is released exactly once;
  - a recv that fits in the prefix never pins more than the prefix's pages (the whole point: the median recv moves ~3 KiB into a 64 KiB buffer).
"""
import random

PAGE = 4096
PREFIX = 4 * PAGE
MAX_IOV = 1024


class Buffer:
    """A user iovec: segments of (address, length); the iterator position is `pos` bytes from the start."""

    def __init__(self, segs):
        self.segs = segs
        self.total = sum(l for _, l in segs)

    def pieces(self, pos, maxlen, maxpages):
        """iov_iter_extract_pages from `pos`: per segment, per page: (address, length), at most maxlen bytes and maxpages pages."""
        out = []
        skip, left = pos, maxlen
        for addr, length in self.segs:
            if skip >= length:
                skip -= length
                continue
            a, n = addr + skip, length - skip
            skip = 0
            while n and left and len(out) < maxpages:
                take = min(n, left, PAGE - (a % PAGE))
                out.append((a, take))
                a += take
                n -= take
                left -= take
            if left == 0 or len(out) >= maxpages:
                break
        return out


class Pin:
    def __init__(self, pieces):
        self.iov = [list(p) for p in pieces]            # as pinned, never modified
        self.work = [list(p) for p in pieces]           # the request's copy, consumed as bytes arrive
        self.length = sum(l for _, l in pieces)
        self.pages = [a // PAGE for a, _ in pieces]


def run(seed, mode='lazy', waitall=False):
    rng = random.Random(seed)
    off = rng.randrange(0, PAGE)
    length = rng.choice([1, 100, 3000, PAGE, PREFIX - 1, PREFIX, PREFIX + 1, 3 * PREFIX + 123, 64 * 1024, 200 * 1024])
    if rng.random() < 0.3:                                # two segments, the second starting mid-page
        cut = rng.randrange(1, length) if length > 1 else 1
        segs = [(0x10000000 + off, cut), (0x20000000 + rng.randrange(0, PAGE), length - cut)] if length > 1 else [(0x10000000 + off, 1)]
    else:
        segs = [(0x10000000 + off, length)]
    buf = Buffer(segs)
    total = buf.total
    # what the host has queued, in the order of the calls: each call finds `avail` bytes (0 = EAGAIN)
    schedule = [rng.choice([0, 1, 700, 2896, PREFIX, PREFIX + 5000, 70000]) for _ in range(rng.randrange(1, 6))]

    refs = {}                                             # pinned page -> reference count
    dirty = set()
    placed = []                                           # (address, length) in delivery order

    def do_pin(pos, maxlen):
        first_pieces = buf.pieces(pos, maxlen, MAX_IOV)
        if not first_pieces:
            return None
        pin = Pin(first_pieces)
        for p in pin.pages:
            refs[p] = refs.get(p, 0) + 1
        return pin

    def unpin(pin, nwritten, all_dirty=False):
        touched, left = 0, nwritten
        while touched < len(pin.iov) and left:
            left -= min(left, pin.iov[touched][1])
            touched += 1
        if all_dirty:
            touched = len(pin.iov)
        for i, p in enumerate(pin.pages):
            refs[p] -= 1
            if i < touched:
                dirty.add(p)

    lazy = mode != 'whole'
    first = min(total, PREFIX) if lazy else total
    pin = do_pin(0, first)
    first_pages = len(pin.pages)
    received, chunk_start, calls, result = 0, 0, 0, 0
    pos_advanced = 0
    while True:
        if lazy and not pin.work and received < total:
            unpin(pin, pin.length, all_dirty=False)
            if mode != 'noadvance':
                pos_advanced += received - chunk_start
            chunk_start = received
            pin = do_pin(pos_advanced, total - received)
            assert pin is not None
        avail = schedule[calls] if calls < len(schedule) else 0
        calls += 1
        request_len = pin.length - (received - chunk_start)
        n = min(avail, request_len)
        if n > 0:
            # the host fills the work iov from its front
            left = n
            while left:
                addr, ln = pin.work[0]
                take = min(left, ln)
                placed.append((addr, take))
                if take == ln:
                    pin.work.pop(0)
                else:
                    pin.work[0] = [addr + take, ln - take]
                left -= take
            received += n
            if lazy and not waitall and not pin.work and received < total:
                continue
            if not waitall or received >= total:
                break
            continue
        break                                             # EAGAIN: a stream recv with bytes returns them; nothing received returns EAGAIN
    tail_written = received - chunk_start if received else 0
    unpin(pin, tail_written, all_dirty=(mode == 'dirty_all'))

    # ---- oracle
    def merged(ranges):
        out = []
        for a, n in ranges:
            if n == 0:
                continue
            if out and out[-1][0] + out[-1][1] == a:
                out[-1] = (out[-1][0], out[-1][1] + n)
            else:
                out.append((a, n))
        return out

    expected, left = [], received
    for addr, ln in segs:
        take = min(ln, left)
        expected.append((addr, take))
        left -= take
    assert merged(placed) == merged(expected), f'seed {seed}: bytes not at buffer offsets 0..{received - 1} in order: {merged(placed)} != {merged(expected)}'
    expected_dirty = set()
    for a, n in merged(expected):
        expected_dirty.update(range(a // PAGE, (a + n - 1) // PAGE + 1))
    assert dirty == expected_dirty, f'seed {seed}: dirty pages {sorted(dirty)} != written pages {sorted(expected_dirty)}'
    assert all(v == 0 for v in refs.values()), f'seed {seed}: a pin was not released exactly once'
    if lazy:
        assert first_pages <= PREFIX // PAGE + 4, f'seed {seed}: the prefix pin took {first_pages} pages'    # 4 pages of prefix, +1 per segment for an offset start, +1 for the boundary
    return first_pages, received


def check():
    n = 0
    for mode in ('lazy',):
        for waitall in (False, True):
            for seed in range(4000):
                run(seed, mode, waitall)
                n += 1
    print(f'  lazy recv: {n} random buffers / arrival patterns, bytes in order, only written pages dirtied, pins balanced')
    # the point: a small recv pins at most the prefix, the old whole-buffer pin pins a 64 KiB buffer's 17 pages
    small, whole = [], []
    for seed in range(4000):
        a, _ = run(seed, 'lazy')
        b, _ = run(seed, 'whole')
        small.append(a)
        whole.append(b)
    assert max(small) <= PREFIX // PAGE + 4 and sum(small) < sum(whole) / 2, (max(small), sum(small), sum(whole))
    print(f'  mean pages pinned first: lazy {sum(small) / len(small):.1f}, whole buffer {sum(whole) / len(whole):.1f}')
    for mode, why in (('noadvance', 'iterator not advanced past a finished chunk'), ('dirty_all', 'every pinned page dirtied')):
        killed = False
        for seed in range(4000):
            try:
                run(seed, mode)
            except AssertionError:
                killed = True
                break
        assert killed, f'mutant survived: {why}'
        print(f'  mutant killed: {why}')
    print('PASS net_recv_pin_model')


if __name__ == '__main__':
    check()
