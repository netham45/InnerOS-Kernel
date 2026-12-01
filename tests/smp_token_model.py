#!/usr/bin/env python3
"""Exhaustive interleaving model of the SMP CPU token protocol (K=2).

Explore three small state spaces rather than multiplying unrelated dimensions:

* Lease: up to four one-shot host callers. The transition lock serializes
  candidates, owner and reservation updates (cpu_lease.inc:76-113,145-222).
  Kernel registration and the actual host sem_down are separate, as are free
  publication and sem_up (cpu_lease.inc:365-417,618-716). FIFO means FIFO grants
  by host semaphore queue order, not Linux registration order or order in which
  the granted threads run (core/host/host_sem.c:91-149,166-228). Reserved tokens
  cannot be barged, and either any-token grant may take either reserved token.
  The targeted caller starts at the bind retry (threads.c:784-807); its grant
  can use only CPU0. Put alternates the grant class when both classes contend.
  Unbound control callers reserve the shared task before asking for a token
  (cpu_lease.inc:432-462,724-818, external_files.inc:632-654, syscalls.c:70-91).
  An exited endpoint's host thread completing its exit record is an ANY
  caller: it borrows a token without the control task (lkl_cpu_get_as).
  DEAD removes an ungranted host waiter before its cancel callback; a grant
  that won the race returns normally and sees the closed admission flag. The
  callback cancels the lease registrations and retires its original gate ref
  (host_sem.c:201-228, cpu_lease.inc:530-581). The DEAD signal and bulk cancels
  are abstracted; cancellation posts are grouped, not counted as token grants.
* Wake: two native idle carriers, a borrower and a host kicker, with one or
  two event bits published either by the host or the rq-lock-holding borrower.
  Model the latch (cpu.c:38-43), arm/release/resume (cpu_irq.inc:729-805;
  syscalls.c:119-165), publication vs. release recheck (cpu_irq.inc:394-463;
  cpu_lease.inc:592-607,678-716), and the separate counted scheduler post
  (threads.c:305-349). Deferred posts must follow rq unlock, via irq-enable,
  cpu_relax or put (irq.c:197-218,462-489; cpu_lease.inc:739-744). A free
  unreserved token with pending events may transiently be WAITING only if a
  publisher, deferred flusher or releaser still owes it a wake check.
* Confirm: two entrants can pass admission before the observer's lock-free
  owner scan. The observer must trylock and rescan before reporting quiet
  (cpu_lease.inc:145-214, cpu_irq.inc:556-612). An inconclusive probe may retry.
* Lazy entry/exit and sleep/wake: one established endpoint and a remote
  waker. Step 1 serializes attach with the state match under pi_lock.
  Step 2 marks a direct sleeper off-CPU at commit and can post before its
  token is free; only the sleeper itself reacquires a token.
* Pinned retry: a migration-disabled task must resume on its source CPU
  even if its affinity mask changes while it is detached.
* Vfork progress: the child's completion makes the parent schedulable on
  the carrier's rq. Borrowing must respect both runnable work and the
  release-side reservation for EV_RESCHED, even with an endpoint waiter.
* Carrier scheduling: repeated remote reschedule requests must not trap an idle
  host in __schedule_loop before its CPU event drain; non-carrier schedule
  retries drain any queued timer/IPI before the next pass (sched/core.c).
* Timer: a local hrtimer deadline survives a native one-shot callback while
  the carrier arms its semaphore wait. The host IRQ publication and idle
  release recheck must deliver that callback; after processing the first
  deadline, the remaining hrtimer must acquire a new native arm.

* Identity snapshot: a borrower starts RCU before checking registry
  membership/generation, and keeps it through the last task-field read.
  Handle retirement unlinks under the same registry spinlock and defers
  releasing its task reference until the RCU grace period completes.

With finite callers/events and no productive cycle (puts, posts and drains
spend one-shot work), exhaustive terminal-state checks rule out stranded FIFO
waiters under fair scheduling in this bound. They do not assume that a guest
which never puts must make progress. The model uses sequentially consistent
steps, folds the wake predicate/CAS/post into one step and omits recursive
gets, task selection, IRQ handlers and actual host primitive destruction.
Kernel paths above are relative to kernel/arch/lkl/kernel unless qualified.
"""
import argparse
import sys
from collections import deque
from typing import NamedTuple

NONE = -1
CPUS = (0, 1)
ANY, TARGET, CONTROL = range(3)  # TARGET always requests CPU0
NEW, GET, DOWN, WAIT, READY, HOLD, RELEASING, CANCEL, DONE = range(9)


class Lease(NamedTuple):
    # The holder's token and published owner are independently recorded. A
    # RELEASING thread instead records the semaphore group it still owes a post.
    callers: tuple
    owners: tuple = (NONE, NONE)
    grants: tuple = (NONE, NONE)
    last_target: bool = False
    control: int = NONE
    gate: int = 0
    dead: bool = False
    sleepers: tuple = (0, 0)
    semq: tuple = ((), ())
    units: tuple = (0, 0)


def at(values, index, value):
    return values[:index] + (value,) + values[index + 1:]


def caller(s, i, phase, slot=NONE, **changes):
    return s._replace(callers=at(s.callers, i, (phase, slot)), **changes)


def finish(s, i, **changes):
    return caller(s, i, DONE, control=NONE if s.control == i else s.control, **changes)


def post(s, group, count, mutation):
    """Host sem_up/dispatch. Units handed to dequeued records are private."""
    q = s.semq[group]
    units = s.units[group] + count
    bad = None
    while q and units:
        index = len(q) - 1 if mutation == 'lifo_grant' else 0
        if index:
            bad = 'NON_FIFO_GRANT'
        s = caller(s, q[index], READY)
        q = q[:index] + q[index + 1:]
        units -= 1
    return s._replace(semq=at(s.semq, group, q), units=at(s.units, group, units)), bad


