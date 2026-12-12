#!/usr/bin/env python3
"""Exhaustive interleaving model of the SMP "a queued IRQ always ends with a thread running it" protocol:
kernel/arch/lkl/kernel/cpu_irq.inc  lkl_cpu_kick / lkl_cpu_flush_idle_wakes / lkl_cpu_idle_release / lkl_cpu_carrier_wait
kernel/arch/lkl/kernel/cpu_lease.inc lkl_cpu_maybe_wake_idle / lkl_cpu_carrier_post / lkl_cpu_clear_owner_locked / release_notify.

Threads (each step is one atomic action of the real code; cpu_lock sections are one step each):
  P  host producer (the lkl-irq thread, sender < 0): events |= IRQ; lkl_cpu_kick(): owner != 0 -> return; carrier_wake & (WAITING|CREDIT|CANCELLED)
       != WAITING -> return; else maybe_wake_idle(): [A] recheck events/owner/handoffs and cmpxchg CREDIT in, then [B] sem_up (split: the post is
       delayed after the credit is published).
  S  a Linux sender CPU (sender >= 0): same queue, but lkl_cpu_kick only records BIT(nr) in S.deferred_idle_wakes; the wake is posted by
       lkl_cpu_flush_idle_wakes() at S's next flush point (irq enable / rq unlock, put, put_blocked, idle_release before sleeping).  Every real
       path that releases S's token flushes (put_internal, put_blocked, idle_release, arch_local_irq_restore); the model makes S flush before it ends.
  I  the CPU's idle carrier: drain; lkl_cpu_idle_release(): under cpu_lock count=0, WAITING set (arm); clear_owner_locked (owner_word cmpxchg, the
       arm and the owner clear are separate steps here); release_notify -> maybe_wake_idle (the releaser's recheck); sem_down; the wake clears CREDIT;
       claim: when handoffs/target_handoff is set or the token is owned it goes back to sleep WITHOUT looking at events (cpu_irq.inc:1123-1131).
  H  a lease sleeper handed the token (handoffs == 1): takes it, drains events, releases it (put_internal drains; release_notify rechecks).
Invariant: when no thread can step, no IRQ event is queued behind a sleeping carrier.

Run: python3 tests/irq_kick_idle_model.py   (exit 1 on a lost-wake schedule in the real protocol, or when a mutant is NOT caught)
"""
import sys

WAITING, CREDIT = 1, 2


class S:
    __slots__ = ("events", "owner", "cw", "sem", "handoffs", "deferred", "p", "s", "i", "h", "has_s")

    def __init__(self, handoffs, with_sender):
        self.events = 0
        self.owner = 1          # the carrier holds the token while it runs
        self.cw = 0
        self.sem = 0
        self.handoffs = handoffs
        self.deferred = 0       # S.deferred_idle_wakes has the carrier's bit
        self.p = 0
        self.s = 0 if with_sender else 99
        self.i = 0
        self.h = 0 if handoffs else 99
        self.has_s = with_sender

    def key(self):
        return tuple(getattr(self, f) for f in S.__slots__)

    def copy(self):
        n = S.__new__(S)
        for f in S.__slots__:
            setattr(n, f, getattr(self, f))
        return n


def credit_in(s):
    """lkl_cpu_maybe_wake_idle + the cmpxchg of lkl_cpu_carrier_post(reason 0).  Returns True when this caller owns the physical sem_up."""
    if not s.events or s.owner or s.handoffs:
        return False
    if not (s.cw & WAITING) or (s.cw & CREDIT):
        return False
    s.cw |= CREDIT
    return True


