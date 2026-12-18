#!/usr/bin/env python3
"""Exhaustive model of the lease self-lend priority ceiling (LKL_PRI_CEILING, docs/PS5_LEASE_PRIORITY_CEILING.md); `lease_model.py --pi` runs it.

Question: with CPU-bound guest threads that never block and never time-slice (FIFO class, equal priority 740 does not preempt), does every thread that is
inside a Linux entry finish, when each thread lends ITSELF 680 (the real-time level) right before every in-core sleep (the cpu.sem wait of lkl_cpu_get, the sched_sem wait of
__switch_to) and ends the lend at the end of its entry?  And is "no thread returns to user mode lent" true on every path?

Model (each step atomic; steps of a lease thread need a CPU except START, the user->entry transition, which is not what is being tested):
  A thread in START that never gets a CPU (a spinner ahead of it) is pre-entry user-mode starvation: it is not counted, the model is about threads INSIDE an entry.
  CPUs: --cpus (default 2: with one CPU a lease thread can never contend, the holder owns it).  SPINNERS (--spinners, default 2): always runnable at 740, never block.  Scheduler: the best priority (lower = better)
  runs; a strictly better runnable thread preempts the worst running one (the preempted thread goes to the HEAD of the run queue); equals never preempt;
  a woken thread joins the TAIL of the run queue.  Initially the first --cpus lease threads run and the spinners are ahead of the other lease threads in the run queue (the worst case for a hand-off).
  LEASE THREADS (--threads, default 3), R rounds each (--rounds, default 2): START: owner free and no reservation -> take; owner free, reservation
  (handoffs) and the barge budget (1) not spent -> barge; else sleepers++ .  REG: sleep_pri (lend 680) then sem_down: FIFO semaphore (take a unit only if nobody
  is queued, else queue and block).  WOKEN (granted): handoffs--, owner free -> take, else (a barger took it) sleepers++ and sleep again (no second lend:
  already at 680).  HOLD: PUT (owner = free; sleepers -> sleepers--, handoffs++, post) or, once per run, SWITCH to the parked thread q (owner = q WITHOUT a
  put; the switcher runs sleep_pri and sleeps on its sched_sem).  POST: sem_up + dispatch to the head sleeper.  LEAVE: end the lend (unlend) -> next round.
  q starts parked and lent (it slept in an earlier entry); once it is switched to it holds, switches back to the thread that switched to it (owner = that
  thread without a put), lends itself and parks again for good (an entry that does not return within the run).
  A ctl waiter never sleeps on cpu.sem or sched_sem (docs: lkl_cpu_get ctl path), so it never lends: not modelled.
Checked on every reachable state: STARVE (unfinished lease thread, no lease step enabled while spinners run for ever), LENT_IN_USER (a thread starts a round or
finishes with its lend set), DOUBLE (a lend on a thread already lent).  Mutations (each must be detected): no_lend (no self-lend: the hand-off recipient wakes at 740
behind the spinner: STARVE), switch_no_lend (no lend at the sched_sem sleep: the switched-to owner starves), leave_skipped (the lend is never ended: LENT_IN_USER).
Token holders are real-time (the user's rule): every acquisition of the token (a free take at START, a barge, a woken sleeper that finds the owner free; the kernel's
lkl_cpu_enter -> sleep_pri(6)) lends the new holder 680, and every release (PUT, and the POST after its sem_up: lkl_cpu_release -> sleep_pri(7)) puts the thread back
to its mapping (--nice N: the first N lease threads are niced to 759 and a 740 spinner preempts them unless lent).  Waiters stay lent while they sleep (they wake at
680 when granted the token).  Extra invariants: HOLDER_NOT_RT (a lease thread holds the token and is not lent), LENT_AFTER_RELEASE (a released thread, not waiting, still lent: it
reaches LEAVE lent).  A released thread in LEAVE / user mode needs no CPU (like START).  Mutations no_acquire_lend (HOLDER_NOT_RT or STARVE), no_release_restore and
leave_skipped (LENT_AFTER_RELEASE).
Usage: lease_pi_model.py [--threads N] [--rounds R] [--cpus C] [--spinners S] [--mutation NAME] [--selftest]
"""
import argparse
import sys
from collections import deque

START, REG, BLOCK, WOKEN, HOLD, POST, LEAVE, SW_SLEEP, PARK, DONE, QWOKEN, QHOLD, QSW, QPARK, ACQ, HOLDW = range(16)
BLOCKED = (BLOCK, PARK, QPARK)
CEIL, GUEST, NICE = 680, 740, 759
MAXB = 1