def lease_steps(s, roles, allow_dead, mutation):
    if allow_dead and not s.dead:
        yield 'DEAD', s._replace(dead=True), None
    for i, ((pc, slot), role) in enumerate(zip(s.callers, roles)):
        group = TARGET if role == TARGET else ANY
        if pc == NEW:
            if s.dead:
                yield 'reject-new', finish(s, i), None
            elif role != CONTROL or mutation == 'skip_control_reservation':
                yield 'pin', caller(s, i, GET, gate=s.gate + 1), None
            elif s.control == NONE:
                yield 'reserve-control', caller(s, i, GET, control=i, gate=s.gate + 1), None
        elif pc in (GET, READY):
            if s.dead:
                label = 'dead-return-granted' if pc == READY else 'reject-pinned'
                yield label, finish(s, i, gate=s.gate - 1), None
                continue
            candidates = (0,) if group == TARGET else (i % 2, 1 - i % 2)
            want = group if pc == READY else NONE
            nr = next((c for c in candidates if s.grants[c] == want and
                       (s.owners[c] == NONE or mutation == 'ignore_owner')), NONE)
            if nr != NONE:
                label = ('take-target-grant' if group == TARGET else 'take-any-grant') if pc == READY else 'take-free'
                yield label, caller(s, i, HOLD, nr, owners=at(s.owners, nr, i),
                                    grants=at(s.grants, nr, NONE), gate=s.gate - 1), None
            elif pc == GET:
                label = 'register-target' if group == TARGET else 'register-any'
                yield label, caller(s, i, DOWN,
                                    sleepers=at(s.sleepers, group, s.sleepers[group] + 1)), None
        elif pc == DOWN:
            if s.units[group]:
                yield 'consume-counted-unit', caller(s, i, READY,
                                                    units=at(s.units, group, s.units[group] - 1)), None
            else:
                yield 'host-enqueue', caller(s, i, WAIT,
                                             semq=at(s.semq, group, s.semq[group] + (i,))), None
        elif pc == WAIT and s.dead:
            # Drop the host semaphore bucket lock before taking cpu_lock.
            q = tuple(waiter for waiter in s.semq[group] if waiter != i)
            yield 'dead-host-dequeue', caller(s, i, CANCEL, semq=at(s.semq, group, q)), None
        elif pc == CANCEL:
            t = s._replace(grants=(NONE, NONE), sleepers=(0, 0))
            for g in (ANY, TARGET):
                t, _ = post(t, g, s.sleepers[g], None)
            inflight = any(p == RELEASING and sem != NONE for p, sem in s.callers)
            label = 'cancel-inflight-grant' if inflight else 'dead-cancel'
            yield label, finish(t, i, gate=t.gate - (mutation != 'skip_gate_retire')), None
        elif pc == HOLD:
            any_wait, target_wait = s.sleepers
            handoff = NONE
            if not s.dead:
                if slot == 0 and target_wait and (not any_wait or not s.last_target):
                    handoff = TARGET
                elif any_wait:
                    handoff = ANY
            sleepers = s.sleepers
            if handoff != NONE:
                sleepers = at(sleepers, handoff, sleepers[handoff] - 1)
            label = 'reserve-target-contended' if handoff == TARGET and any_wait else 'publish-free'
            yield label, caller(s, i, RELEASING, handoff,
                                owners=at(s.owners, slot, NONE),
                                grants=at(s.grants, slot, handoff), sleepers=sleepers,
                                last_target=(handoff == TARGET if slot == 0 and handoff != NONE
                                             else s.last_target), gate=s.gate + 1), None
        elif pc == RELEASING:
            t, bad = s, None
            label = 'finish-put'
            if slot != NONE and not (slot == ANY and mutation == 'drop_fifo_post'):
                label = 'post-with-fifo-tail' if len(s.semq[slot]) > 1 else 'post-grant'
                t, bad = post(s, slot, 1, mutation)
            yield label, finish(t, i, gate=t.gate - 1), bad


def lease_check(s, roles, terminal):
    for nr in CPUS:
        holders = tuple(i for i, th in enumerate(s.callers) if th == (HOLD, nr))
        published = (s.owners[nr],) if s.owners[nr] != NONE else ()
        if holders != published:
            return 'TOKEN_OWNERSHIP'
    if any(role == CONTROL and pc not in (NEW, DONE) and s.control != i
           for i, ((pc, _), role) in enumerate(zip(s.callers, roles))):
        return 'CONTROL_BEFORE_TOKEN'
    if s.gate != sum(pc in (GET, DOWN, WAIT, READY, RELEASING, CANCEL) for pc, _ in s.callers):
        return 'GATE_IMBALANCE'
    if terminal and any(pc != DONE for pc, _ in s.callers):
        return 'STARVED_WAITER'
    if terminal and not s.dead and (any(s.units) or any(s.sleepers) or any(s.semq) or
                                    s.grants != (NONE, NONE)):
        return 'STRANDED_GRANT'
    return None


FREE, CARRIER, BORROWER = -1, 0, 1
RUNNING, WAITING, NOTIFIED = range(3)
BORROW_NEW, RQ_LOCKED, RQ_UNLOCKED, PUT_CHECKED, BORROW_DONE = range(5)


class Lane(NamedTuple):
    owner: int = CARRIER
    latch: int = RUNNING
    events: int = 0
    drained: bool = False   # carrier has passed its last poll before lending
    rechecks: int = 0       # bit per releaser, outliving owner publication
    late_arm: bool = False
    sem: int = 0
    sched_post: bool = False


class Wake(NamedTuple):
    remaining: int
    lanes: tuple = (Lane(), Lane())
    borrower: int = BORROW_NEW
    cpu: int = NONE
    guest_check: int = NONE
    host_check: int = NONE
    deferred: int = 0


def lane(s, nr, **changes):
    return s._replace(lanes=at(s.lanes, nr, s.lanes[nr]._replace(**changes)))


def maybe_notify(s, nr):
    c = s.lanes[nr]
    if c.owner == FREE and c.events and c.latch == WAITING:
        return lane(s, nr, latch=NOTIFIED, sem=c.sem + 1)
    return s


def publish(s, nr):
    c = s.lanes[nr]
    return lane(s, nr, events=c.events | (1 << (s.remaining - 1)))._replace(
        remaining=s.remaining - 1)


def flush(s):
    t = s._replace(deferred=0)
    for nr in CPUS:
        if s.deferred & (1 << nr):
            t = maybe_notify(t, nr)
    return t


def wake_steps(s, mutation):
    for nr, c in enumerate(s.lanes):
        if c.owner == CARRIER and c.latch == RUNNING and not c.drained:
            yield 'carrier-poll', lane(s, nr, events=0, drained=True), None
        elif c.owner == CARRIER and c.drained:
            late = mutation == 'publish_free_before_arm'
            if c.latch == RUNNING and not late:
                yield 'arm-idle', lane(s, nr, latch=WAITING), None
            else:
                yield 'idle-publish-free', lane(s, nr, owner=FREE, drained=False,
                                                 rechecks=c.rechecks | (1 << CARRIER),
                                                 late_arm=late), None
        if c.late_arm and not c.rechecks & (1 << CARRIER):
            yield 'arm-after-publish', lane(s, nr, late_arm=False, latch=WAITING), None
        for releaser in (CARRIER, BORROWER):
            if c.rechecks & (1 << releaser):
                t = lane(s, nr, rechecks=c.rechecks & ~(1 << releaser))
                yield 'release-recheck', maybe_notify(t, nr), None
        if c.sched_post:
            yield 'scheduler-post', lane(s, nr, sem=c.sem + 1, sched_post=False), None
        if c.sem and not c.drained and not c.rechecks & (1 << CARRIER):
            if c.owner == CARRIER and c.latch != RUNNING:
                # If a kick claimed the latch, consume both counts, no
                # matter which post got to sched_sem first.
                need = 1 + (c.latch == NOTIFIED)
                if c.sem >= need:
                    label = 'resume-with-two-posts' if need == 2 else 'resume-scheduled'
                    yield label, lane(s, nr, latch=RUNNING, sem=c.sem - need), None
            elif c.owner == FREE:
                yield 'resume-notified-free', lane(s, nr, owner=CARRIER,
                                                   latch=RUNNING, sem=c.sem - 1), None
            elif c.owner == BORROWER:
                yield 'resume-lost-borrow-race', lane(s, nr, latch=WAITING,
                                                      sem=c.sem - 1), None
        if s.host_check == NONE and s.remaining:
            yield 'host-publish-event', publish(s, nr)._replace(host_check=nr), None
    if s.host_check != NONE:
        yield 'host-recheck', maybe_notify(s, s.host_check)._replace(host_check=NONE), None
    if s.borrower == BORROW_NEW:
        for nr, c in enumerate(s.lanes):
            if c.owner == FREE:
                yield 'borrow', lane(s, nr, owner=BORROWER)._replace(borrower=RQ_LOCKED, cpu=nr), None
    elif s.borrower == RQ_LOCKED:
        if s.guest_check != NONE:
            nr = s.guest_check
            c = s.lanes[nr]
            defer = (1 << nr) if c.owner == FREE and c.latch == WAITING else 0
            label = 'defer-kick' if defer else 'kick-target-not-waiting'
            yield label, s._replace(deferred=s.deferred | defer, guest_check=NONE), None
        else:
            for nr in CPUS:
                if s.remaining:
                    yield 'guest-publish-event', publish(s, nr)._replace(guest_check=nr), None
            yield 'rq-unlock', s._replace(borrower=RQ_UNLOCKED), None
            if s.deferred and mutation == 'flush_before_rq_unlock':
                t = flush(s)
                yield 'early-flush', t, 'POST_UNDER_RQ_LOCK' if t.lanes != s.lanes else None
    elif s.borrower == RQ_UNLOCKED:
        t = flush(lane(s, s.cpu, events=0))
        if s.deferred or s.lanes[s.cpu].events:
            yield 'irq-enable-flush', t, None
            yield 'cpu-relax-flush', t, None
        label = 'put-flush-deferred' if s.deferred else 'put-poll'
        yield label, t._replace(borrower=PUT_CHECKED), None
    elif s.borrower == PUT_CHECKED:
        c = s.lanes[s.cpu]
        t = lane(s, s.cpu, owner=FREE, rechecks=c.rechecks | (1 << BORROWER))
        yield 'borrower-publish-free', t._replace(borrower=BORROW_DONE), None
        if c.latch != RUNNING:
            t = lane(s, s.cpu, owner=CARRIER, sched_post=True)
            yield 'scheduler-transfer', t._replace(borrower=BORROW_DONE), None


