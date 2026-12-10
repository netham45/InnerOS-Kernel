#!/usr/bin/env python3
"""Model native upcall generation and guest poll/EAGAIN ordering for S5."""
from itertools import permutations

READ, WRITE, ERROR, HUP = 1, 4, 8, 16


class Socket:
    def __init__(self):
        self.gen = [0, 0]
        self.seen = [0, 0]
        self.mask = 0
        self.valid = False
        self.epoch = 0
        self.wakes = []

    def upcall(self, direction):
        self.gen[direction] += 1
        self.wakes.append((READ | 0x40) if direction == 0 else (WRITE | 0x100))

    def hit(self):
        return self.mask if self.valid and self.gen == self.seen else None

    def poll(self, captured, mask, epoch=None):
        if self.gen == captured and (epoch is None or self.epoch == epoch):
            self.seen = captured[:]
            self.mask = mask
            self.valid = True
        else:
            self.valid = False

    def eagain(self, direction, captured):
        self.epoch += 1
        if self.valid and self.gen[direction] == captured and self.seen[direction] == captured:
            self.mask &= ~(READ if direction == 0 else WRITE)

    def consumed(self):
        self.epoch += 1
        self.valid = False


def check():
    count = 0
    # Every interleaving: a native poll begins, a read and write upcall arrive,
    # and a read/write EAGAIN races with those upcalls. A stale poll cannot be
    # admitted as a cache hit after an upcall, and an old EAGAIN cannot erase it.
    for schedule in permutations(('rcv', 'snd', 'poll', 'recv_again', 'send_again')):
        socket = Socket()
        socket.poll([0, 0], READ | WRITE)
        initial = socket.gen[:]
        recv_capture = socket.gen[0]
        send_capture = socket.gen[1]
        for step in schedule:
            if step == 'rcv':
                socket.upcall(0)
            elif step == 'snd':
                socket.upcall(1)
            elif step == 'poll':
                socket.poll(initial, READ | WRITE)
            elif step == 'recv_again':
                socket.eagain(0, recv_capture)
            else:
                socket.eagain(1, send_capture)
            if socket.gen != socket.seen:
                assert socket.hit() is None, schedule
            count += 1
        assert len(socket.wakes) == 2 and set(socket.wakes) == {READ | 0x40, WRITE | 0x100}
    # The EAGAIN/probe generation equality case: clear only that direction,
    # retain ERROR/HUP, and repoll after a subsequent upcall.
    socket = Socket()
    socket.poll([0, 0], READ | WRITE | ERROR | HUP)
    socket.eagain(0, 0)
    assert socket.hit() == WRITE | ERROR | HUP
    socket.upcall(0)
    assert socket.hit() is None
    socket.poll([0, 1], READ)  # a stale probe cannot replace generation 1
    assert socket.hit() is None
    stale = Socket()
    started_gen, started_epoch = stale.gen[:], stale.epoch
    stale.consumed()
    stale.poll(started_gen, READ, started_epoch)
    assert stale.hit() is None, 'native poll must not resurrect readiness consumed meanwhile'
    print(f'PASS net_ready_cache_model {count + 5} checks')


if __name__ == '__main__':
    check()