def prio(th, spin_id=False):
    return GUEST if spin_id else (CEIL if th[2] else GUEST)


def initial(a):
    n = a.threads
    # lease thread: (pc, rounds_left, lent); the parked thread q is thread index n (pc PARK, lent)
    thr = [(START, a.rounds, 0) for _ in range(n)] + [(PARK, 1, 0 if a.mutation in ('no_lend', 'switch_no_lend') else 1)]
    spin = [100 + k for k in range(a.spinners)]
    oncpu = tuple(range(min(a.cpus, n)))                 # the first lease threads are on the CPUs; the spinners are ahead of every other lease thread in the run queue
    rq = tuple(spin) + tuple(range(min(a.cpus, n), n))
    return dict(owner=-1, handoffs=0, sleepers=0, sem=0, semq=(), barges=0, sw=1, swfrom=-1, oncpu=oncpu, rq=rq, thr=tuple(thr), nice=getattr(a, 'nice', 0))


def key(s):
    return (s['owner'], s['handoffs'], s['sleepers'], s['sem'], s['semq'], s['barges'], s['sw'], s['swfrom'], s['oncpu'], s['rq'], s['thr'])


def runnable(s, tid):
    return tid >= 100 or s['thr'][tid][0] not in BLOCKED and s['thr'][tid][0] != DONE


def p_of(s, tid):
    return GUEST if tid >= 100 else (CEIL if s['thr'][tid][2] else (NICE if tid < s['nice'] and s['thr'][tid][0] in (HOLD, POST, HOLDW) else GUEST))   # a niced thread runs at 759 while it holds / releases the token (HOLDW = owner, not yet lent); everything outside is at 740 (user mode and the pre-sleep window of a waiter are not what is modelled)


def resched(s, a):
    """Apply the scheduler: drop blocked threads from the CPUs, preempt by strictly better, fill free CPUs; woken threads are already in rq (tail)."""
    on = [t for t in s['oncpu'] if runnable(s, t)]
    rq = [t for t in s['rq'] if runnable(s, t)]
    # a runnable thread that is on neither list (just woken / unblocked) joins the tail
    for tid in range(len(s['thr'])):
        if runnable(s, tid) and tid not in on and tid not in rq:
            rq.append(tid)
    for tid in range(100, 100 + a.spinners):
        if tid not in on and tid not in rq:
            rq.append(tid)
    while True:
        if len(on) < a.cpus and rq:
            best = min(rq, key=lambda t: (p_of(s, t), rq.index(t)))
            rq.remove(best)
            on.append(best)
            continue
        if rq and len(on) == a.cpus:
            best = min(rq, key=lambda t: (p_of(s, t), rq.index(t)))
            worst = max(on, key=lambda t: (p_of(s, t), on.index(t)))
            if p_of(s, best) < p_of(s, worst):
                rq.remove(best)
                on.remove(worst)
                rq.insert(0, worst)
                on.append(best)
                continue
        break
    s['oncpu'], s['rq'] = tuple(on), tuple(rq)


def setthr(s, i, pc=None, left=None, lent=None):
    p, l, d = s['thr'][i]
    lst = list(s['thr'])
    lst[i] = (p if pc is None else pc, l if left is None else left, d if lent is None else lent)
    s['thr'] = tuple(lst)


def dispatch(s):
    while s['semq'] and s['sem'] > 0:
        tid = s['semq'][0]
        s['semq'] = s['semq'][1:]
        s['sem'] -= 1
        setthr(s, tid, pc=WOKEN)


def lend(s, i, a, sched_sem=False):
    """The thread lends itself right before sleeping (only the sleeping thread, only if worse)."""
    if a.mutation == 'no_lend' or (sched_sem and a.mutation == 'switch_no_lend'):
        return None
    if s['thr'][i][2]:
        return None
    setthr(s, i, lent=1)
    return None


def lend_acquire(s, i, a):
    """lkl_cpu_enter: the thread that just took the token lends itself (sleep_pri site 6); a no-op when already lent.
    --klent: the kernel is lending the thread a priority worse than the ceiling at that moment (a 740 waiter on a kernel mutex it owns, TD_FLAGS LENT set); the lend is made all the same (the kernel's
    ends when it releases that mutex and the thread falls back to base while it still holds the token).  Mutation skip_klent: the old rule, a kernel-lent thread is left alone: HOLDER_NOT_RT."""
    if a.mutation == 'no_acquire_lend' or (a.mutation == 'skip_klent' and getattr(a, 'klent', 0)):
        return
    if not s['thr'][i][2]:
        setthr(s, i, lent=1)


