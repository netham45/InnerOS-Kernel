#!/usr/bin/env python3
"""Bounded interleavings for bucket counts, independent of memory ordering.

Bucket locks make a transfer indivisible to other queue operations, not to
native probes. Reserving the destination before taking the locks and releasing
that reservation only after moving the link covers those observers too.
"""
from dataclasses import dataclass, field
from copy import deepcopy


@dataclass(frozen=True)
class Key:
    domain: str
    object: int
    addr: int

    def bucket(self):
        # Abstract three-bucket fixture; this is not Linux's hash algorithm.
        return (self.object + self.addr // 4 + (self.domain == 'shared')) % 3


X = Key('mm', 1, 0)
COLLISION = Key('mm', 4, 0)
OTHER_MM = Key('mm', 2, 0)
SHARED = Key('shared', 1, 0)


@dataclass
class State:
    count: list = field(default_factory=lambda: [0, 0, 0])
    reserved: dict = field(default_factory=dict)
    linked: dict = field(default_factory=dict)
    stale_rmw: dict = field(default_factory=dict)

    def update(self, key, delta):
        self.count[key.bucket()] += delta

    def step(self, op, ident, key):
        if op in ('reserve', 'reserve-unaccounted'):
            self.reserved[ident] = key
            if op == 'reserve':
                self.update(key, 1)
        elif op == 'inc-read':
            self.stale_rmw[ident] = self.count[key.bucket()]
        elif op == 'inc-write':
            self.count[key.bucket()] = self.stale_rmw.pop(ident) + 1
            self.reserved[ident] = key
        elif op == 'rollback':
            self.update(self.reserved.pop(ident), -1)
        elif op in ('link', 'link-uncounted'):
            if op == 'link':
                assert self.reserved.pop(ident) == key
            self.linked[ident] = key
        elif op in ('wake', 'timeout', 'cancel'):
            if ident not in self.linked:
                return False
            self.update(self.linked.pop(ident), -1)
        elif op in ('move', 'move-uncounted'):
            if ident not in self.linked:
                return False
            source = self.linked[ident]
            assert self.reserved['dest'] == key
            self.linked[ident] = key
            if source.bucket() != key.bucket():
                self.update(source, -1)
                if op == 'move':
                    self.update(key, 1)
        elif op == 'pi-acquire':
            # Direct requeue-PI acquire dequeues from source rather than
            # retaining a destination waiter.
            self.update(self.linked.pop(ident), -1)
        else:
            raise ValueError(op)
        return True

    def check(self, wrong_bucket=False):
        keys = self.linked.values(), self.reserved.values()
        for key in (*keys[0], *keys[1]):
            lookup = OTHER_MM.bucket() if wrong_bucket and key == X else key.bucket()
            if self.count[lookup] <= 0:
                return False
        return all(n >= 0 for n in self.count)


def enqueue(name, key):
    return [('reserve', name, key), ('link', name, key)]


def explore(initial, *actors, wrong_bucket=False):
    pending = [(initial, tuple(map(tuple, actors)), ())]
    checked = 0
    while pending:
        state, todo, trace = pending.pop()
        checked += 1
        if not state.check(wrong_bucket):
            return checked, trace
        for i, actor in enumerate(todo):
            if actor:
                next_state = deepcopy(state)
                if next_state.step(*actor[0]):
                    pending.append((next_state, todo[:i] + (actor[1:],) + todo[i+1:], trace + (actor[0],)))
    return checked, None


def verify(name, initial, *actors, broken=False, wrong_bucket=False):
    states, trace = explore(initial, *actors, wrong_bucket=wrong_bucket)
    assert (trace is not None) == broken, (name, states, trace)
    print(f'{name}: {states} states; ' + (f'caught {trace}' if broken else 'safe'))


def main():
    qa = enqueue('a', X)
    qb = enqueue('b', COLLISION)
    release_a = [('wake', 'a', X)]
    verify('two sleepers, collision and unrelated dequeue', State(), qa + release_a, qb)
    verify('independent mm keys', State(), qa + release_a, enqueue('b', OTHER_MM))
    rollback = [('reserve', 'a', X), ('rollback', 'a', X)]
    verify('fault rollback and retry', State(), rollback + qa, qb + [('cancel', 'b', COLLISION)])
    waitv = [('reserve', 'v0', X), ('reserve', 'v1', OTHER_MM),
             ('link', 'v0', X), ('link', 'v1', OTHER_MM),
             ('timeout', 'v0', X), ('timeout', 'v1', OTHER_MM)]
    verify('waitv reservation and cleanup', State(), waitv, qb)

    for name, src, dst, op in [
        ('same-bucket requeue', X, COLLISION, 'move'),
        ('cross-bucket requeue', X, OTHER_MM, 'move'),
        ('foreign shared-to-private requeue', SHARED, X, 'move'),
        ('requeue-PI queued destination', SHARED, X, 'move'),
        ('requeue-PI direct acquire', SHARED, X, 'pi-acquire'),
    ]:
        actions = enqueue('a', src) + [('reserve', 'dest', dst), (op, 'a', dst), ('rollback', 'dest', dst)]
        verify(name, State(), actions, qb + [('timeout', 'b', COLLISION)])

    # The count says nothing about lookup, bitset or PI match; every linked
    # entry and every reservation must suppress a hit, even on a collision.
    s = State()
    assert s.count[X.bucket()] == 0                    # observation before any reservation is legal
    for ev in qb:
        s.step(*ev)
    assert s.count[X.bucket()] == 1 and s.count[OTHER_MM.bucket()] == 0
    assert s.count[COLLISION.bucket()] == 1             # unchanged word, queued waiter: refuse
    s.step('reserve', 'changed', OTHER_MM)
    s.step('rollback', 'changed', OTHER_MM)             # waiter observed release change; does not link
    assert s.count[OTHER_MM.bucket()] == 0

    verify('link before count', State(), [('link-uncounted', 'a', X)], broken=True)
    split = lambda ident: [('inc-read', ident, X), ('inc-write', ident, X), ('link', ident, X)]
    verify('non-atomic update then departure', State(), split('a') + release_a, split('b'), broken=True)
    move = enqueue('a', X) + [('reserve-unaccounted', 'dest', OTHER_MM), ('move', 'a', OTHER_MM)]
    verify('missing destination reservation', State(), move, broken=True)
    move = enqueue('a', X) + [('reserve', 'dest', OTHER_MM), ('move-uncounted', 'a', OTHER_MM), ('rollback', 'dest', OTHER_MM)]
    verify('missing destination queue accounting', State(), move, broken=True)
    verify('wrong private mm/hash', State(), qa, broken=True, wrong_bucket=True)


if __name__ == '__main__':
    main()
