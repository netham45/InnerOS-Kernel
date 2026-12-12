#!/usr/bin/env python3
"""Exhaustive interleaving model of the SMP "queued IRQ always ends with a thread running it" protocol
(kernel/arch/lkl/kernel/cpu_irq.inc lkl_cpu_kick / lkl_cpu_idle_release / lkl_cpu_carrier_wait and cpu_lease.inc
lkl_cpu_maybe_wake_idle / lkl_cpu_carrier_post / lkl_cpu_clear_owner_locked).

Threads
  P  a host producer (the lkl-irq thread; sender < 0) running lkl_irq_queue(): events |= IRQ, then lkl_cpu_kick():
       owner != 0 -> return; carrier_wake & (WAITING|CREDIT|CANCELLED) != WAITING -> return; else maybe_wake_idle().
  I  the CPU's idle carrier: owns the token, drains events, then lkl_cpu_idle_release(): WAITING set + owner cleared under
       cpu_lock, then the releaser's recheck maybe_wake_idle(); then sleeps on the sem until a credit post.
  H  (optional) a lease sleeper that was handed the token (handoffs == 1): it takes the token, drains events and releases it
       (release_notify -> maybe_wake_idle).  Models the "RESERVED handoff" case of docs/PS5_MISSED_WAKE.md.
Invariant: when every thread has stopped, no IRQ event is left queued (events == 0) unless the carrier is awake/owner holds it.

Run: python3 tests/irq_kick_idle_model.py
"""
import itertools
import sys

WAITING, CREDIT = 1, 2


class S:
    __slots__ = ("events", "owner", "cw", "sem", "handoffs", "p", "i", "h", "ran", "post_delayed")

    def __init__(self, handoffs):
        self.events = 0
        self.owner = 1          # the carrier holds the token while it runs
        self.cw = 0
        self.sem = 0
        self.handoffs = handoffs
        self.p = 0
        self.i = 0
        self.h = 0 if handoffs else 99   # 99: no H thread
        self.ran = 0            # IRQ events consumed by a drain
        self.post_delayed = 0

    def key(self):
        return (self.events, self.owner, self.cw, self.sem, self.handoffs, self.p, self.i, self.h, self.ran)

    def copy(self):
        n = S.__new__(S)
        for f in S.__slots__:
            setattr(n, f, getattr(self, f))
        return n


def maybe_wake_idle(s):
    """lkl_cpu_maybe_wake_idle + lkl_cpu_carrier_post(reason 0): one atomic cmpxchg, the sem_up after it."""
    if not s.events or s.owner or s.handoffs:
        return
    if not (s.cw & WAITING) or (s.cw & CREDIT):
        return
    s.cw |= CREDIT
    s.sem += 1


def steps(s, mutant=None):
    """Yield (name, next state) for every thread that can take one atomic step."""
    out = []
    # P: lkl_irq_queue
    if s.p == 0:
        n = s.copy(); n.events = 1; n.p = 1; out.append(("P:events|=IRQ", n))
    elif s.p == 1:
        n = s.copy()
        if n.owner:
            n.p = 9              # kick returns: "The releasing holder also rechecks the bits after clearing owner"
        elif (n.cw & (WAITING | CREDIT)) != WAITING:
            n.p = 9
        else:
            n.p = 2
        out.append(("P:kick checks", n))
    elif s.p == 2:
        n = s.copy(); maybe_wake_idle(n); n.p = 9; out.append(("P:maybe_wake_idle", n))
    # I: carrier
    if s.i == 0:                 # holds the token: lkl_cpu_drain
        n = s.copy()
        if n.events:
            n.events = 0; n.ran += 1
        n.i = 1; out.append(("I:drain", n))
    elif s.i == 1:               # lock; WAITING set; owner cleared (one critical section under cpu_lock)
        n = s.copy(); n.cw |= WAITING; n.owner = 0; n.i = 2; out.append(("I:arm+release", n))
    elif s.i == 2:               # release_notify: recheck
        n = s.copy()
        if mutant != "no_release_recheck":
            maybe_wake_idle(n)
        n.i = 3; out.append(("I:release_notify", n))
    elif s.i == 3:               # sem_down
        if s.sem:
            n = s.copy(); n.sem -= 1; n.cw &= ~(CREDIT); n.i = 4; out.append(("I:wake", n))
    elif s.i == 4:               # claim the token and run the events (lkl_cpu_enter -> drain)
        n = s.copy()
        if n.owner == 0 and n.handoffs == 0:
            n.owner = 1; n.cw &= ~WAITING; n.i = 5; out.append(("I:claim", n))
        elif n.owner == 0 and n.handoffs and n.h >= 3:
            n.owner = 1; n.cw &= ~WAITING; n.i = 5; out.append(("I:claim", n))
    elif s.i == 5:
        n = s.copy()
        if n.events:
            n.events = 0; n.ran += 1
        n.i = 6; out.append(("I:drain2", n))
    # H: the sleeper handed the token
    if s.h == 0 and s.handoffs and s.owner == 0:
        n = s.copy(); n.owner = 2; n.handoffs = 0; n.h = 1; out.append(("H:take token", n))
    elif s.h == 1:
        n = s.copy()
        if n.events and mutant != "handoff_no_drain_no_notify":
            n.events = 0; n.ran += 1
        n.h = 2; out.append(("H:drain", n))
    elif s.h == 2:
        n = s.copy(); n.owner = 0; n.h = 3; out.append(("H:release", n))
    elif s.h == 3:
        n = s.copy()
        if mutant != "handoff_no_drain_no_notify":
            maybe_wake_idle(n)
        n.h = 4; out.append(("H:release_notify", n))
    return out


def explore(handoffs, mutant=None):
    start = S(handoffs)
    seen, stack, bad = {start.key()}, [(start, [])], []
    while stack:
        s, trace = stack.pop()
        nxt = steps(s, mutant)
        if not nxt:
            # every thread stopped or blocked: the carrier blocked in sem_down with events queued is the lost wake
            lost = s.events and s.i == 3 and s.sem == 0
            if lost:
                bad.append(trace)
            continue
        for name, n in nxt:
            k = n.key()
            if k not in seen:
                seen.add(k)
                stack.append((n, trace + [name]))
    return len(seen), bad


def main():
    failed = 0
    for handoffs in (0, 1):
        n, bad = explore(handoffs)
        label = "no handoff" if not handoffs else "handoff reserved for a sleeper"
        print(f"{label}: {n} states, {len(bad)} lost-wake schedules")
        for t in bad[:3]:
            print("   ", " -> ".join(t))
        failed += bool(bad)
    # the model must be able to see a lost wake: each broken variant has to produce one
    for mutant, handoffs in (("no_release_recheck", 0), ("handoff_no_drain_no_notify", 1)):
        n, bad = explore(handoffs, mutant)
        print(f"mutant {mutant}: {len(bad)} lost-wake schedules ({n} states)")
        if not bad:
            print("   MODEL BLIND: the mutant was not caught")
            failed += 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