def restore_release(s, i, a):
    """lkl_cpu_release: the released thread's own lend ends (sleep_pri site 7): back to its mapped priority."""
    if a.mutation in ('no_release_restore', 'leave_skipped'):
        return
    setthr(s, i, lent=0)


def steps(s, a):
    out = []
    n = a.threads
    for i in range(n + 1):
        pc, left, lent = s['thr'][i]
        if pc == DONE:
            continue
        if pc == HOLD and i < n and not lent:
            return [('HOLDER_NOT_RT', dict(s))]      # the thread holds the token and is not at the real-time ceiling
        if pc == START:
            if i not in s['oncpu']:
                continue                          # user mode: waits for a CPU like any guest thread (a spinner ahead of it starves it: pre-entry user-mode starvation, outside this model)
            t = dict(s)
            if lent:
                return [('LENT_IN_USER', t)]
            if a.mutation != 'lend_after_acquire':
                lend_acquire(t, i, a)             # real-time BEFORE the acquire attempt (kernel lkl_cpu_get_on / try_get: sleep_pri 6 first)
            setthr(t, i, pc=ACQ)
            resched(t, a)
            out.append(('start%d' % i, t))
            continue
        if i not in s['oncpu']:
            continue
        t = dict(s)
        if pc == ACQ:
            post = a.mutation == 'lend_after_acquire'      # mutation: the lend is made after the thread became owner (the old placement)
            if t['owner'] == -1 and t['handoffs'] == 0:
                t['owner'] = i
                setthr(t, i, pc=HOLDW if post else HOLD)
            elif t['owner'] == -1 and t['handoffs'] > 0 and t['barges'] < MAXB:
                t['owner'] = i
                t['barges'] += 1
                setthr(t, i, pc=HOLDW if post else HOLD)
            else:
                t['sleepers'] += 1
                setthr(t, i, pc=REG)
        elif pc == HOLDW:
            lend_acquire(t, i, a)
            setthr(t, i, pc=HOLD)
        elif pc == REG:
            lend(t, i, a)
            if t['sem'] > 0 and not t['semq']:
                t['sem'] -= 1
                setthr(t, i, pc=WOKEN)
            else:
                t['semq'] = t['semq'] + (i,)
                setthr(t, i, pc=BLOCK)
        elif pc == WOKEN:
            if t['handoffs']:
                t['handoffs'] -= 1
            if t['owner'] == -1:
                t['owner'] = i
                lend_acquire(t, i, a)
                setthr(t, i, pc=HOLD)
            else:
                t['sleepers'] += 1
                setthr(t, i, pc=REG)
        elif pc == HOLD:
            alts = []
            put = dict(t)
            put['owner'] = -1
            if put['sleepers']:
                put['sleepers'] -= 1
                put['handoffs'] += 1
                setthr(put, i, pc=POST)
            else:
                restore_release(put, i, a)
                setthr(put, i, pc=LEAVE)
            alts.append(('put%d' % i, put))
            if t['sw'] and t['thr'][n][0] == PARK:
                sw = dict(t)
                sw['sw'] = 0
                sw['owner'] = n
                sw['swfrom'] = i
                setthr(sw, i, pc=SW_SLEEP)
                setthr(sw, n, pc=QWOKEN)
                alts.append(('switch%d' % i, sw))
            for lab, x in alts:
                resched(x, a)
                out.append((lab, x))
            continue
        elif pc == POST:
            t['sem'] += 1
            dispatch(t)
            restore_release(t, i, a)
            setthr(t, i, pc=LEAVE)
        elif pc == LEAVE:
            if lent and a.mutation != 'leave_skipped':
                setthr(t, i, lent=0)
            if lent:
                return [('LENT_AFTER_RELEASE', t)]
            if left > 1:
                setthr(t, i, pc=START, left=left - 1)
            else:
                setthr(t, i, pc=DONE, left=0)
                if t['thr'][i][2]:
                    resched(t, a)
                    out.append(('LENT_IN_USER', t))
                    continue
        elif pc == SW_SLEEP:
            lend(t, i, a, True)
            setthr(t, i, pc=PARK)
        elif pc == QWOKEN:
            setthr(t, i, pc=QHOLD)
        elif pc == QHOLD:
            back = t['swfrom']
            t['owner'] = back
            setthr(t, back, pc=HOLD)           # the switched-away thread resumes as owner (no get)
            setthr(t, i, pc=QSW)
        elif pc == QSW:
            lend(t, i, a, True)
            setthr(t, i, pc=QPARK)
        else:
            continue
        resched(t, a)
        out.append(('step%d' % i, t))
    return out