def wake_check(s, terminal):
    for nr, c in enumerate(s.lanes):
        owes_check = (c.rechecks or s.host_check == nr or s.guest_check == nr or
                      s.deferred & (1 << nr) or c.late_arm)
        if c.owner == FREE and c.events and c.latch != NOTIFIED and not owes_check:
            return 'LOST_IDLE_WAKE'
        # The carrier can only have one idle notification per armed wait.
        sched_counted = (c.owner == CARRIER and c.latch != RUNNING and
                         not c.drained and not c.sched_post)
        if c.sem != int(c.latch == NOTIFIED) + int(sched_counted):
            return 'BAD_IDLE_POST_COUNT'
    if terminal and (s.remaining or any(c.events for c in s.lanes)):
        return 'UNDRAINED_EVENT'
    return None


# Normal detached returns drop the token before clearing on_cpu. Direct
# sleep instead clears in the commit section, which cannot run Linux again
# until the host has consumed its notification and reacquired a token.
USER, DETACHED, SLEEP_INTENT, ATTACHED, BLOCKED, RESUMED, RETURNING, RELEASED, LEFT = range(9)


class Lazy(NamedTuple):
    phase: int = USER
    token: int = NONE
    on_cpu: bool = False
    on_rq: bool = False
    running: bool = True
    woke: bool = False
    post: bool = False
    second_token: bool = False
    passes: int = 0
    rcu_reported: bool = False


def lazy_steps(s, direct, sleep, mutation):
    if s.phase == USER:
        yield 'enter-detached', s._replace(
            phase=DETACHED, token=0, on_cpu=True, passes=int(mutation == 'eager_entry_pass')), None
    if s.phase == DETACHED and sleep:
        yield 'store-sleep-state', s._replace(phase=SLEEP_INTENT, running=False), None
    if s.phase == DETACHED and not sleep:
        if mutation == 'attach_without_sleep':
            yield 'attach-running', s._replace(phase=ATTACHED, on_rq=True, passes=1), None
        yield 'leave-detached', s._replace(
            phase=RETURNING, on_cpu=mutation != 'clear_on_cpu_early',
            passes=s.passes + int(mutation == 'eager_exit_pass')), None
    if s.phase == SLEEP_INTENT:
        if direct:
            if not s.rcu_reported and mutation != 'report_rcu_under_rq_lock':
                yield 'report-rcu-before-locks', s._replace(rcu_reported=True), None
            elif s.running:
                yield 'wake-cancelled-block', s._replace(phase=RESUMED), None
            elif not s.rcu_reported:
                # The report can synchronously wake the RCU kthread and try
                # to take the runqueue lock already held for the block.
                yield 'report-rcu-under-rq-lock', s, 'DIRECT_RCU_UNDER_LOCK'
            else:
                yield 'commit-direct-block', s._replace(
                    phase=BLOCKED, on_cpu=False), None
        else:
            yield 'attach-for-sleep', s._replace(phase=ATTACHED, on_rq=True, passes=s.passes + 1), None
    if s.phase == ATTACHED:
        if s.running:
            yield 'schedule-sees-running', s._replace(phase=RESUMED), None
        else:
            yield 'schedule-blocks', s._replace(
                phase=BLOCKED, token=NONE, on_cpu=False, on_rq=False, passes=s.passes + 1), None
    if direct and s.phase == BLOCKED and s.token != NONE:
        yield 'release-direct-block', s._replace(token=NONE), None
    if not s.running and not s.woke:
        if s.phase == SLEEP_INTENT:
            yield 'remote-wake-detached', s._replace(
                running=True, woke=True, on_rq=mutation == 'enqueue_detached_wake'), None
        if s.phase == ATTACHED:
            yield 'remote-wake-attached', s._replace(running=True, woke=True), None
        if s.phase == BLOCKED and not s.on_cpu:
            yield 'remote-wake-blocked', s._replace(
                running=True, woke=True, on_rq=not direct,
                second_token=mutation == 'wake_hands_token' and s.token != NONE), None
    if s.phase == BLOCKED and s.running:
        if direct and not s.post:
            label = 'post-before-release' if s.token != NONE else 'post-after-release'
            yield label, s._replace(post=True), None
        if s.token == NONE and (s.post or (not direct and s.on_rq)):
            for cpu in CPUS:
                yield f'resume-on-{cpu}', s._replace(
                    phase=RESUMED, token=cpu, on_cpu=True, post=False,
                    passes=s.passes + int(not direct)), None
    if s.phase == RESUMED:
        yield 'leave-attached' if s.on_rq else 'leave-detached', s._replace(
            phase=RETURNING, passes=s.passes + int(s.on_rq), on_rq=False), None
    if s.phase == RETURNING:
        yield 'publish-token-free', s._replace(phase=RELEASED, token=NONE), None
    if s.phase == RELEASED:
        yield 'clear-after-release', s._replace(phase=LEFT, on_cpu=False), None


def lazy_check(s, terminal, direct, sleep):
    if s.second_token:
        return 'DIRECT_WAKE_REASSIGNED_TOKEN'
    if s.token != NONE and not s.on_cpu and not (direct and s.phase == BLOCKED):
        return 'ON_CPU_CLEARED_WITH_TOKEN'
    if s.phase in (DETACHED, SLEEP_INTENT) and s.on_rq:
        return 'DETACHED_WAKE_ENQUEUED'
    if s.phase == ATTACHED and not sleep:
        return 'ATTACHED_WITHOUT_SLEEP'
    if (direct or not sleep) and s.passes:
        return 'DETACHED_SCHED_PASS'
    if terminal and (s.phase != LEFT or s.on_cpu or s.on_rq or s.post or s.woke != sleep):
        return 'STRANDED_ENDPOINT'
    return None


