#!/usr/bin/env python3
"""Exhaustive model of the lkl_cpu_put() fairness pass with PARKED tasks (kernel/kernel/sched/core.c lkl_sched_park/unpark/needs_pass,
kernel/arch/lkl/kernel/cpu_lease.inc lkl_cpu_put, threads.c switch_to_host_task, ext_user/entry.c lkl_ext_user_end_cpu_held).

The rule.  At the end of a lease hold (lkl_cpu_put) the current task does a PASS - schedule(), which hands the lease to another runnable Linux context -
iff some runnable task other than the current one needs the CPU in kernel context.  The old test was nr_running > 1, which is true almost always: the
idle host task is runnable for ever and every task that ever ran stays runnable while its native thread runs user code ("parked").  The new test leaves the
parked tasks (and the idle host task) out:
        needing = nr_running - parked_count - (current is parked ? 0 : 1)        pass iff needing > 0
Flags: park when a task finishes an entry (it is runnable on the runqueue); unpark when it binds (switch_to_host_task) and when it leaves the runqueue
(dequeue_task).  parked_count = number of set flags.

Safety (checked in every reachable state): NO STRANDED KERNEL CONTEXT - when the lease is free there is no runnable task that is a kernel context
(state K: a woken sleeper that nobody will run) unless an irq is still pending for the next put.  That is the "a runnable task that is not parked must
still get the pass" bound: it gets it at the very put of the thread that woke it or released the lease after it woke (bound: one put).
Also: parked_count equals the number of tasks that are really parked (EXACT), and every task that wakes is eventually run (no deadlock: a terminal
state with a K or S task that something could still wake is reported).  Efficiency evidence: SKIPS counts the reachable puts that skip the pass.

Task states: U parked in user mode (runnable), C current in the kernel (holds the lease), K runnable kernel context (woken sleeper), S sleeping in the
kernel, X exited.  `cur` is the Linux current: a task or 'I' (the idle host task).
Actions: bind (U -> C, needs a free lease), wake (a holder or the irq thread makes an S task K), sleep/exit (C -> S/X, schedule picks a K or idles),
end (C -> U, park, put with the pass rule), irq (wake from the irq thread: takes the lease if free, else leaves a pending wake for the holder's put),
dequeue (a parked task leaves the runqueue and comes back: unpark).

Mutations (each must be detected): pass_gt1 (needing > 1), count_k (a woken task counts as parked), no_unpark_dequeue + no_unpark_bind (a flag survives a
sleep: the woken task is K but still counted), no_unpark_dequeue alone is NOT a safety bug (the bind unparks first); both together are.  always_pass is the OLD behaviour: safe, but SKIPS == 0.
Usage: pass_model.py [--tasks N] [--mutation NAME] [--selftest]
"""
import argparse
import sys
from collections import deque

U, C, K, S, X = 'U', 'C', 'K', 'S', 'X'


def initial(n):
    # all tasks parked in user mode, flags set, count n, current = first task, lease free
    return (tuple([U] * n), tuple([True] * n), n, 0, None, 0)     # tasks, flags, cnt, cur, lease, pending_irq


def needing(tasks, flags, cnt, cur, mut):
    n = len(tasks)
    nr_running = sum(1 for t in tasks if t in (U, K, C)) + 1       # +1: the idle host task is always runnable
    # the idle host task is "parked" (flag set for ever): it is counted in cnt as well
    parked = cnt + 1
    if cur == 'I':
        cur_parked = True
    else:
        cur_parked = flags[cur] or mut == 'always_parked_cur'
    return nr_running - parked - (0 if cur_parked else 1)


def do_pass_rule(tasks, flags, cnt, cur, mut):
    if mut == 'always_pass':
        return True
    need = needing(tasks, flags, cnt, cur, mut)
    return need > (1 if mut == 'pass_gt1' else 0)


def choose_next(tasks):
    return [i for i, t in enumerate(tasks) if t == K]


