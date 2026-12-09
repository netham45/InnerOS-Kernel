#!/usr/bin/env python3
"""Bounded exhaustive model of detached host-operation release/reacquire.

Two tokens, a detached caller, a competing task, and one queued IRQ.
A host completion is independent of CPU ownership. HALT may close admission
at any step; an already detached caller must exit rather than reacquire.
"""
from collections import deque
from typing import NamedTuple


class State(NamedTuple):
    owners: tuple[int, int] = (0, -1)
    caller: str = 'holding'
    competitor: str = 'new'
    irq: str = 'queued'
    closed: bool = False
    pinned: bool = False
    resumed: int = -1
    delivered: int = 0


def steps(s):
    if not s.closed:
        yield 'halt', s._replace(closed=True)
    if s.caller == 'holding':
        owners = (-1, s.owners[1])
        yield 'release-drain', s._replace(owners=owners, caller='native',
            irq='delivered' if s.irq == 'queued' else s.irq,
            delivered=s.delivered + (s.irq == 'queued'))
    elif s.caller == 'native':
        yield 'complete', s._replace(caller='reacquire')
    elif s.caller == 'reacquire':
        yield 'request-token', s._replace(caller='waiting')
    elif s.caller == 'waiting':
        # The admission gate is tested at acquisition, not at the earlier
        # request: HALT racing the native semaphore wait must reject it.
        if s.closed:
            yield 'exit', s._replace(caller='exited')
        else:
            for cpu in ((0,) if s.pinned else (0, 1)):
                if s.owners[cpu] == -1:
                    owners = list(s.owners)
                    owners[cpu] = 0
                    yield 'admit-and-resume', s._replace(owners=tuple(owners),
                        caller='resumed', resumed=cpu)
    if s.competitor == 'new' and s.owners[0] == -1:
        yield 'compete', s._replace(owners=(1, s.owners[1]), competitor='holding')
    if s.competitor == 'holding':
        yield 'competing-put', s._replace(owners=(-1, s.owners[1]), competitor='done')


def explore(pinned):
    initial = State(pinned=pinned)
    seen = {initial}
    todo = deque([(initial, ())])
    terminals = 0
    while todo:
        s, trace = todo.popleft()
        assert s.owners.count(0) <= 1 and s.owners.count(1) <= 1, trace
        assert s.caller != 'holding' or s.owners[0] == 0, trace
        assert s.caller not in ('native', 'reacquire', 'waiting', 'exited') or 0 not in s.owners, trace
        assert s.irq != 'queued' or s.caller == 'holding', trace
        assert s.delivered == (s.irq == 'delivered') <= 1, trace
        assert not pinned or s.resumed in (-1, 0), trace
        assert s.caller != 'resumed' or not s.closed or s.resumed >= 0, trace
        nxt = list(steps(s))
        if not nxt:
            terminals += 1
            assert s.caller in ('exited', 'resumed') and s.irq == 'delivered', trace
        for label, next_state in nxt:
            if next_state not in seen:
                seen.add(next_state)
                todo.append((next_state, trace + (label,)))
    return len(seen), terminals



class WaitState(NamedTuple):
    phase: str = 'new'
    ready: bool = False
    running: bool = True
    observed: bool = False


def wait_steps(s):
    if not s.ready:
        yield 'upcall', s._replace(ready=True,
            running=True if s.phase != 'new' else s.running)
    if s.phase == 'new':
        yield 'register-wait', s._replace(phase='registered', running=False)
    elif s.phase == 'registered':
        # The native probe runs with the token while current is wait-marked.
        assert not s.running or s.ready
        yield 'probe', s._replace(phase='done' if s.ready else 'probed',
                                  observed=s.ready)
    elif s.phase == 'probed':
        if s.running:
            yield 'raced-wake-retry', s._replace(phase='registered', running=False)
        else:
            yield 'direct-block', s._replace(phase='blocked')
    elif s.phase == 'blocked' and s.running:
        yield 'resume', s._replace(phase='registered', running=False)


def explore_wait():
    seen = {WaitState()}
    todo = deque(seen)
    while todo:
        state = todo.popleft()
        assert state.phase != 'blocked' or not state.ready or state.running
        for _, next_state in wait_steps(state):
            if next_state not in seen:
                seen.add(next_state)
                todo.append(next_state)
    return len(seen)


if __name__ == '__main__':
    for pin in (False, True):
        states, terminals = explore(pin)
        print(f'hostop pinned={pin}: PASS states={states} terminals={terminals}')
    print(f'wait/upcall ordering: PASS states={explore_wait()}')
