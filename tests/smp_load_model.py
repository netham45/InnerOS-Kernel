#!/usr/bin/env python3
"""Exhaustive model of the SMP load-average accounting of an endpoint task (kernel/kernel/sched/core.c).

Linux's load average is nr_running + nr_uninterruptible.  A task's sched_contributes_to_load bit is written when it blocks and read twice: by
__block_task() (rq->nr_uninterruptible++) and by the matching wakeup (--).  Nothing ever clears it, so every reader must be preceded by a write for
the same sleep.  SMP adds three transitions that upstream does not have:
        park          __schedule(), TIF_LKL_PARK_PENDING: block_task() takes a runnable endpoint off the runqueue while it runs native code
        direct block  lkl_try_direct_block(): a parked endpoint sleeps without a scheduler pass (__block_task() only);
                      this also covers PI-futex waits via rt_mutex_schedule()
        direct wake   __try_to_wake_up(), ext_direct_blocked: the endpoint is parked again
and a parked endpoint attaches with a plain activate_task() (lkl_sched_place_parked), which does not account.

Task states: A attached and runnable, P parked (off the runqueue, TASK_RUNNING), SD / SI asleep through __schedule() (uninterruptible / interruptible),
DD / DI direct-blocked, X not created or dead.  A fork copies the parent's bit (dup_task_struct).

Invariant, in every reachable state: nr_uninterruptible == the number of tasks in SD or DD.  A state that violates it is reported and not expanded
(the leak is unbounded).

Mutations (each must be detected):
        park_stale_flag         park calls block_task() before clearing the bit: the v0.1.13 leak (load average 2681 with 13 runnable tasks)
        direct_block_stale_flag lkl_try_direct_block() does not rewrite the bit before __block_task()
        direct_wake_no_dec      the direct wake does not undo the direct block's count

The selftest also checks the source entry path for a PI futex's rt_mutex_schedule()
and models a parked endpoint sleeping on that mutex and waking through the
direct-block semaphore before reentering Linux.
Usage: smp_load_model.py [--mutation NAME] [--selftest]
"""
import argparse
import re
import sys
from collections import deque
from pathlib import Path

from _src import read_source

ROOT = Path(__file__).resolve().parents[1]
A, P, SD, SI, DD, DI, X = 'A', 'P', 'SD', 'SI', 'DD', 'DI', 'X'
MUTATIONS = ('park_stale_flag', 'direct_block_stale_flag', 'direct_wake_no_dec')


def initial():
    # (state, sched_contributes_to_load) per task, then the sum of rq->nr_uninterruptible
    return (((A, False), (X, False)), 0)


def replace(tasks, i, state, flag):
    out = list(tasks)
    out[i] = (state, flag)
    return tuple(out)


def succ(s, mut):
    tasks, unint = s
    out = []
    for i, (state, flag) in enumerate(tasks):
        if state == A:
            # __schedule(): the bit is written for this sleep, then __block_task() counts it
            out.append(('sleep-D', (replace(tasks, i, SD, True), unint + 1)))
            out.append(('sleep-I', (replace(tasks, i, SI, False), unint)))
            # __schedule(), TIF_LKL_PARK_PENDING: the endpoint stays TASK_RUNNING
            if mut == 'park_stale_flag':
                out.append(('park', (replace(tasks, i, P, False), unint + (1 if flag else 0))))
            else:
                out.append(('park', (replace(tasks, i, P, False), unint)))
            # do_task_dead(): TASK_DEAD is not a load-contributing state
            out.append(('exit', (replace(tasks, i, X, False), unint)))
            # copy_process(): the child starts runnable with the parent's bit
            for j, (other, _) in enumerate(tasks):
                if other == X:
                    out.append(('fork', (replace(tasks, j, A, flag), unint)))
        elif state in (SD, SI):
            # ttwu_do_activate()
            out.append(('wake', (replace(tasks, i, A, flag), unint - (1 if flag else 0))))
        elif state == P:
            # lkl_sched_place_parked(): activate_task() only
            out.append(('attach', (replace(tasks, i, A, flag), unint)))
            # lkl_try_direct_block()
            for nxt, fresh in ((DD, True), (DI, False)):
                counted = flag if mut == 'direct_block_stale_flag' else fresh
                out.append((('pi-futex-wait-D' if nxt == DD else 'direct-' + nxt),
                            (replace(tasks, i, nxt, counted), unint + (1 if counted else 0))))
        elif state in (DD, DI):
            # __try_to_wake_up(), ext_direct_blocked
            dec = 0 if mut == 'direct_wake_no_dec' else (1 if flag else 0)
            out.append(('direct-wake', (replace(tasks, i, P, flag), unint - dec)))
    return out


def violation(s):
    tasks, unint = s
    expected = sum(1 for state, _ in tasks if state in (SD, DD))
    if unint != expected:
        return 'nr_uninterruptible %d != %d tasks in an uninterruptible sleep %r' % (unint, expected, tasks)
    return None


