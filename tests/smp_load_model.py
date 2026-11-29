#!/usr/bin/env python3
"""Exhaustive model of the SMP load-average accounting of an endpoint task (kernel/kernel/sched/core.c).

Linux's load average is nr_running + nr_uninterruptible.  A task's sched_contributes_to_load bit is written when it blocks and read twice: by
__block_task() (rq->nr_uninterruptible++) and by the matching wakeup (--).  Nothing ever clears it, so every reader must be preceded by a write for
the same sleep.  SMP adds three transitions that upstream does not have:
        park          __schedule(), TIF_LKL_PARK_PENDING: block_task() takes a runnable endpoint off the runqueue while it runs native code
        direct block  lkl_try_direct_block(): a parked endpoint sleeps without a scheduler pass (__block_task() only)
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

The selftest also checks the three orderings in the kernel source itself.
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
                out.append(('direct-' + nxt, (replace(tasks, i, nxt, counted), unint + (1 if counted else 0))))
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

    direct = region('static bool lkl_try_direct_block(struct task_struct *p)', 'lkl_thread_wait_blocked(p, pinned_cpu);')
    fresh = direct.find('p->sched_contributes_to_load = (state & TASK_UNINTERRUPTIBLE)')
    block = direct.find('__block_task(rq, p);')
    if direct and not 0 <= fresh < block:
        bad.append('source: lkl_try_direct_block() must write sched_contributes_to_load before __block_task()')

    wake = region('if (p->thread.ext_direct_blocked) {', 'p->thread.ext_direct_blocked = false;')
    if wake and not re.search(r'if \(p->sched_contributes_to_load\)\s+rq->nr_uninterruptible--;', wake):
        bad.append('source: the direct wake must undo the direct block\'s nr_uninterruptible count')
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
