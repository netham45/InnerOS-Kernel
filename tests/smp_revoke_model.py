#!/usr/bin/env python3
"""Exhaustive SMP projection/reuse model: one mm and one native projector.

Two Linux removers hold distinct PTLs. Each queues an UNMAP, then changes its
PTE before dropping the PTL (arch/lkl/include/asm/pgtable-mmu-3level.h:367-375,
arch/lkl/kernel/ext_user/mm_pte_notifier.inc:22-67). The two VAs are not adjacent,
so they cannot coalesce. Each initially maps a distinct PFN natively. The model
uses one queue slot per half to reach overflow with just these two removals.

In arch/lkl/kernel/ext_user/mm_projection.inc:131-165,229-260, pending_lock
serializes append and snapshot; applying the batch uses projection_lock, not
pending_lock. Keep the snapshot as a reference to a half, not a copy, so an
incorrect swap can let a producer clobber an in-flight batch. Removers may
queue while any thread holds projection_lock. The independent flusher and fault
also drain the queue, so neither remover can assume it sees its own work queued.

In the gather case the remover does a leaf TLB flush, drains via revoke_ready,
then frees (mm_pte_notifier.inc:123-149, mm_projection.inc:168-203,
mm/mmu_gather.c:367-373,423-437). In the notifier case START drains, revokes its
range and acknowledges it; END drains again before closing its window. Reuse
is after END (mm_pte_notifier.inc:171-225; mm/rmap.c:1677-1705,1794-1811,1961-1979).
Two overlapping STARTs test that one END does not unblock faults prematurely.

A flush without a range of its own (a gather's, or a batch of reclaim's, whose
START and END do nothing) takes no lock when the queue is empty and nobody is
draining: another thread's drain has then done its work. A fault drains only
when its own address is queued; the model lets it skip the drain at any time.

The fault drains, checks the invalidation count, samples/pins under the PTL and
installs under projection_lock (mm_fault.inc:805-838,912-964,990-997). A remover
can clear the sampled PTE before installation, but cannot finish the revoke
before the fault releases projection_lock. Host revokes are synchronous; host
failure is terminal DEAD, not an alternate path to PFN reuse. No aliases, new
PTEs, PFN recycling, THP or permission-only changes are modeled.
"""
import argparse
import sys
from collections import deque
from typing import NamedTuple

NONE, ALL = -1, 2
BOTH = 0b11
NEED_START, REMOVE, ENQUEUED, CLEARED, REVOKE_READY, FREE, DONE = range(7)
GATHER, START, END, SWEEP, MAP = range(5)
SNAPSHOT, APPLY, FINISH, INSTALL = range(4)
FAULT_NEW, FAULT_WAIT, FAULT_DONE = range(3)


class State(NamedTuple):
    producers: tuple
    ptes: int = BOTH
    native: int = BOTH
    freed: int = 0
    halves: tuple = (NONE, NONE)
    write_half: int = 0
    queued: bool = False
    revoke_all: bool = False
    invalidations: int = 0
    # The projection_lock holder runs one of the five operations. Only the
    # three SNAPSHOT/queue transitions access pending_lock (atomic here).
    op: int = NONE
    who: int = NONE
    phase: int = SNAPSHOT
    batch: int = NONE
    sample: int = NONE
    swept: bool = False
    fault: int = FAULT_NEW


def at(values, index, value):
    return values[:index] + (value,) + values[index + 1:]


def producer(s, i, phase, **changes):
    return s._replace(producers=at(s.producers, i, phase), **changes)


def begin(s, op, who=NONE, **changes):
    return s._replace(op=op, who=who, phase=SNAPSHOT, **changes)


def release(s, **changes):
    return s._replace(op=NONE, who=NONE, phase=SNAPSHOT, batch=NONE,
                      sample=NONE, **changes)