def run(mut):
    s0 = initial()
    seen = {s0}
    parent = {s0: (None, None)}
    q = deque([s0])
    bad = []
    while q:
        s = q.popleft()
        v = violation(s)
        if v:
            bad.append((v, s))
            continue
        for tag, ns in succ(s, mut):
            if ns not in seen:
                seen.add(ns)
                parent[ns] = (s, tag)
                q.append(ns)
    return len(seen), bad, parent


def trace(parent, s):
    path = []
    while s is not None:
        p, tag = parent[s]
        path.append((tag, s))
        s = p
    return list(reversed(path))

def pi_futex_wait_cycle():
    """Parked user task -> PI mutex wait -> native semaphore wake -> parked task."""
    before = (((P, False), (X, False)), 0)
    wait = next(ns for tag, ns in succ(before, None) if tag == 'pi-futex-wait-D')
    woke = next(ns for tag, ns in succ(wait, None) if tag == 'direct-wake')
    return wait == (((DD, True), (X, False)), 1) and woke == (((P, True), (X, False)), 0)


def optimistic_spin_cycle():
    """Only a CPU actually running its attached owner can justify spinning."""
    transitions = (
        # on_cpu, detached, token_owned, host_napping, should_spin
        (True, False, True, False, True),
        (True, False, True, True, False),   # host sleep with the lease held
        (True, False, False, False, False), # token released before on_cpu clears
        (True, True, True, False, False),   # detached in native code
        (True, True, False, False, False),
        (False, False, True, False, False),
    )
    return all((on_cpu and not detached and owned and not napping) == expected
               for on_cpu, detached, owned, napping, expected in transitions)


def detached_reentry_safe(clear_before_free):
    """Interleave an old token put with the same endpoint's immediate re-entry."""
    old = ('leave', 'clear', 'free') if clear_before_free else ('leave', 'free', 'clear')
    new = ('acquire', 'enter')

    def explore(old_at, new_at, owned, on_cpu, entered):
        if entered and not on_cpu:
            return False
        if old_at < len(old):
            action = old[old_at]
            if not explore(old_at + 1, new_at, action != 'free' and owned,
                           action != 'clear' and on_cpu, entered):
                return False
        if new_at < len(new) and (new_at or not owned):
            action = new[new_at]
            if not explore(old_at, new_at + 1, action == 'acquire' or owned,
                           action == 'enter' or on_cpu, entered or action == 'enter'):
                return False
        return True

    return explore(0, 0, True, True, False)