class PinnedRetry(NamedTuple):
    token: int = NONE
    entered: bool = False


def pinned_retry_steps(s, mutation):
    # The task is pinned to CPU 0, but its changed mask contains only CPU 1.
    source, allowed = CPUS
    if s.entered:
        return
    if s.token == NONE:
        yield 'take-pinned-token', s._replace(token=source), None
        yield 'borrow-other-token', s._replace(token=allowed), None
    elif s.token == source and mutation != 'check_pinned_mask':
        yield 'resume-pinned', s._replace(entered=True), None
    else:
        target = allowed if mutation == 'retry_pinned_on_allowed' else source
        # No other state can change after rejecting the retry's own token.
        loop = 'PINNED_RESUME_RETRY_LOOP' if target == s.token else None
        yield 'retry-pinned-token', s._replace(token=target), loop


def pinned_retry_check(s, terminal):
    if terminal and not s.entered:
        return 'STRANDED_PINNED_TASK'
    return None


class Vfork(NamedTuple):
    owner: int
    parent_runnable: bool = True
    resched: bool = False
    waiter: bool = False
    granted: bool = False
    parent_resumed: bool = False


def vfork_steps(s, mutation):
    if s.parent_runnable and not s.resched:
        yield 'publish-parent-kick', s._replace(resched=True), None
    if s.owner == BORROWER and (s.waiter or s.parent_runnable):
        pending = s.parent_runnable
        grant = s.waiter and (not pending or mutation == 'grant_before_kernel_work')
        yield 'release-with-work' if pending else 'release-after-parent', s._replace(
            owner=FREE, resched=pending or s.resched, granted=grant), (
                'GRANTED_WITH_KERNEL_WORK' if pending and grant else None)
    if s.owner == FREE and not s.granted:
        if s.resched:
            yield 'carrier-takes-token', s._replace(owner=CARRIER), None
        if s.parent_runnable and mutation == 'borrow_with_runnable_parent':
            yield 'borrow-token', s._replace(owner=BORROWER), 'BORROWED_WITH_RUNNABLE_PARENT'
    if s.owner == CARRIER and s.parent_runnable:
        yield 'resume-vfork-parent', s._replace(
            parent_runnable=False, parent_resumed=True, resched=False, owner=FREE,
            granted=s.waiter), None
    if s.granted and not (mutation == 'refuse_busy_grant' and s.parent_runnable):
        yield 'waiter-consumes-grant', s._replace(granted=False, waiter=False, owner=BORROWER), None


def vfork_check(s, terminal):
    if terminal and (not s.parent_resumed or s.waiter or s.granted):
        return 'STRANDED_VFORK'
    return None


LAZY_CASES = {
    'lazy-entry': (False, False, ('enter-detached', 'leave-detached', 'clear-after-release')),
    'lazy-sleep': (False, True, ('remote-wake-detached', 'remote-wake-attached',
                                'schedule-sees-running', 'schedule-blocks', 'resume-on-1')),
    'direct-sleep': (True, True, ('report-rcu-before-locks', 'remote-wake-detached',
                                 'wake-cancelled-block',
                                 'commit-direct-block', 'release-direct-block',
                                 'remote-wake-blocked', 'post-before-release',
                                 'post-after-release', 'resume-on-1')),
}
PINNED_COVERAGE = ('take-pinned-token', 'borrow-other-token',
                   'retry-pinned-token', 'resume-pinned')
VFORK_CASES = {
    'vfork-borrow': (Vfork(FREE), ('publish-parent-kick', 'resume-vfork-parent')),
    'vfork-grant': (Vfork(BORROWER, waiter=True), ('release-with-work', 'resume-vfork-parent',
                                                 'waiter-consumes-grant')),
    'vfork-late-enqueue': (Vfork(FREE, waiter=True, granted=True, resched=True),
                           ('waiter-consumes-grant', 'release-with-work', 'resume-vfork-parent')),
}


ENT_NEW, ADMITTED, OWNED, ENT_DONE = range(4)
PROBE_NEW, PROBE_SCAN, PROBE_CONFIRM, PROBE_DONE = range(4)


class Confirm(NamedTuple):
    entrants: tuple = (ENT_NEW, ENT_NEW)
    probe: int = PROBE_NEW
    attempts: int = 2


def confirm_steps(s, mutation):
    owned = OWNED in s.entrants
    publishing = ADMITTED in s.entrants  # this entrant holds cpu_lock
    for cpu, pc in enumerate(s.entrants):
        if pc == ENT_NEW and not publishing:
            label = 'admit-before-owner' if s.probe == PROBE_NEW else 'reject-after-close'
            phase = ADMITTED if s.probe == PROBE_NEW else ENT_DONE
            yield label, s._replace(entrants=at(s.entrants, cpu, phase)), None
        elif pc == ADMITTED:
            yield 'publish-owner', s._replace(entrants=at(s.entrants, cpu, OWNED)), None
        elif pc == OWNED and not publishing:
            yield 'release-owner', s._replace(entrants=at(s.entrants, cpu, ENT_DONE)), None
    if s.probe == PROBE_NEW:
        yield 'close-admission', s._replace(probe=PROBE_SCAN), None
    elif s.probe == PROBE_SCAN:
        if owned:
            yield 'scan-sees-owner', busy(s), None
        else:
            yield 'scan-sees-free', s._replace(probe=PROBE_CONFIRM), None
    elif s.probe == PROBE_CONFIRM:
        if publishing and mutation != 'skip_confirm_trylock':
            yield 'trylock-busy', busy(s), None
        elif owned:
            yield 'rescan-sees-owner', busy(s), None
        else:
            yield 'confirm-quiet', s._replace(probe=PROBE_DONE), 'FALSE_QUIET' if publishing else None


def busy(s):
    return s._replace(attempts=s.attempts - 1,
                      probe=PROBE_SCAN if s.attempts > 1 else PROBE_DONE)


def confirm_check(s, terminal):
    if terminal and (s.probe != PROBE_DONE or any(pc != ENT_DONE for pc in s.entrants)):
        return 'STUCK_CONFIRM'
    return None


def explore(s0, steps, check):
    parent = {s0: (None, 'initial')}
    todo = deque([s0])
    covered = set()
    while todo:
        s = todo.popleft()
        advanced = False
        for label, t, bad in steps(s):
            advanced = True
            covered.add(label)
            if t not in parent:
                parent[t] = (s, label)
                todo.append(t)
            bad = bad or check(t, False)
            if bad:
                return len(parent), covered, bad, trace(parent, s) + [(label, t)]
        if not advanced:
            bad = check(s, True)
            if bad:
                return len(parent), covered, bad, trace(parent, s)
    return len(parent), covered, None, ()


def trace(parent, s):
    path = []
    while s is not None:
        prev, label = parent[s]
        path.append((label, s))
        s = prev
    return path[::-1]