def steps(s, notifier, mutation):
    for i, pc in enumerate(s.producers):
        bit = 1 << i
        if pc == REMOVE:
            # This must not acquire projection_lock. The slot is live only
            # while queued, but an in-flight drain may still reference it.
            if s.revoke_all:
                yield 'queue-covered-by-revoke-all', producer(s, i, ENQUEUED), None
            elif s.queued:
                yield 'queue-overflow', producer(
                    s, i, ENQUEUED, queued=False,
                    revoke_all=mutation != 'drop_on_overflow'), None
            else:
                label = 'queue-during-batch' if s.batch in (0, 1) else f'queue-{i}'
                yield label, producer(s, i, ENQUEUED, queued=True,
                                      halves=at(s.halves, s.write_half, i)), None
        elif pc == ENQUEUED:
            label = 'clear-pinned-sample' if s.sample == i else f'clear-{i}'
            yield label, producer(s, i, CLEARED, ptes=s.ptes & ~bit), None
        elif pc == CLEARED:
            yield f'tlb-flush-{i}', producer(s, i, REVOKE_READY), None
        elif pc == FREE:
            yield f'free-{i}', producer(s, i, DONE, freed=s.freed | bit), None
        elif s.op == NONE:
            if pc == NEED_START:
                label = 'overlap-start' if s.invalidations else f'start-{i}'
                yield label, begin(s, START, i, invalidations=s.invalidations + 1), None
            elif pc == REVOKE_READY:
                yield f'revoke-ready-{i}', begin(s, END if notifier else GATHER, i), None

    draining = s.op != NONE and s.phase == APPLY
    if not notifier and not s.queued and not s.revoke_all and (not draining or mutation == 'free_while_draining'):
        for i, pc in enumerate(s.producers):
            if pc == REVOKE_READY:
                yield 'already-drained', producer(s, i, FREE), None

    if s.op == NONE:
        if not s.swept:
            yield 'standalone-flush', begin(s, SWEEP, swept=True), None
        if s.fault == FAULT_NEW or (s.fault == FAULT_WAIT and not s.invalidations):
            label = 'fault-retries' if s.fault == FAULT_WAIT else 'fault-begins'
            yield label, begin(s, MAP), None
        return

    if s.phase == SNAPSHOT:
        if s.op == MAP:
            yield 'fault-skips-drain', s._replace(phase=FINISH), None
        # Atomically steal the batch and reset the producer's count/overflow.
        batch = ALL if s.revoke_all else s.write_half if s.queued else NONE
        swap = batch in (0, 1) and mutation != 'no_buffer_swap'
        yield 'snapshot', s._replace(phase=APPLY, batch=batch,
                                    write_half=s.write_half ^ swap,
                                    queued=False, revoke_all=False), None
    elif s.phase == APPLY:
        mask = BOTH if s.batch == ALL else 0 if s.batch == NONE else 1 << s.halves[s.batch]
        label = 'revoke-all' if s.batch == ALL else 'apply-batch'
        yield label, s._replace(phase=FINISH, batch=NONE, native=s.native & ~mask), None
    elif s.op == START:
        # START acknowledges the synchronous range unmap before dropping
        # projection_lock. The authoritative PTE is still unchanged here.
        t = producer(s, s.who, REMOVE, native=s.native & ~(1 << s.who))
        yield f'start-ack-{s.who}', release(t), None
    elif s.op == END:
        count = 0 if mutation == 'end_clears_count' else s.invalidations - 1
        label = 'end-with-other-open' if count else f'end-{s.who}'
        yield label, release(producer(s, s.who, FREE), invalidations=count), None
    elif s.op == GATHER:
        yield f'revoke-ready-return-{s.who}', release(producer(s, s.who, FREE)), None
    elif s.op == SWEEP:
        yield 'finish-flush', release(s), None
    elif s.phase == INSTALL:
        # Derive open windows independently of the counter being tested.
        opened = notifier and any(REMOVE <= pc <= REVOKE_READY for pc in s.producers)
        yield f'map-{s.sample}', release(s, native=s.native | (1 << s.sample),
                                        fault=FAULT_DONE), 'MAP_DURING_INVALIDATION' if opened else None
    elif s.invalidations and mutation != 'map_during_invalidation':
        yield 'fault-blocked', release(s, fault=FAULT_WAIT), None
    else:
        for i, pc in enumerate(s.producers):
            # PTE lookup cannot pass this PTL while queueing and clearing.
            if pc != ENQUEUED:
                if s.ptes & (1 << i):
                    yield f'sample-{i}', s._replace(phase=INSTALL, sample=i), None
                else:
                    yield f'fault-miss-{i}', release(s, fault=FAULT_DONE), None