def run(a):
    s0 = initial(a)
    resched(s0, a)
    seen = {key(s0)}
    dq = deque([s0])
    bad = None
    n = 0
    while dq:
        s = dq.popleft()
        n += 1
        nxt = steps(s, a)
        done = all(th[0] in (DONE, QPARK) or (i == a.threads and th[0] == PARK) or (th[0] in (START, LEAVE) and i not in s['oncpu']) for i, th in enumerate(s['thr']))
        if not nxt and not done:
            bad = ('STARVE', s)
            break
        if done:
            continue
        for lab, t in nxt:
            if lab in ('LENT_IN_USER', 'LENT_AFTER_RELEASE', 'HOLDER_NOT_RT'):
                bad = (lab, t)
                break
            if key(t) not in seen:
                seen.add(key(t))
                dq.append(t)
        if bad:
            break
    return bad, n


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument('--threads', type=int, default=3)
    ap.add_argument('--rounds', type=int, default=2)
    ap.add_argument('--cpus', type=int, default=2)
    ap.add_argument('--spinners', type=int, default=2)
    ap.add_argument('--mutation', default='')
    ap.add_argument('--nice', type=int, default=0)
    ap.add_argument('--klent', type=int, default=0)
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args(argv)
    if a.selftest:
        bad = 0
        for cfg in ((3, 2, 2, 2, 0), (3, 1, 2, 3, 0), (4, 1, 2, 2, 0), (4, 1, 3, 3, 0), (4, 2, 3, 3, 0), (3, 2, 2, 2, 1), (3, 1, 2, 3, 3), (4, 1, 3, 3, 2)):
            b = argparse.Namespace(threads=cfg[0], rounds=cfg[1], cpus=cfg[2], spinners=cfg[3], nice=cfg[4], mutation='')
            r, n = run(b)
            print('clean threads=%d rounds=%d cpus=%d spinners=%d nice=%d: %s (%d states)' % (cfg + (r[0] if r else 'ok', n)))
            if r:
                bad += 1
            for m, want in (('no_lend', ('STARVE',)), ('switch_no_lend', ('STARVE',)), ('leave_skipped', ('LENT_AFTER_RELEASE',)), ('no_release_restore', ('LENT_AFTER_RELEASE',)),
                            ('no_acquire_lend', ('HOLDER_NOT_RT', 'STARVE')), ('lend_after_acquire', ('STARVE',))):
                if m == 'lend_after_acquire' and not cfg[4]:
                    continue                      # the window only costs when a niced (759) owner can be preempted by a 740 spinner
                b.mutation = m
                r, n = run(b)
                got = r[0] if r else 'undetected'
                print('  mutation %s: %s' % (m, got))
                if got not in want:
                    bad += 1
        for cfg in ((3, 2, 2, 2, 2), (4, 1, 3, 3, 2)):          # every acquisition finds the kernel lending a worse priority: the lend is still made; the old skip is caught
            b = argparse.Namespace(threads=cfg[0], rounds=cfg[1], cpus=cfg[2], spinners=cfg[3], nice=cfg[4], klent=1, mutation='')
            r, n = run(b)
            print('clean klent threads=%d rounds=%d cpus=%d spinners=%d nice=%d: %s (%d states)' % (cfg + (r[0] if r else 'ok', n)))
            if r:
                bad += 1
            b.mutation = 'skip_klent'
            r, n = run(b)
            got = r[0] if r else 'undetected'
            print('  mutation skip_klent: %s' % got)
            if got not in ('HOLDER_NOT_RT', 'STARVE'):
                bad += 1
        print('{"test":"lease_pi_model","failures":%d}' % bad)
        return 1 if bad else 0
    r, n = run(a)
    print('lease_pi_model threads=%d rounds=%d cpus=%d spinners=%d mutation=%s: %s (%d states)' % (a.threads, a.rounds, a.cpus, a.spinners, a.mutation or '-', r[0] if r else 'clean', n))
    return 1 if r else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