def steps(s, mutant=None):
    out = []

    def add(name, fn):
        n = s.copy()
        fn(n)
        out.append((name, n))

    # ---- P: host producer ------------------------------------------------------------------------------------------------------------------
    if s.p == 0:
        add("P:events|=IRQ", lambda n: (setattr(n, "events", 1), setattr(n, "p", 1)))
    elif s.p == 1:
        def kick(n):
            n.p = 9 if (n.owner or (n.cw & (WAITING | CREDIT)) != WAITING) else 2
        add("P:kick checks", kick)
    elif s.p == 2:
        def a(n):
            n.p = 3 if credit_in(n) else 9
        add("P:credit cmpxchg", a)
    elif s.p == 3:
        def b(n):
            if mutant != "credit_without_post":     # the delayed sem_up never happens
                n.sem += 1
            n.p = 9
        add("P:sem_up", b)
    # ---- S: a Linux sender with a deferred wake -----------------------------------------------------------------------------------------------
    if s.s == 0:
        add("S:events|=IRQ", lambda n: (setattr(n, "events", 1), setattr(n, "s", 1)))
    elif s.s == 1:
        def kick(n):
            if n.owner or (n.cw & (WAITING | CREDIT)) != WAITING:
                n.s = 9
            else:
                n.deferred = 1; n.s = 2     # sender >= 0: only published, the post comes at the flush
        add("S:kick defers", kick)
    elif s.s == 2:
        def flush(n):
            if mutant == "deferred_never_flushed":
                n.s = 9                      # S releases its token without a flush point
            else:
                n.deferred = 0; n.s = 3      # xchg(deferred_idle_wakes) -> lkl_cpu_wake_idle_mask -> maybe_wake_idle
        add("S:flush point", flush)
    elif s.s == 3:
        def a(n):
            n.s = 4 if credit_in(n) else 9
        add("S:credit cmpxchg", a)
    elif s.s == 4:
        def b(n):
            n.sem += 1; n.s = 9
        add("S:sem_up", b)
    # ---- I: the idle carrier ---------------------------------------------------------------------------------------------------------------
    if s.i == 0:
        def drain(n):
            n.events = 0; n.i = 1
        add("I:drain", drain)
    elif s.i == 1:
        add("I:arm WAITING", lambda n: (setattr(n, "cw", n.cw | WAITING), setattr(n, "i", 2)))
    elif s.i == 2:
        add("I:clear owner", lambda n: (setattr(n, "owner", 0), setattr(n, "i", 3)))
    elif s.i == 3:
        def notify(n):
            if mutant == "no_release_recheck":
                n.i = 5
            else:
                n.i = 4 if credit_in(n) else 5
        add("I:release_notify credit", notify)
    elif s.i == 4:
        def post(n):
            n.sem += 1; n.i = 5
        add("I:release_notify sem_up", post)
    elif s.i == 5:                       # sem_down
        if s.sem:
            add("I:wake", lambda n: (setattr(n, "sem", n.sem - 1), setattr(n, "cw", n.cw & ~CREDIT), setattr(n, "i", 6)))
    elif s.i == 6:                       # claim under cpu_lock
        def claim(n):
            if n.handoffs or n.owner:
                n.i = 5                  # lkl_cpu_idle_release: WAITING re-set, back into lkl_cpu_carrier_wait without checking events
            else:
                n.owner = 1; n.cw &= ~WAITING; n.i = 7
        add("I:claim", claim)
    elif s.i == 7:
        def drain2(n):
            n.events = 0; n.i = 8
        add("I:drain after claim", drain2)
    # ---- H: the sleeper that was handed the token ---------------------------------------------------------------------------------------------
    if s.h == 0 and s.handoffs and s.owner == 0:
        add("H:take token", lambda n: (setattr(n, "owner", 2), setattr(n, "handoffs", 0), setattr(n, "h", 1)))
    elif s.h == 1:
        def drain(n):
            if mutant != "handoff_no_drain_no_notify":
                n.events = 0
            n.h = 2
        add("H:drain", drain)
    elif s.h == 2:
        add("H:clear owner", lambda n: (setattr(n, "owner", 0), setattr(n, "h", 3)))
    elif s.h == 3:
        def notify(n):
            if mutant == "handoff_no_drain_no_notify":
                n.h = 9
            else:
                n.h = 4 if credit_in(n) else 9
        add("H:release_notify credit", notify)
    elif s.h == 4:
        def post(n):
            n.sem += 1; n.h = 9
        add("H:release_notify sem_up", post)
    return out


def explore(handoffs, with_sender, mutant=None):
    start = S(handoffs, with_sender)
    seen, stack, bad = {start.key()}, [(start, [])], []
    while stack:
        s, trace = stack.pop()
        nxt = steps(s, mutant)
        if not nxt:
            if s.events and s.i == 5 and s.sem == 0:        # the carrier sleeps, an IRQ is queued, nobody can post
                bad.append(trace)
            continue
        for name, n in nxt:
            k = n.key()
            if k not in seen:
                seen.add(k)
                stack.append((n, trace + [name]))
    return len(seen), bad


CASES = (("no handoff, host producer", 0, False), ("handoff reserved, host producer", 1, False),
         ("no handoff, deferred Linux sender", 0, True), ("handoff reserved, deferred Linux sender", 1, True))
MUTANTS = (("no_release_recheck", 0, False), ("handoff_no_drain_no_notify", 1, False),
           ("credit_without_post", 0, False), ("deferred_never_flushed", 0, True))


def main():
    failed = 0
    for label, handoffs, sender in CASES:
        n, bad = explore(handoffs, sender)
        print(f"{label}: {n} states, {len(bad)} lost-wake schedules")
        for t in bad[:3]:
            print("   ", " -> ".join(t))
        failed += bool(bad)
    # the model must be able to see a lost wake: each broken variant has to produce one
    for mutant, handoffs, sender in MUTANTS:
        n, bad = explore(handoffs, sender, mutant)
        print(f"mutant {mutant}: {len(bad)} lost-wake schedules ({n} states)")
        if not bad:
            print("   MODEL BLIND: the mutant was not caught")
            failed += 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