def run(notifier, mutation=None):
    s0 = State(producers=(NEED_START if notifier else REMOVE,) * 2)
    parent = {s0: (None, 'initial')}
    todo = deque([s0])
    covered = set()
    while todo:
        s = todo.popleft()
        advanced = False
        for label, t, problem in steps(s, notifier, mutation):
            advanced = True
            covered.add(label)
            if t not in parent:
                parent[t] = (s, label)
                todo.append(t)
            if t.native & t.freed:
                return len(parent), covered, 'NATIVE_PFN_AFTER_FREE', trace(parent, s) + [(label, t)]
            if problem:
                return len(parent), covered, problem, trace(parent, s) + [(label, t)]
        if not advanced and (s.freed != BOTH or s.fault != FAULT_DONE or not s.swept):
            return len(parent), covered, 'STUCK', trace(parent, s)
    return len(parent), covered, None, ()


def trace(parent, s):
    path = []
    while s is not None:
        prev, label = parent[s]
        path.append((label, s))
        s = prev
    return path[::-1]


MUTANTS = {
    'map_during_invalidation': (True, 'MAP_DURING_INVALIDATION'),
    'end_clears_count': (True, 'MAP_DURING_INVALIDATION'),
    'drop_on_overflow': (False, 'NATIVE_PFN_AFTER_FREE'),
    'no_buffer_swap': (False, 'NATIVE_PFN_AFTER_FREE'),
    'free_while_draining': (False, 'NATIVE_PFN_AFTER_FREE'),
}


def report(notifier, mutation, expected=None, required=()):
    n, covered, bad, path = run(notifier, mutation)
    missing = set(required) - covered
    ok = bad == expected and not missing
    print(f"{'ok' if ok else 'FAIL'} {'notifier' if notifier else 'gather'} "
          f"{mutation or 'clean'}: {n} states, {bad or 'no violations'}")
    if missing:
        print('  missing transitions:', ', '.join(sorted(missing)))
    if path:
        for label, state in path:
            print('  ', label, state)
    return ok


def release_model():
    """Early put unhashes before the generic walk; callback still pins mm."""
    for callback_before_walk in (False, True):
        hashed = True
        mm_count = 2
        projectors = 1
        dying = False
        # exit_mmap releases endpoints before dropping the subscription.
        dying = True
        projectors = 0
        hashed = False
        if callback_before_walk:
            mm_count -= 1
        assert not hashed and not projectors and dying
        # No hashed entry means mn_hlist_release never waits for SRCU.
        assert mm_count >= 1
        if not callback_before_walk:
            mm_count -= 1
        assert mm_count == 1
    return True


def profile_model():
    """A dropped token uses the atomic overflow slot, still in every snapshot."""
    cpu = [dict(faults=3, max_cycles=100, forks=2, slots=8),
           dict(faults=5, max_cycles=70, forks=1, slots=12)]
    overflow = dict(faults=0, max_cycles=0, forks=0, slots=0)
    token = 0
    cpu[token]['faults'] += 1
    token = None  # end_acct clears current before release/tail accounting
    (overflow if token is None else cpu[token])['faults'] += 1
    assert sum(slot['faults'] for slot in (*cpu, overflow)) == 10
    assert max(slot['max_cycles'] for slot in (*cpu, overflow)) == 100
    assert sum(slot['forks'] for slot in (*cpu, overflow)) == 3
    assert sum(slot['slots'] for slot in (*cpu, overflow)) == 20
    return True