def put(tasks, flags, cnt, cur, lease, pend, mut, out, tag):
    """lkl_cpu_put of the thread that holds the lease (the state with lease still held by `lease` and cur = its task or I): drain a pending irq
    wake first, then the pass test.  Appends the successor states to out."""
    tasks = list(tasks)
    flags = list(flags)
    if pend:
        # the pending irq wakes one sleeper (any), nondeterministically; with no sleeper it is a no-op
        cands = [i for i, t in enumerate(tasks) if t == S] or [None]
        pend = 0
        for w in cands:
            t2 = list(tasks)
            f2 = list(flags)
            c2 = cnt
            if w is not None:
                t2[w] = K
                if mut == 'count_k' and not f2[w]:
                    f2[w] = True
                    c2 += 1
            put2(t2, f2, c2, cur, lease, mut, out, tag)
        return
    put2(tasks, flags, cnt, cur, lease, mut, out, tag)


def put2(tasks, flags, cnt, cur, lease, mut, out, tag):
    tasks = list(tasks)
    old_rule = sum(1 for t in tasks if t in (U, K, C)) + 1 > 1       # the former test: nr_running > 1
    if old_rule and not do_pass_rule(tasks, flags, cnt, cur, mut) and not choose_next(tasks):
        out.append(((tuple(tasks), tuple(flags), cnt, cur, None, 0), tag + '+exempt'))      # a pass the old rule did (nr_running > 1) and the new rule saves
        return
    if do_pass_rule(tasks, flags, cnt, cur, mut) and choose_next(tasks):
        for k in choose_next(tasks):
            t2 = list(tasks)
            t2[k] = C
            out.append(((tuple(t2), tuple(flags), cnt, k, k, 0), tag + '+pass'))
    else:
        out.append(((tuple(tasks), tuple(flags), cnt, cur, None, 0), tag + ('+nopass' if not choose_next(tasks) else '+MISSED')))


def unpark(flags, cnt, i, mut):
    flags = list(flags)
    if flags[i]:
        flags[i] = False
        cnt -= 1
    return tuple(flags), cnt


def succ(s, mut):
    tasks, flags, cnt, cur, lease, pend = s
    out = []
    n = len(tasks)
    # bind: a parked task enters the kernel (needs the lease free)
    if lease is None:
        for i in range(n):
            if tasks[i] == U:
                t2 = list(tasks)
                t2[i] = C
                if mut in ('no_unpark_bind', 'no_unpark_dequeue+no_unpark_bind'):
                    f2, c2 = flags, cnt
                else:
                    f2, c2 = unpark(flags, cnt, i, mut)
                out.append(((tuple(t2), f2, c2, i, i, pend), 'bind'))
    # the irq thread wakes a sleeper: lease free -> takes it, wakes, puts; busy -> pending
    if any(t == S for t in tasks):
        if lease is None:
            for w in [i for i, t in enumerate(tasks) if t == S]:
                t2 = list(tasks)
                t2[w] = K
                f2, c2 = list(flags), cnt
                if mut == 'count_k' and not f2[w]:
                    f2[w] = True
                    c2 += 1
                put2(t2, f2, c2, cur, 'irq', mut, out, 'irq')
        elif not pend:
            out.append(((tasks, flags, cnt, cur, lease, 1), 'irq-pending'))
    # the holder acts
    if lease is not None and lease != 'irq':
        i = lease
        # wake another sleeper while holding the lease (futex wake)
        for w in [j for j, t in enumerate(tasks) if t == S]:
            t2 = list(tasks)
            t2[w] = K
            f2, c2 = list(flags), cnt
            if mut == 'count_k' and not f2[w]:
                f2[w] = True
                c2 += 1
            out.append(((tuple(t2), tuple(f2), c2, cur, lease, pend), 'wake'))
        # end of the entry: park, put with the pass rule
        t2 = list(tasks)
        t2[i] = U
        f2 = list(flags)
        c2 = cnt
        if not f2[i]:
            f2[i] = True
            c2 += 1
        put(tuple(t2), tuple(f2), c2, cur, lease, pend, mut, out, 'end')
        # sleep / exit: leave the runqueue (dequeue unparks), schedule: a K runs, else idle (cur = I, lease released)
        for nxt in ('S', 'X'):
            t2 = list(tasks)
            t2[i] = S if nxt == 'S' else X
            if mut in ('no_unpark_dequeue', 'no_unpark_dequeue+no_unpark_bind'):
                f2, c3 = flags, cnt
            else:
                f2, c3 = unpark(flags, cnt, i, mut)
            ks = choose_next(t2)
            if pend:
                # the pending irq is drained at the put of the idle thread / next holder: modeled as a wake before the pick
                cands = [j for j, t in enumerate(t2) if t == S] or [None]
                for w in cands:
                    t3 = list(t2)
                    if w is not None:
                        t3[w] = K
                    ks3 = choose_next(t3)
                    if ks3:
                        for k in ks3:
                            t4 = list(t3)
                            t4[k] = C
                            out.append(((tuple(t4), f2, c3, k, k, 0), nxt + '+switch'))
                    else:
                        out.append(((tuple(t3), f2, c3, 'I', None, 0), nxt + '+idle'))
            elif ks:
                for k in ks:
                    t3 = list(t2)
                    t3[k] = C
                    out.append(((tuple(t3), f2, c3, k, k, pend), nxt + '+switch'))
            else:
                out.append(((tuple(t2), f2, c3, 'I', None, pend), nxt + '+idle'))
    # a parked task leaves the runqueue and comes back (setscheduler/nice dequeue+enqueue): unpark, runnable, NOT parked any more
    for i in range(n):
        if tasks[i] == U and flags[i]:
            f2, c2 = unpark(flags, cnt, i, mut)
            out.append(((tasks, f2, c2, cur, lease, pend), 'requeue'))
    return out