def source_violations():
    """Every reader of the bit in the three SMP transitions follows a write (or is the matching decrement)."""
    text = read_source(ROOT, 'kernel/kernel/sched/core.c')
    bad = []

    def region(start, end):
        a = text.find(start)
        b = text.find(end, a) if a >= 0 else -1
        if a < 0 or b < 0:
            bad.append('source: %r .. %r not found' % (start, end))
            return ''
        return text[a:b]

    park = region('test_tsk_thread_flag(prev, TIF_LKL_PARK_PENDING)) {', '} else')
    clear = park.find('prev->sched_contributes_to_load = false;')
    block = park.find('block_task(rq, prev,')
    if park and not 0 <= clear < block:
        bad.append('source: the park path must clear sched_contributes_to_load before block_task()')

    threads = read_source(ROOT, 'kernel/arch/lkl/kernel/threads.c')
    jump = threads.split('static void lkl_thread_schedule_out(void)', 1)[-1]
    jump = jump.split('void lkl_thread_sched_jb(void)', 1)[0]
    if not re.search(r'!READ_ONCE\(ti->task->thread\.ext_user_parked\)\)\s+'
                     r'set_current_state\(TASK_IDLE\);', jump):
        bad.append('source: a synthetic host jump must wait in TASK_IDLE')

    direct = region('lkl_try_direct_block(struct task_struct *p PF_SITE_DECL)', 'lkl_thread_wait_blocked(p, pinned_cpu);')
    fresh = direct.find('p->sched_contributes_to_load = (state & TASK_UNINTERRUPTIBLE)')
    block = direct.find('__block_task(rq, p);')
    if direct and not 0 <= fresh < block:
        bad.append('source: lkl_try_direct_block() must write sched_contributes_to_load before __block_task()')

    wake = region('if (p->thread.ext_direct_blocked) {', 'p->thread.ext_direct_blocked = false;')
    if wake and not re.search(r'if \(p->sched_contributes_to_load\)\s+rq->nr_uninterruptible--;', wake):
        bad.append('source: the direct wake must undo the direct block\'s nr_uninterruptible count')

    loop = region('static __always_inline void __schedule_loop(int sched_mode)', '} while (need_resched());')
    if loop and not 0 <= loop.find('lkl_schedule_detached(current PF_SITE(_RET_IP_))') < loop.find('__schedule(sched_mode PF_SITE(_RET_IP_))'):
        bad.append('source: all voluntary scheduler entries must handle a detached endpoint before __schedule()')
    pi = region('void rt_mutex_schedule(void)', 'void rt_mutex_post_schedule(void)')
    if pi and '__schedule_loop(SM_NONE)' not in pi:
        bad.append('source: PI futex wait must use the detached-aware scheduler entry')
    detached = region('lkl_schedule_detached(struct task_struct *tsk PF_SITE_DECL)\n{', '#endif')
    if detached and not 0 <= detached.find('lkl_try_direct_block(tsk PF_SITE(pf_site))') < detached.find('lkl_thread_attach(LKL_HOST_BIND_SLEEP)'):
        bad.append('source: sleeping PI waiter must direct-block or attach before using the carrier')
    processor = read_source(ROOT, 'kernel/arch/lkl/include/asm/processor.h')
    irq = read_source(ROOT, 'kernel/arch/lkl/kernel/irq.c')
    sched = read_source(ROOT, 'kernel/include/linux/sched.h')
    if '#define vcpu_is_preempted lkl_vcpu_is_preempted' not in processor:
        bad.append('source: SMP must install the arch vCPU-preempted hook')
    hook_start = irq.find('bool lkl_vcpu_is_preempted(int cpu)')
    hook_end = irq.find('\n}', hook_start) if hook_start >= 0 else -1
    hook = irq[hook_start:hook_end] if hook_end >= 0 else ''
    if not hook or '!lkl_cpu_owner(cpu)' not in hook or 'READ_ONCE(irq_cpus[cpu].host_napping)' not in hook:
        bad.append('source: free or host-napping token must report vCPU preemption')
    nap = irq.find('WRITE_ONCE(state->host_napping, true);')
    yield_at = irq.find('lkl_smp_ops.thread_yield(duration);', nap)
    awake = irq.find('WRITE_ONCE(state->host_napping, false);', yield_at)
    if not 0 <= nap < yield_at < awake:
        bad.append('source: host nap must bracket thread_yield() under the token')
    owner_start = sched.find('static inline bool owner_on_cpu(struct task_struct *owner)')
    owner_end = sched.find('\n}', owner_start) if owner_start >= 0 else -1
    owner = sched[owner_start:owner_end] if owner_end >= 0 else ''
    if '!READ_ONCE(owner->thread.ext_user_parked)' not in owner:
        bad.append('source: detached native endpoint must not appear to run its lock owner')
    syscalls = read_source(ROOT, 'kernel/kernel/sched/syscalls.c')
    idle_start = syscalls.find('int available_idle_cpu(int cpu)')
    idle_end = syscalls.find('\n}', idle_start) if idle_start >= 0 else -1
    idle = syscalls[idle_start:idle_end] if idle_end >= 0 else ''
    if not 0 <= idle.find('!lkl_cpu_owner(cpu)') < idle.find('vcpu_is_preempted(cpu)'):
        bad.append('source: a free LKL token must remain available to idle placement')
    lease = read_source(ROOT, 'kernel/arch/lkl/kernel/cpu_lease.inc')
    begin = lease.find('static void lkl_cpu_release(struct lkl_cpu *cpu, struct task_struct *detached, bool keep_lend)')
    put_begin = lease.find('static void lkl_cpu_put_internal(bool release_control, unsigned int reason)', begin)
    put_end = lease.find('\nvoid lkl_cpu_put(void)', put_begin)
    release = lease[begin:put_begin] if 0 <= begin < put_begin else ''
    put = lease[put_begin:put_end] if 0 <= put_begin < put_end else ''
    if ('lkl_cpu_release(cpu, detached, ' not in put or
        not 0 <= release.find('smp_store_release(&detached->on_cpu, 0)') <
        release.find('lkl_cpu_clear_owner_pinned(cpu, self, false);')):
        bad.append('source: publish detached on_cpu=0 before freeing the token')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=MUTATIONS)
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        fails = 0
        n, bad, _ = run(None)
        ok = not bad and n > 1
        print('%s clean: %d states, %d violations' % ('ok  ' if ok else 'FAIL', n, len(bad)))
        pi_ok = pi_futex_wait_cycle()
        print('%s PI futex: parked -> direct block -> direct wake -> parked' % ('ok  ' if pi_ok else 'FAIL'))
        fails += not pi_ok
        spin_ok = optimistic_spin_cycle()
        print('%s optimistic spin: running, nap, release and detach' % ('ok  ' if spin_ok else 'FAIL'))
        fails += not spin_ok
        release_ok = detached_reentry_safe(True) and not detached_reentry_safe(False)
        print('%s detached release/re-entry: ordered put safe, late clear detected' %
              ('ok  ' if release_ok else 'FAIL'))
        fails += not release_ok
        fails += not ok
        for m in MUTATIONS:
            n, bad, _ = run(m)
            ok = bool(bad)
            print('%s mutant %-24s %s' % ('ok  ' if ok else 'FAIL', m, ('detected: ' + bad[0][0]) if bad else 'NOT DETECTED'))
            fails += not ok
        src = source_violations()
        for line in src:
            print('FAIL ' + line)
        if not src:
            print('ok   source: park, direct block and direct wake orderings')
        fails += len(src)
        print('smp_load_model: %d failures' % fails)
        return 1 if fails else 0
    n, bad, parent = run(a.mutation)
    print('%d states, %d violations' % (n, len(bad)))
    for v, s in bad[:3]:
        print('VIOLATION:', v)
        for tag, st in trace(parent, s):
            print('   ', tag, st)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