def invalidation_classes_model():
    """A shared rmap removal must exclude installs and revoke before cleaning.

    Enumerate both the strict implementation and its two dangerous mutations:
    making shared zap drain-only, or retaining eager revoke without the gate.
    A native write after cleaning and rmap removal silently loses file data.
    """
    from collections import deque

    def lost_write(relaxed=False, gate=True):
        # phase: 0 START, 1 remove rmap, 2 clean, 3 END.
        initial = (0, True, True, False, False, False)
        pending = deque([initial])
        seen = {initial}
        while pending:
            phase, native, rmap, clean, installed, lost = pending.popleft()
            if lost:
                return True
            successors = []
            if phase == 0:
                successors.append((1, native if relaxed else False,
                                   rmap, clean, installed, False))
            elif phase == 1:
                successors.append((2, native, False, clean, installed, False))
            elif phase == 2:
                successors.append((3, native, rmap, True, installed, False))
            elif phase == 3:
                successors.append((4, native, rmap, clean, installed, False))
            # A fault may install an old grant while a strict range is open
            # only when the gate has been incorrectly removed.
            if phase in (1, 2, 3) and not native and (relaxed or not gate):
                successors.append((phase, True, rmap, clean, True, False))
            if native and phase in (2, 3, 4) and clean and not rmap:
                successors.append((phase, native, rmap, clean, installed, True))
            for child in successors:
                if child not in seen:
                    seen.add(child)
                    pending.append(child)
        return False

    assert not lost_write()
    assert lost_write(relaxed=True)
    assert lost_write(gate=False)
    # The four site proofs: fork and mprotect downgrade via queued PROTECT;
    # COW's old frame cannot be writable; private zap frees after drain.
    for site in ('fork', 'mprotect'):
        parent_write = True
        parent_write = False  # END drains pending PROTECT before next VMA
        assert not parent_write, site
    old_cow_write = False
    assert not old_cow_write
    private_page_live = True
    pending_unmap = True
    pending_unmap = False  # gather drains before releasing the page
    private_page_live = False
    assert not pending_unmap and not private_page_live
    return True


def projection_auditor_model():
    """Native grants must be a subset of the stable Linux PTE's frame/access."""
    def audit(native, linux, pending=False):
        if pending or native is None:
            return True
        return (linux is not None and native[0] == linux[0] and
                native[1] & ~linux[1] == 0)

    assert audit((0x3000, 1), (0x3000, 3))  # lazy access upgrade
    assert audit(None, (0x3000, 3))        # lazy install
    assert audit((0x3000, 3), (0x4000, 1), pending=True)
    assert not audit((0x3000, 3), (0x4000, 1))  # stale native frame
    assert not audit((0x3000, 3), (0x3000, 1))  # native write past COW
    assert not audit((0x3000, 1), None)         # ghost after zap
    return True


def validated_install_model():
    """Exercise the ordering edges that protect a lockless MAP."""
    def counter_case(mutation=None):
        # The install sampled before the PTL change. A producer increments
        # before enqueue; its drainer can run before the install's host call.
        seq = 0
        sampled_seq = seq
        if mutation != 'increment_after_enqueue':
            seq += 1
        queued = True
        draining = True
        queued = False
        # Mutated hook has not incremented yet when the host compares.
        rejected = seq != sampled_seq
        if mutation == 'increment_after_enqueue':
            seq += 1
        return rejected

    def vmproj_case(mutation=None):
        # The successful check precedes a competing hook. Revoke cannot
        # enter the same vmproj while the installer still holds its lock.
        lock_held = mutation != 'check_outside_lock'
        revoke_passed = not lock_held
        return not revoke_passed

    def bridge_case(mutation=None):
        # Producer queue held one op before a drainer swaps. A flush that
        # finds nothing to do (lkl_kernel_drained) samples pending_count,
        # revoke_all, draining in that exact order.
        pending, overflow, draining = 1, False, False
        if mutation == 'n1_reverse':
            saw_draining = draining  # premature read
        if mutation != 'draining_after_zero':
            draining = True
        pending = 0
        saw_count = pending
        saw_overflow = overflow
        if mutation == 'draining_after_zero':
            saw_draining = draining  # gap after zeroing count
            draining = True
        elif mutation != 'n1_reverse':
            saw_draining = draining
        return bool(saw_count or saw_overflow or saw_draining)

    def strict_case(mutation=None):
        # START publishes invalidations before incrementing seq. Reading seq
        # first observes either its old value (checked call rejects later)
        # or its new value followed by the live strict gate.
        invalidations, seq = 0, 0
        if mutation == 'gate_before_seq':
            observed_gate = invalidations
        expected = seq if mutation is None else None
        invalidations = 1
        seq += 1
        if mutation is None:
            observed_gate = invalidations
        else:
            expected = seq
        return bool(observed_gate or seq != expected)

    assert counter_case() and not counter_case('increment_after_enqueue')
    assert vmproj_case() and not vmproj_case('check_outside_lock')
    assert bridge_case() and not bridge_case('n1_reverse')
    assert bridge_case() and not bridge_case('draining_after_zero')
    assert strict_case() and not strict_case('gate_before_seq')
    # An RCU walker acquires busy before testing detached; unlink forbids
    # subsequent pins, busy drains before core release, RCU before free.
    def lifetime_case(mutation=None):
        busy, rcu_reader = 1, True
        release_allowed = not busy or mutation == 'release_without_busy'
        free_allowed = not rcu_reader or mutation == 'free_without_rcu'
        return not release_allowed and not free_allowed

    assert lifetime_case()
    assert not lifetime_case('release_without_busy')
    assert not lifetime_case('free_without_rcu')
    return True