LEASE_CASES = {
    'fifo': ((ANY, ANY, ANY, ANY), False, ('post-with-fifo-tail', 'take-any-grant', 'consume-counted-unit')),
    'target': ((ANY, ANY, ANY, TARGET), False, ('reserve-target-contended', 'take-target-grant')),
    'control': ((ANY, ANY, CONTROL, CONTROL), False, ('reserve-control', 'take-any-grant')),
    'dead': ((ANY, ANY, CONTROL), True, ('dead-cancel', 'cancel-inflight-grant', 'dead-return-granted')),
}
WAKE_COVERAGE = ('arm-idle', 'resume-notified-free', 'resume-lost-borrow-race',
                 'resume-with-two-posts', 'defer-kick', 'irq-enable-flush',
                 'cpu-relax-flush', 'put-flush-deferred')
CONFIRM_COVERAGE = ('trylock-busy', 'rescan-sees-owner', 'confirm-quiet')
MUTANTS = {
    'ignore_owner': ('fifo', 'TOKEN_OWNERSHIP'),
    'lifo_grant': ('fifo', 'NON_FIFO_GRANT'),
    'drop_fifo_post': ('fifo', 'STARVED_WAITER'),
    'skip_control_reservation': ('control', 'CONTROL_BEFORE_TOKEN'),
    'skip_gate_retire': ('dead', 'GATE_IMBALANCE'),
    'publish_free_before_arm': ('wake-1', 'LOST_IDLE_WAKE'),
    'flush_before_rq_unlock': ('wake-1', 'POST_UNDER_RQ_LOCK'),
    'skip_confirm_trylock': ('confirm', 'FALSE_QUIET'),
    'eager_entry_pass': ('lazy-entry', 'DETACHED_SCHED_PASS'),
    'eager_exit_pass': ('lazy-entry', 'DETACHED_SCHED_PASS'),
    'attach_without_sleep': ('lazy-entry', 'ATTACHED_WITHOUT_SLEEP'),
    'enqueue_detached_wake': ('lazy-sleep', 'DETACHED_WAKE_ENQUEUED'),
    'clear_on_cpu_early': ('lazy-entry', 'ON_CPU_CLEARED_WITH_TOKEN'),
    'wake_hands_token': ('direct-sleep', 'DIRECT_WAKE_REASSIGNED_TOKEN'),
    'report_rcu_under_rq_lock': ('direct-sleep', 'DIRECT_RCU_UNDER_LOCK'),
    'check_pinned_mask': ('pinned-retry', 'PINNED_RESUME_RETRY_LOOP'),
    'retry_pinned_on_allowed': ('pinned-retry', 'PINNED_RESUME_RETRY_LOOP'),
    'borrow_with_runnable_parent': ('vfork-borrow', 'BORROWED_WITH_RUNNABLE_PARENT'),
    'grant_before_kernel_work': ('vfork-grant', 'GRANTED_WITH_KERNEL_WORK'),
    'refuse_busy_grant': ('vfork-late-enqueue', 'STRANDED_VFORK'),
    'skip_timer_rearm': ('timer-rearm', 'LOST_TIMER_DEADLINE'),
    'identity_free_before_rcu': ('identity-rcu', 'RCU_EARLY_FREE'),
    'identity_ignore_generation': ('identity-rcu', 'WRONG_GENERATION'),
    'run_before_current': ('current-record', 'LINUX_WITHOUT_CURRENT'),
    'no_owner_rescan': ('current-record', 'HANDOFF_OWNER_LOST'),
}


class IdentitySnapshot(NamedTuple):
    reader: int = 0  # new, RCU held, lookup done, copy done, unlocked
    writer: int = 0  # registered, unlinked, call_rcu queued, freed, reused
    registered: bool = True
    generation: int = 7
    accepted: bool = False
    observed: int = 0


def identity_steps(s, mutation):
    if s.reader == 0:
        yield 'identity-rcu-lock', s._replace(reader=1), None
    if s.reader == 1:
        matches = s.registered and (s.generation == 7 or
                                    mutation == 'identity_ignore_generation')
        yield 'identity-registry-check', s._replace(reader=2, accepted=matches), None
    if s.reader == 2:
        if s.accepted:
            yield 'identity-read-task', s._replace(reader=3, observed=s.generation), None
        else:
            yield 'identity-reject', s._replace(reader=3), None
    if s.reader == 3:
        yield 'identity-rcu-unlock', s._replace(reader=4), None
    if s.writer == 0:
        yield 'registry-unlink', s._replace(writer=1, registered=False), None
    if s.writer == 1:
        yield 'schedule-rcu-reclaim', s._replace(writer=2), None
    if s.writer == 2 and (s.reader in (0, 4) or
                          mutation == 'identity_free_before_rcu'):
        yield 'rcu-reclaim', s._replace(writer=3), (
            'RCU_EARLY_FREE' if s.reader in (1, 2, 3) else None)
    if s.writer == 3:
        yield 'reuse-address', s._replace(writer=4, registered=True, generation=8), None


def identity_check(s, terminal):
    if s.accepted and s.observed and s.observed != 7:
        return 'WRONG_GENERATION'
    if terminal and (s.reader != 4 or s.writer != 4):
        return 'STRANDED_IDENTITY'
    return None


IDENTITY_COVERAGE = ('identity-rcu-lock', 'identity-registry-check',
                     'identity-read-task', 'identity-reject',
                     'registry-unlink', 'schedule-rcu-reclaim',
                     'rcu-reclaim', 'reuse-address')


def identity_source_order():
    from pathlib import Path

    source = (Path(__file__).resolve().parents[1] /
              'kernel/arch/lkl/kernel/external_handles.inc').read_text()
    body = source.split('static int external_task_get_identity(', 1)[1].split(
        'int lkl_external_task_get_identity(', 1)[0]
    return (body.index('rcu_read_lock();') <
            body.index('external_registry_lock_irqsave(flags);') <
            body.index('identity->pid = task_tgid_nr(task);') <
            body.index('rcu_read_unlock();'))


class CurrentRecord(NamedTuple):
    phase: int = 0
    ti_cpu: int = -1


def current_record_steps(s, mutation):
    if s.phase == 0:
        yield 'publish-record', s._replace(phase=1), None
    if s.phase == 1:
        yield 'install-bootstrap-ti', s._replace(phase=2, ti_cpu=0), None
        if mutation == 'run_before_current':
            yield 'run-before-bootstrap-ti', s, 'LINUX_WITHOUT_CURRENT'
    if s.phase == 2:
        yield 'run-linux', s._replace(phase=3), None
    if s.phase == 3:
        # The waker publishes this td as owner of CPU1, but never writes
        # its record. The waking td's old TI still refers to CPU0.
        yield 'handoff-publish-owner', s._replace(phase=4), None
    if s.phase == 4:
        owners = (None, 'self')
        hinted = owners[s.ti_cpu] == 'self'
        owns = hinted or (mutation != 'no_owner_rescan' and 'self' in owners)
        yield 'owner-check-with-old-ti', s._replace(phase=5), (
            None if owns else 'HANDOFF_OWNER_LOST')
    if s.phase == 5:
        yield 'reinstall-on-waking-thread', s._replace(phase=6, ti_cpu=1), None
    if s.phase == 6:
        yield 'unbind-current', s._replace(phase=7, ti_cpu=-1), None