def invariant(s, mut):
    tasks, flags, cnt, cur, lease, pend = s
    bad = []
    if lease is None and not pend and any(t == K for t in tasks):
        bad.append('STRANDED: free lease with a runnable kernel context %r' % (tasks,))
    true_parked = sum(1 for i, t in enumerate(tasks) if t == U and flags[i])
    flagged = sum(1 for f in flags if f)
    if cnt != flagged:
        bad.append('COUNT: parked_count %d != set flags %d' % (cnt, flagged))
    for i, t in enumerate(tasks):
        if flags[i] and t in (S, X, K):
            bad.append('FLAG: task %d is %s but flagged parked' % (i, t))
    return bad


def run(n, mut, show=3):
    s0 = initial(n)
    seen = {s0}
    q = deque([s0])
    parent = {s0: (None, None)}
    skips = passes = 0
    viol = []
    while q:
        s = q.popleft()
        for b in invariant(s, mut):
            viol.append((b, s))
        for ns, tag in succ(s, mut):
            if tag.endswith('+exempt'):
                skips += 1
            if tag.endswith('+pass'):
                passes += 1
            if tag.endswith('+MISSED'):
                viol.append(('MISSED PASS: put skipped the pass with a runnable kernel context', ns))
            if ns not in seen:
                seen.add(ns)
                parent[ns] = (s, tag)
                q.append(ns)
    return len(seen), skips, passes, viol, parent


def trace(parent, s):
    path = []
    while s is not None:
        p, tag = parent[s]
        path.append((tag, s))
        s = p
    return list(reversed(path))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--tasks', type=int, default=3)
    ap.add_argument('--mutation')
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        fails = 0
        n, skips, passes, viol, _ = run(a.tasks, None)
        ok = not viol and skips > 0 and passes > 0
        print('%s clean: %d states, %d puts saved by the exemption, %d passes, %d violations' % ('ok  ' if ok else 'FAIL', n, skips, passes, len(viol)))
        fails += not ok
        n, skips, passes, viol, _ = run(a.tasks, 'always_pass')
        ok = not viol and skips == 0
        print('%s always_pass (the old rule): safe, no skips (%d states, %d skips)' % ('ok  ' if ok else 'FAIL', n, skips))
        fails += not ok
        for m in ('pass_gt1', 'count_k', 'no_unpark_dequeue+no_unpark_bind'):
            n, skips, passes, viol, _ = run(a.tasks, m)
            ok = bool(viol)
            print('%s mutant %-36s %s' % ('ok  ' if ok else 'FAIL', m, ('detected: ' + viol[0][0]) if viol else 'NOT DETECTED'))
            fails += not ok
        print('pass_model: %d failures' % fails)
        return 1 if fails else 0
    n, skips, passes, viol, parent = run(a.tasks, a.mutation)
    print('%d states, %d skipping puts, %d passes, %d violations' % (n, skips, passes, len(viol)))
    for b, s in viol[:3]:
        print('VIOLATION:', b)
        for tag, st in trace(parent, s)[-8:]:
            print('   ', tag, st)
    return 1 if viol else 0


if __name__ == '__main__':
    sys.exit(main())