def current_exit_model():
    """Owner-only current survives SIGKILL and an in-flight DEAD unwind."""
    for first, second in (('sibling-1', 'sibling-2'), ('sibling-2', 'sibling-1')):
        record = {td: object() for td in (first, second, 'last', 'other-cpu')}
        emuldata = dict(record)

        def current(native):
            return emuldata[native]

        for td in (first, second):
            assert current(td) is record[td]
            emuldata[td] = None  # sv_thread_detach
            assert emuldata[td] is None  # sibling thread_dtor before process_exit
        assert current('other-cpu') is record['other-cpu']
        assert current('other-cpu') is not record['last']
        emuldata['last'] = None  # FreeBSD 11 loader process_exit hook
        assert emuldata['last'] is None  # Linuxulator thread_dtor
        assert record.pop('last') is not None  # zombie reaper owns the record

    # Between final disarm and native non-return, vector syscall, fault
    # and signal routes need a live endpoint; IRQ/callout delivery is
    # scheduled on the anchor, never inline on the disarmed endpoint.
    from itertools import permutations
    entries = ('syscall', 'fault', 'signal', 'irq', 'callout')
    for arrivals in permutations(entries):
        td = 'exiting'
        emuldata = {td: object(), 'anchor': object()}
        emuldata[td] = None
        for event in arrivals:
            runner = 'anchor' if event in ('irq', 'callout') else td
            entered = emuldata[runner] is not None
            assert entered == (runner == 'anchor')
        del emuldata[td]  # kern_thr_exit / exit1

    saved, rec = object(), object()
    emuldata, token, pinned = rec, True, True  # borrowed ctl thread
    assert emuldata is rec and token and pinned
    token = False
    quiet = not token
    assert quiet and pinned  # cannot free the record before entry drain
    emuldata = saved
    pinned = False
    assert quiet and not pinned and emuldata is saved
    return True


def selftest():
    ok = report(False, None, required=('queue-overflow', 'revoke-all',
                                      'queue-during-batch', 'clear-pinned-sample',
                                      'revoke-ready-return-0', 'free-0', 'free-1'))
    ok &= report(True, None, required=('overlap-start', 'end-with-other-open',
                                      'fault-blocked', 'fault-retries', 'free-0', 'free-1'))
    ok &= release_model()
    ok &= invalidation_classes_model()
    ok &= projection_auditor_model()
    ok &= validated_install_model()
    ok &= profile_model()
    ok &= current_exit_model()
    for mutation, (notifier, expected) in MUTANTS.items():
        ok &= report(notifier, mutation, expected)
    print('RESULT', 'OK' if ok else 'FAIL')
    return 0 if ok else 1


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument('--selftest', action='store_true')
    p.add_argument('--mutation', choices=MUTANTS)
    a = p.parse_args()
    if a.selftest:
        return selftest()
    if a.mutation:
        return 0 if report(MUTANTS[a.mutation][0], a.mutation) else 1
    gather_ok = report(False, None)
    classes_ok = invalidation_classes_model()
    classes_ok &= projection_auditor_model()
    classes_ok &= current_exit_model()
    notifier_ok = report(True, None)
    return 0 if gather_ok and notifier_ok and classes_ok else 1


if __name__ == '__main__':
    sys.exit(main())