def current_record_check(s, terminal):
    if terminal and (s.phase != 7 or s.ti_cpu != -1):
        return 'CURRENT_NOT_CLEARED'
    return None


CURRENT_COVERAGE = ('publish-record', 'install-bootstrap-ti', 'run-linux',
                    'handoff-publish-owner', 'owner-check-with-old-ti',
                    'reinstall-on-waking-thread', 'unbind-current')


def run(case, mutation=None):
    if case in LEASE_CASES:
        roles, dead, _ = LEASE_CASES[case]
        return explore(Lease(callers=((NEW, NONE),) * len(roles)),
                       lambda s: lease_steps(s, roles, dead, mutation),
                       lambda s, terminal: lease_check(s, roles, terminal))
    if case in LAZY_CASES:
        direct, sleep, _ = LAZY_CASES[case]
        return explore(Lazy(), lambda s: lazy_steps(s, direct, sleep, mutation),
                       lambda s, terminal: lazy_check(s, terminal, direct, sleep))
    if case == 'pinned-retry':
        return explore(PinnedRetry(), lambda s: pinned_retry_steps(s, mutation), pinned_retry_check)
    if case == 'identity-rcu':
        return explore(IdentitySnapshot(), lambda s: identity_steps(s, mutation),
                       identity_check)
    if case in VFORK_CASES:
        initial, _ = VFORK_CASES[case]
        return explore(initial, lambda s: vfork_steps(s, mutation), vfork_check)
    if case == 'confirm':
        return explore(Confirm(), lambda s: confirm_steps(s, mutation), confirm_check)
    if case == 'timer-rearm':
        return explore(TimerInterleave(),
                       lambda s: timer_interleaving_steps(s, mutation),
                       timer_interleaving_check)
    if case == 'current-record':
        return explore(CurrentRecord(),
                       lambda s: current_record_steps(s, mutation),
                       current_record_check)
    return explore(Wake(remaining=int(case[-1])), lambda s: wake_steps(s, mutation), wake_check)


def report(case, mutation=None, expected=None, required=()):
    n, covered, bad, path = run(case, mutation)
    missing = set(required) - covered
    ok = bad == expected and not missing
    print(f"{'ok' if ok else 'FAIL'} {case} {mutation or 'clean'}: {n} states, {bad or 'no violations'}")
    if missing:
        print('  missing transitions:', ', '.join(sorted(missing)))
    if path:
        for label, s in path:
            print('  ', label, s)
    return ok


def nap_site_model():
    """Distinct wait sites and CPUs retain their own durations and unsafe counts."""
    slots = {}
    for cpu, site, duration in ((0, 'spin_lock', 100), (0, 'csd', 300),
                                (1, 'spin_lock', 200), (0, 'spin_lock', None)):
        stat = slots.setdefault((cpu, site), [0, 0, 0, 0])
        if duration is None:
            stat[3] += 1
        else:
            stat[0] += 1
            stat[1] += duration
            stat[2] = max(stat[2], duration)
    assert slots[(0, 'spin_lock')] == [1, 100, 100, 1]
    assert slots[(0, 'csd')] == [1, 300, 300, 0]
    assert slots[(1, 'spin_lock')] == [1, 200, 200, 0]
    return True


def relax_policy_model():
    """Exercise the episode clock, graded waits, count backstop and DEAD wake."""
    class Wait:
        def __init__(self):
            self.return_at = None
            self.start = 0
            self.count = 0
            self.sleep = 0

        def call(self, entry, work=0, unsafe=False):
            if self.return_at is None or entry - self.return_at > 20:
                self.start, self.sleep = entry, 0
            self.count += 1
            delay = (50 if self.count >= 4096 else
                     min(self.sleep * 2, 1000) if self.sleep and entry - self.start >= 20 else
                     50 if entry - self.start >= 20 else 0)
            if delay and not unsafe:
                self.count, self.sleep = 0, delay
            self.return_at = entry + work + (delay if not unsafe else 0)
            if delay and not unsafe:
                self.start = self.return_at
            return delay
    w = Wait()
    assert w.call(0, work=100) == 0
    assert w.call(100) == 50  # IRQ work consumes the bound; it cannot reset the episode.
    assert w.call(150) == 0  # A completed sleep starts another bounded spin burst.
    assert w.call(170) == 100  # Same wait episode; sleep grade still increases.
    for expected in (200, 400, 800, 1000):
        assert w.call(w.return_at) == 0
        assert w.call(w.return_at + 20) == expected
    w = Wait()
    for i in range(4095):
        assert w.call(i * 21) == 0  # Each gap starts another episode.
    assert w.call(4095 * 21) == 50
    assert w.count == 0
    w = Wait()
    assert w.call(0) == 0
    assert w.call(20, unsafe=True) == 50
    assert w.count == 2  # An unsafe attempt must not reset the backstop.
    dead = False
    w = Wait()
    for now in (0, 20, 70):
        if w.call(now):
            dead = True  # A sleeping waiter observes DEAD on its next wake.
            break
    assert dead
    return True


class TimerInterleave(NamedTuple):
    now: int = 0
    owner: int = CARRIER
    latch: int = RUNNING
    posts: int = 0
    pending: int = 3  # hrtimers due at logical times 1 and 2
    callout_due: int = 1
    host_irq: bool = False
    events: bool = False


def timer_interleaving_steps(s, mutation):
    if s.now < 2:
        yield 'clock-advance', s._replace(now=s.now + 1), None
    if s.owner == CARRIER and s.latch == RUNNING and not s.events:
        yield 'arm-idle', s._replace(latch=WAITING), None
    if s.owner == CARRIER and s.latch == WAITING:
        notified = s.events
        yield 'publish-free-recheck', s._replace(
            owner=FREE, latch=NOTIFIED if notified else WAITING,
            posts=s.posts + int(notified)), None
    if s.callout_due and s.now >= s.callout_due:
        yield 'native-fire', s._replace(callout_due=0, host_irq=True), None
    if s.host_irq:
        notify = s.owner == FREE and s.latch == WAITING
        yield 'host-dispatch', s._replace(
            host_irq=False, events=True,
            latch=NOTIFIED if notify else s.latch,
            posts=s.posts + int(notify)), None
    if s.owner == FREE and s.posts:
        yield 'resume-carrier', s._replace(
            owner=CARRIER, latch=RUNNING, posts=s.posts - 1), None
    if s.owner == CARRIER and s.latch == RUNNING and s.events:
        expired = (1 if s.now >= 1 else 0) | (2 if s.now >= 2 else 0)
        pending = s.pending & ~expired
        due = 2 if pending and mutation != 'skip_timer_rearm' else 0
        label = ('expire-second' if not pending else
                 'rearm-second' if due else 'expire-first')
        yield label, s._replace(events=False, pending=pending,
                                callout_due=due), None


def timer_interleaving_check(s, terminal):
    if s.posts != int(s.latch == NOTIFIED):
        return 'BAD_TIMER_WAKE_POST'
    if terminal and s.pending:
        return 'LOST_TIMER_DEADLINE'
    return None


TIMER_COVERAGE = ('arm-idle', 'publish-free-recheck', 'native-fire',
                  'host-dispatch', 'resume-carrier', 'rearm-second',
                  'expire-second')


def carrier_schedule_model():
    """A perpetually rescheduled carrier must reach its outer event pump."""
    from pathlib import Path
    from _src import read_source

    root = Path(__file__).resolve().parents[1]
    source = read_source(root, 'kernel/kernel/sched/core.c')
    begin = source.index('static __always_inline void __schedule_loop(int sched_mode)')
    end = source.index('} while (need_resched());', begin)
    loop = source[begin:end]
    enabled = loop.index('sched_preempt_enable_no_resched();')
    leave = loop.index('need_resched() && lkl_cpu_is_idle_host(current)')
    poll = loop.index('lkl_cpu_poll_irqs();', leave)
    if not enabled < leave < poll:
        return False

    def schedule(carrier, wakes, posted_at):
        pending = posted_at == 0
        for pass_number, resched in enumerate(wakes, 1):
            pending |= posted_at == pass_number
            if carrier and resched:
                # The caller's idle loop will poll before scheduling again.
                return pass_number, pending, True
            if pending:
                pending = False
            if not resched:
                return pass_number, pending, True
        return len(wakes), pending, False

    for wake_bits in range(8):
        wakes = tuple(bool(wake_bits & (1 << bit)) for bit in range(3))
        for arrival in range(4):
            carrier_passes, pending, returned = schedule(True, wakes, arrival)
            if not returned or carrier_passes != 1:
                return False
            # The next operation in idle_host_task_loop is poll_irqs().
            if pending and arrival <= carrier_passes:
                pending = False
            if pending and arrival <= carrier_passes:
                return False
            passes, pending, returned = schedule(False, wakes, arrival)
            if arrival <= passes and pending:
                return False
            if not returned and not all(wakes):
                return False
    return True

def parked_attach_reentry_model():
    """IRQ drain must not recursively attach a task during its first attach."""
    from pathlib import Path
    from _src import read_source

    root = Path(__file__).resolve().parents[1]
    source = read_source(root, 'kernel/arch/lkl/kernel/threads.c')
    begin = source.index('static void lkl_bind_host_task(')
    end = source.index('\nretry:', begin)
    attach = source[begin:end]
    start = attach.index('if (attach) {')
    attach = attach[start:]
    drop = attach.index('mmdrop_lazy_tlb(mm);')
    mask = attach.index('local_irq_save(irq_flags);')
    place = attach.index('lkl_sched_attach_parked(task, tid)')
    identity = attach.index('lkl_thread_token_enter(cpu);')
    unmask = attach.index('local_irq_restore(irq_flags);', identity)
    check = attach.index('READ_ONCE(task->thread.ext_user_parked)')
    if not drop < mask < check < place < identity < unmask:
        return False
    already_bound = attach[check:place]
    if not all(term in already_bound for term in (
        'current == task', 'READ_ONCE(ti->tid) == tid',
        'READ_ONCE(task->on_cpu)', 'READ_ONCE(task->on_rq)',
        'return;')):
        return False

    def survives_interrupt(restore_at):
        for arrival in ('before-rcu', 'after-rcu', 'after-place', 'after-identity'):
            parked, bound, pending = True, False, False
            for stage in ('before-rcu', 'after-rcu', 'after-place',
                          'after-identity'):
                pending |= stage == arrival
                if stage == 'after-place':
                    parked = False
                if stage == 'after-identity':
                    bound = True
                if pending and stage == restore_at:
                    # Restoring IRQs invokes the scheduler while the outer
                    # attach is still on this native thread's stack.
                    if parked or not bound:
                        return False
                    pending = False
        return True

    return survives_interrupt('after-identity') and not survives_interrupt(
        'after-rcu')


def carrier_capacity_model(saturate):
    """Model 16(a): the physical slot, a FIFO grant, and delayed posters.

    Both receivers use the same down operation. Idle can proceed on either
    wake; the switch receiver loops until scheduler publication. A delayed
    idle post may still arrive after the receiver re-arms.
    """
    from itertools import permutations

    for receiver in ('idle', 'switch'):
        for order in permutations(('kick', 'publish', 'post', 'down', 'take')):
            if order.index('post') < order.index('publish'):
                continue
            if order.index('take') < order.index('down'):
                continue
            available = 0
            for _ in range(32):
                queued = granted = ready = resumed = False
                for step in order:
                    if step == 'publish':
                        ready = True
                    elif step in ('kick', 'post'):
                        if queued:
                            queued, granted = False, True
                        elif not (saturate and available):
                            available += 1
                    elif step == 'down':
                        if available:
                            available -= 1
                            granted = True
                        else:
                            queued = True
                    elif granted:
                        granted = False
                        resumed = receiver == 'idle' or ready
                        if not resumed:
                            if available:
                                available -= 1
                                granted = True
                            else:
                                queued = True
                    if available > 1:
                        return False
                if not resumed:
                    if not (granted or available) or not ready:
                        return False
                    if not granted:
                        available -= 1
    return True


class Carrier(NamedTuple):
    owner: int = 0                  # free, predecessor, carrier
    switch: int = 0                 # dequeue, nominate, transfer, finish, READY
    kick: int = 0                   # unprepared, checked free, credit published
    pending: int = 0
    posted: int = 0
    granted: int = 0
    ready: bool = False
    retire: bool = False
    dead: bool = False
    closed: bool = False
    cancelled: bool = False
    resumed: bool = False
    exited: bool = False
    cycle: int = 0
    fresh: bool = False
    on_cpu: bool = False
    waker: int = 0                  # none, IRQ-off spin, resolved


def carrier_steps(s, receiver, dying, mutation):
    def move(label, **kw):
        return label, s._replace(**kw), None

    def publish(label, **kw):
        outstanding = s.pending + s.posted + s.granted
        post = not outstanding or mutation == 'dual-post'
        return move(label, pending=s.pending + post, **kw)

    if not s.closed:
        yield move('shutdown', closed=True)
    if not s.dead:
        yield move('DEAD', dead=True, closed=True)
    if s.resumed and s.cycle < 2 and s.waker != 1:
        yield ('rearm', Carrier(kick=int(s.kick == 1), dead=s.dead,
                                closed=s.closed, cycle=s.cycle + 1), None)
    if not dying and 1 <= s.switch <= 3 and s.waker == 0:
        yield move('remote-waker-irq-off', waker=1)
    if s.waker == 1 and not s.on_cpu:
        yield move('remote-waker-resolved', waker=2)
    if not s.exited and not s.resumed:
        if not s.owner and s.kick == 0 and not s.closed:
            yield move('kick-checked', kick=1)
        if s.kick == 1 and not s.cancelled:
            yield publish('kick-publish', kick=2)
        if s.switch == 0 and not s.owner and not s.closed:
            yield move('dequeue', owner=1, switch=1, on_cpu=True)
        if s.switch == 1:
            yield move('nominate', switch=2)
        if s.switch == 2:
            yield move('transfer', owner=2, switch=3)
        if s.switch == 3:
            yield move('finish-predecessor' if not dying else 'publish-dying-prev',
                       switch=4, on_cpu=dying)
        if s.switch == 4:
            yield publish('ready-on-grant' if s.granted else
                          'ready-on-pending' if s.pending else 'ready-publish',
                          switch=5, ready=True)
        if s.closed and not s.owner and not s.pending and s.kick != 1 and not s.retire:
            yield publish('retire-with-credit' if s.posted or s.granted else 'retire',
                          retire=True)
        if s.dead and not s.posted and not s.granted:
            if not s.owner or mutation == 'cancel-predecessor' and s.owner == 1:
                yield move('cancel-before-nomination', cancelled=True, exited=True)
            elif s.switch < 5 or s.pending:
                yield move(f'defer-cancel-{s.switch}')
                if s.switch == 1 and s.waker == 1:
                    yield move('defer-cancel-dequeued-waker')
        if s.posted and not s.granted:
            yield move('down', posted=s.posted - 1, granted=1)
        if s.granted:
            if s.retire:
                yield move('retire-ack', granted=0, retire=False, exited=True)
            elif s.ready:
                yield move('incoming-finish' if dying else 'resume',
                           granted=0, ready=False, resumed=True, on_cpu=False)
            else:
                yield move(f'{receiver}-kick-ack-{s.switch}', granted=0)
                if receiver == 'idle' and not s.owner and not s.closed:
                    yield move('idle-fresh-claim', owner=2, granted=0,
                               resumed=True, fresh=True)
    if s.pending:
        yield move('physical-post', pending=s.pending - 1, posted=s.posted + 1)


def carrier_credit_check(s, terminal):
    if s.pending + s.posted + s.granted > 1:
        return 'carrier credit overflow'
    if s.cancelled and s.owner:
        return 'cancelled a dequeued predecessor'
    if s.resumed and (s.owner != 2 or not s.fresh and s.switch != 5):
        return 'resumed before predecessor publication'
    if s.switch == 5 and not s.resumed and not (s.pending or s.posted or s.granted):
        return 'lost scheduler wake'
    if s.waker == 2 and s.on_cpu:
        return 'remote waker passed on_cpu prematurely'
    if terminal and s.owner and not s.resumed:
        return 'lost scheduler wake'
    if terminal and s.retire and not s.exited:
        return 'lost retirement wake'
    return None


def carrier_credit_model():
    ok = True
    for receiver in ('idle', 'switch'):
        for dying in (False, True):
            for mutation, expected in ((None, None),
                                       ('dual-post', 'carrier credit overflow'),
                                       ('cancel-predecessor', 'cancelled a dequeued predecessor')):
                states, covered, bad, path = explore(
                    Carrier(), lambda s: carrier_steps(s, receiver, dying, mutation),
                    carrier_credit_check)
                required = {'kick-checked', 'ready-on-grant', 'ready-on-pending',
                            'retire-with-credit', 'cancel-before-nomination',
                            *(f'defer-cancel-{phase}' for phase in (1, 2, 3, 4, 5)),
                            f'{receiver}-kick-ack-3',
                            'rearm', 'incoming-finish' if dying else 'resume'}
                if receiver == 'idle':
                    required.add('idle-fresh-claim')
                if not dying:
                    required.update(('remote-waker-irq-off', 'remote-waker-resolved',
                                     'defer-cancel-dequeued-waker'))
                missing = required - covered if mutation is None else set()
                match = bad == expected and not missing
                print('OK' if match else 'FAIL', 'carrier-credit', receiver, dying,
                      mutation, states, bad, sorted(missing))
                if not match and path:
                    print(path)
                ok &= match
    return ok


def carrier_lifetime_model():
    """The HALT watchdog, carrier retry and host quiet budget are independent."""
    for drain in (None, 950, 1050):
        for closure in ('advisory', 'shutdown-cleanup', 'shutdown-worker-DEAD'):
            pin = True                   # kick winner delayed before physical up
            destroyed = unregistered = joined = False
            quiet_at = None
            for now in range(0, 3100, 50):
                busy = drain is None or now < drain
                if closure == 'shutdown-cleanup' and not busy and not pin:
                    destroyed = unregistered = True
                if not busy and quiet_at is None:
                    # Can cancel without lock access even if shutdown never
                    # reaches unregister; start DEAD's quiet timer only now.
                    quiet_at = now
                assert not (destroyed and pin)
                if now == 1100:
                    assert not destroyed
                    pin = False
                if quiet_at is not None and now == 1200:
                    joined = True        # successful join, not attempted join
                assert not joined or quiet_at is not None
                if now == 1000:
                    watchdog_failed = busy
            assert watchdog_failed == (drain is None or drain > 1000)
            assert quiet_at == drain
            assert not unregistered or closure == 'shutdown-cleanup' and joined
            assert joined == (drain is not None)
    return True


def main():
    from smp_token_model_advisory import selftest as advisory_model
    from smp_owner_split_model import selftest as owner_split_model

    cases = (*LEASE_CASES, 'wake-1', 'wake-2', 'confirm', *LAZY_CASES, 'pinned-retry', *VFORK_CASES, 'timer-rearm')
    cases += ('identity-rcu',)
    cases += ('current-record',)
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument('--case', choices=cases + ('carrier-schedule', 'parked-attach', 'owner-split', 'advisory'))
    p.add_argument('--mutation', choices=MUTANTS)
    p.add_argument('--selftest', action='store_true')
    a = p.parse_args()
    if a.selftest:
        ok = True
        for case in cases:
            if case in LEASE_CASES:
                required = LEASE_CASES[case][2]
            elif case in LAZY_CASES:
                required = LAZY_CASES[case][2]
            elif case == 'identity-rcu':
                required = IDENTITY_COVERAGE
            elif case == 'timer-rearm':
                required = TIMER_COVERAGE
            elif case == 'pinned-retry':
                required = PINNED_COVERAGE
            elif case in VFORK_CASES:
                required = VFORK_CASES[case][1]
            elif case == 'current-record':
                required = CURRENT_COVERAGE
            else:
                required = CONFIRM_COVERAGE if case == 'confirm' else WAKE_COVERAGE
            ok &= report(case, required=required)
        for mutation, (case, expected) in MUTANTS.items():
            ok &= report(case, mutation, expected)
        ok &= nap_site_model()
        ok &= relax_policy_model()
        ok &= carrier_schedule_model()
        ok &= parked_attach_reentry_model()
        ok &= carrier_capacity_model(True) and not carrier_capacity_model(False)
        ok &= carrier_credit_model()
        ok &= carrier_lifetime_model()
        ok &= owner_split_model()
        ok &= advisory_model()
        ok &= identity_source_order()
        print('RESULT', 'OK' if ok else 'FAIL')
        return 0 if ok else 1
    if a.case == 'owner-split':
        return 0 if owner_split_model() else 1
    if a.case == 'advisory':
        return 0 if advisory_model() else 1
    if a.case == 'identity-rcu' and not identity_source_order():
        print('FAIL identity-rcu: missing RCU coverage in source')
        return 1
    if a.case == 'carrier-schedule':
        ok = carrier_schedule_model()
        print('RESULT', 'OK' if ok else 'FAIL')
        return 0 if ok else 1
    if a.case == 'parked-attach':
        ok = parked_attach_reentry_model()
        print('RESULT', 'OK' if ok else 'FAIL')
        return 0 if ok else 1
    if a.mutation:
        return 0 if report(a.case or MUTANTS[a.mutation][0], a.mutation) else 1
    return 0 if all([report(case) for case in ((a.case,) if a.case else cases)]) else 1


if __name__ == '__main__':
    sys.exit(main())
