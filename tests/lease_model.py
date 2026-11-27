#!/usr/bin/env python3
"""Exhaustive interleaving model of the in-kernel CPU lease (kernel/arch/lkl/kernel/cpu_lease.inc, CONFIG_LKL_HOST_FREEBSD_KERNEL: no spinners)
together with the control-thread wait added in v16.1 (lkl_cpu_ctl_arm: a marked lklctl thread that finds the lease busy waits OUTSIDE the
sleeper protocol, bounded and interruptible).

Usage: lease_model.py --pi [lease_pi_model.py options]   (the priority ceiling, see lease_pi_model.py)
       lease_model.py [--normal N] [--rounds R] [--ctl C] [--ctl-rounds RC] [--sem fifo|counter] [--mutation NAME] [--no-timeout] [--selftest]
       lease_model.py --semonly [--downers D] [--ups U] [--dead] [--mutation NAME]     (the semaphore alone, with abandonment by DEAD)

Courtesy yield (--yield): a normal thread may, at the end of a hold, publish a wait entry, release the lease and park (TASK_IDLE) until the next
  OUTERMOST get (any thread: the courtesy_wait wake-up) or the 2 ms safety timer (--no-yield-timer removes it).  Mutations: publish_late (entry published
  after the release), no_wake_on_get.  Result: clean with the timer; without it the last parked thread sleeps for ever (STUCK): the safety timer is required,
  the wake-on-get only bounds the latency.

Semaphore (--sem, default fifo = core/host/host_sem.c, the strictly FIFO host_sem):
  state word = available units (count) + registered waiters (= the queue length); `semq` is the FIFO of blocked threads with their arrival ticket.
  down: D1 unlocked fast try: take a unit only if count > 0 AND nobody is queued (a newcomer never overtakes a waiter), else D2 under the wait-bucket
        lock L (one atomic step): the same try again, else append to the TAIL, register, run the dispatcher (a unit may already be there) and block.
  up:   U1 count++ (one RMW) and, if waiters were registered at that instant, U2 the dispatcher under L: while queue nonempty and count > 0:
        count--, pop the HEAD, mark it granted (the unit is handed over, never published).
  A blocked thread has NO step of its own: it is woken only by a grant (an interrupted PCATCH sleep just resumes with its queue position: a stutter).
  --sem counter is the previous design (any blocked sem_down may take a unit) kept so the mutations stay comparable.
  Properties on every path: FIFO order (a grant always goes to the oldest queued ticket: ORDER), no overtaking (BARGE), no thread blocked for ever while a
  unit exists (STUCK), nothing left behind (STRAND).
  Mutations (fifo): lifo_pop (dispatcher pops the tail), barge_fast (the fast path ignores the queue), lost_handoff (up wakes the head but publishes the unit:
  the head must retake it, a newcomer's fast path can steal it first).  --semonly adds abandonment by DEAD of a queued thread (mutation
  abandon_keep_waiter: it leaves its registration behind and the fast path is dead for ever).

Model (each step is atomic = one cpu.lock critical section, one semaphore op, or one counter RMW):
  normal thread: get -> hold -> put, R times.
     get:  lock{ owner free && (handoffs == 0 || barge allowed) -> take } else lock{ sleepers++ } ; (gap) ; sem_down ; lock{ [woken] handoffs-- ;
           take if owner free (or owner is us) else sleepers++ and sleep again }
     put:  lock{ pending irqs drained; owner = free; if sleepers: sleepers--, handoffs++, post = True; if ctl_waiters: word++ (the release hook,
           fired under cpu.lock like cpu_quiesce_notify) } ; then sem_up(post)
  ctl thread (budget): first probe; waiters++ ; loop { seen = word ; probe (non-woken try-get) ; success -> waiters--, hold ; failure -> {give up
           (deadline) | wait(seen): blocks while word == seen, returns on word != seen, or by timeout/EINTR (give up or re-probe)} }.
           It never touches sleepers/sem: nothing is ever owed to it.
  irq source: lkl_trigger_irq once: lease free (and not reserved) -> runs it itself; else irqs_pending = 1 (drained by the next put).
Safety checked on every reachable state:
  * STUCK: unfinished threads and no enabled step other than ctl timeouts (a ctl timeout can always fire, it must not hide a lost wake of anybody else);
  * IRQ_LOST: a terminal state with an irq still pending;
  * STRAND: a terminal state (everything finished) that leaves a semaphore unit, a reservation, a registered sleeper, a ctl waiter count or an
    owner behind - i.e. a ctl waiter (or anything else) that gave up while a unit/reservation was owed to it.
With --no-timeout (infinite budget, no EINTR) the ctl wait has NO escape: STUCK then proves the release hook never loses a wake for the ctl waiter.
Mutations (must be detected): hook_noword, hook_nowaiters_reg, seen_after_probe, sleeper_abandon (the REJECTED design: the ctl thread registers as a
sleeper and abandons by decrementing sleepers).  hook_always (drop the `waiters != 0` test) is only an optimisation: it must stay clean.
"""
import sys
import argparse

if __name__ == '__main__' and '--pi' in sys.argv:      # the self-lend priority ceiling model (docs/PS5_LEASE_PRIORITY_CEILING.md): tests/lease_pi_model.py
    import lease_pi_model
    sys.exit(lease_pi_model.main([x for x in sys.argv[1:] if x != '--pi']))
from collections import deque

MAXB = 2
WORDMOD = 1 << 30    # the real word is a u32 counter: wrap-around (ABA) needs 2^32 releases between the read and the compare

# thread kinds: 'n' normal, 'c' ctl.  pc codes
N_WANT, N_REG, N_BLOCK, N_WOKEN, HOLD, POST, DONE = 0, 1, 2, 3, 4, 5, 9
C_WANT, C_REGW, C_SEEN, C_PROBE, C_AFTER, C_WAIT, C_ACQ, C_GAVE = 20, 21, 22, 23, 24, 25, 26, 27
C_SL_REG, C_SL_BLOCK, C_SL_WOKEN = 30, 31, 32      # sleeper_abandon mutation
N_REG2, N_QUEUED, POST2, N_RETRY = 6, 7, 8, 10
Y_PARK, Y_PUB = 42, 43                                # courtesy yield: parked (TASK_IDLE) waiting for the next outermost get / the safety timer; mutation publish_late      # fifo semaphore: slow-path down, blocked in the queue, up's dispatcher step, lost_handoff retry


def initial(a):
    thr = tuple(('n', N_WANT, a.rounds, 0) for _ in range(a.normal)) + tuple(('c', C_WANT, a.ctl_rounds, 0) for _ in range(a.ctl))
    return dict(owner=-1, handoffs=0, sleepers=0, sem=0, barges=0, pend=0, irq=0, word=0, waiters=0, semq=(), tick=0, ord=0, gs=0, thr=thr)


def key(s):
    return (s['owner'], s['handoffs'], s['sleepers'], s['sem'], s['barges'], s['pend'], s['irq'], s['word'], s['waiters'], s['semq'], s['tick'], s['ord'], s['gs'], s['thr'])


def cp(s):
    return dict(s)


def setthr(t, i, pc=None, left=None, seen=None):
    k, p, l, sn = t['thr'][i]
    lst = list(t['thr'])
    lst[i] = (k, p if pc is None else pc, l if left is None else left, sn if seen is None else seen)
    t['thr'] = tuple(lst)


def probe(s, t, i, woken):
    """The non-woken/woken try-get under cpu.lock.  Returns 'taken', 'busy'; may add a barge alternative list."""
    raise NotImplementedError


def fast_ok(s, mut):
    """The down fast path: a unit and (unless barge_fast) nobody queued."""
    return s['sem'] > 0 and (not s['semq'] or mut in ('barge_fast', 'lost_handoff'))


def take_fast(t, i, mut):
    if t['semq']:
        t['ord'] = 2                                       # BARGE: took a unit while a thread was queued
    if any(th[1] == N_RETRY for th in t['thr']):
        t['ord'] = 3                                       # STARVE: took the unit a woken older waiter was about to retake (lost_handoff)
    t['sem'] -= 1


def dispatch(t, mut):
    """sem_dispatch under L: hand units to queued waiters, head first.  The granted thread becomes runnable (N_WOKEN) with its unit."""
    while t['semq'] and t['sem'] > 0:
        if mut == 'lifo_pop':
            idx = len(t['semq']) - 1
        else:
            idx = 0
        tid, ticket = t['semq'][idx]
        if ticket != min(q[1] for q in t['semq']):
            t['ord'] = 1                                   # ORDER: not the oldest
        t['semq'] = t['semq'][:idx] + t['semq'][idx + 1:]
        if mut == 'lost_handoff':
            setthr(t, tid, N_RETRY)                        # woken, but the unit is only published: it must retake it
            return
        t['sem'] -= 1
        setthr(t, tid, N_WOKEN)


def succ(s, a, mut):
    out = []   # (label, state); label 'timeout' marks ctl escape steps
    thr = s['thr']
    for i, (kind, pc, left, seen) in enumerate(thr):
        if pc == DONE:
            continue
        if pc == N_WANT or pc == C_WANT or pc == C_PROBE:
            # non-woken try-get (initial probe of a normal thread, first/loop probe of a ctl thread)
            if s['owner'] == -1 and s['handoffs'] == 0:
                t = cp(s); t['owner'] = i; t['gs'] += 1
                if kind == 'n':
                    setthr(t, i, HOLD)
                else:
                    setthr(t, i, C_ACQ if pc == C_PROBE else HOLD)
                    if pc == C_WANT:
                        setthr(t, i, HOLD)
                out.append(('get', t))
                continue
            if s['owner'] == -1 and s['handoffs'] > 0 and s['barges'] < MAXB:      # the reservation expired: barge past it
                t = cp(s); t['owner'] = i; t['barges'] += 1; t['gs'] += 1
                if kind == 'n' or pc == C_WANT:
                    setthr(t, i, HOLD)
                else:
                    setthr(t, i, C_ACQ)
                out.append(('barge', t))
            # busy / reserved
            t = cp(s)
            if kind == 'n':
                t['sleepers'] += 1
                setthr(t, i, N_BLOCK if False else N_REG)
            else:
                if mut == 'sleeper_abandon' and pc == C_WANT:
                    t['sleepers'] += 1
                    setthr(t, i, C_SL_REG)
                elif pc == C_WANT:
                    setthr(t, i, C_REGW)                    # first probe failed: go register
                else:
                    setthr(t, i, C_AFTER)                   # loop probe failed
            out.append(('busy', t))
        elif pc == N_REG:                                    # registered under the lock, now (unlocked) into sem_down
            t = cp(s)
            if a.sem == 'counter':
                if t['sem'] > 0:
                    t['sem'] -= 1; setthr(t, i, N_WOKEN)
                else:
                    setthr(t, i, N_BLOCK)
            elif fast_ok(t, mut):                            # D1: the unlocked fast path
                take_fast(t, i, mut); setthr(t, i, N_WOKEN)
            else:
                setthr(t, i, N_REG2)
            out.append(('sem_down', t))
        elif pc == N_REG2:                                   # D2: under L: try again, else enqueue + register + dispatch, then block
            t = cp(s)
            if fast_ok(t, mut):
                take_fast(t, i, mut); setthr(t, i, N_WOKEN)
            else:
                t['semq'] = t['semq'] + ((i, t['tick']),); t['tick'] += 1
                setthr(t, i, N_QUEUED)
                dispatch(t, mut)
            out.append(('sem_slow', t))
        elif pc == N_RETRY:                                  # lost_handoff: woken head retakes a published unit, else queues again at the tail
            t = cp(s)
            if t['sem'] > 0:
                t['sem'] -= 1; setthr(t, i, N_WOKEN)
            else:
                t['semq'] = t['semq'] + ((i, t['tick']),); t['tick'] += 1
                setthr(t, i, N_QUEUED)
            out.append(('retry', t))
        elif pc == N_BLOCK:                                  # counter mode only
            if s['sem'] > 0:
                t = cp(s); t['sem'] -= 1; setthr(t, i, N_WOKEN); out.append(('wake', t))
        elif pc == N_WOKEN:
            t = cp(s)
            if t['handoffs']:
                t['handoffs'] -= 1
            if t['owner'] != -1 and t['owner'] != i:
                t['sleepers'] += 1; setthr(t, i, N_REG); out.append(('woken_fail', t))
            else:
                t['barges'] = 0; t['owner'] = i; t['gs'] += 1; setthr(t, i, HOLD); out.append(('woken_get', t))
        elif pc == HOLD:
            t = cp(s); t['pend'] = 0
            post = False
            if t['sleepers']:
                t['sleepers'] -= 1; t['handoffs'] += 1; post = True
            t['owner'] = -1
            if mut != 'hook_noword' and (t['waiters'] > 0 or mut == 'hook_always'):
                t['word'] = (t['word'] + 1) % WORDMOD                  # the release hook: bump the event word (and wake)
            nxt = left - 1
            setthr(t, i, POST if post else (thr_start(kind) if nxt > 0 else DONE), nxt)
            out.append(('put', t))
            if a.yield_ and kind == 'n':
                # courtesy yield (cpu_irq.inc lkl_cpu_kthread_courtesy_*): the holder publishes its wait entry BEFORE the lease is released (prepare_to_wait),
                # releases it (idle -> lkl_cpu_put), and sleeps until the next outermost get or the 2 ms safety timer.
                u = cp(s); u['pend'] = 0
                ypost = False
                if u['sleepers']:
                    u['sleepers'] -= 1; u['handoffs'] += 1; ypost = True
                u['owner'] = -1
                if mut != 'hook_noword' and (u['waiters'] > 0 or mut == 'hook_always'):
                    u['word'] = (u['word'] + 1) % WORDMOD
                if ypost:
                    setthr(u, i, POST, nxt, ('Y', u['gs']) if mut != 'publish_late' else ('L', 0))     # the post still has to happen, then park (entry published at the release)
                elif mut == 'publish_late':
                    setthr(u, i, Y_PUB, nxt)
                else:
                    setthr(u, i, Y_PARK, nxt, u['gs'])
                out.append(('yield', u))
        elif pc == Y_PUB:                                    # mutation: the wait entry is published only after the release (a get in between is lost)
            t = cp(s); setthr(t, i, Y_PARK, seen=t['gs']); out.append(('yield_publish', t))
        elif pc == Y_PARK:
            nxt_pc = thr_start(kind) if left > 0 else DONE
            if mut != 'no_wake_on_get' and s['gs'] != seen:  # an outermost get happened since the entry was published: wake_up of courtesy_wait
                t = cp(s); setthr(t, i, nxt_pc); out.append(('yield_woken', t))
            if a.ytimer:                                     # the 2 ms safety hrtimer
                t = cp(s); setthr(t, i, nxt_pc); out.append(('yield_timer', t))
        elif pc == POST:
            t = cp(s); t['sem'] += 1                         # U1: the RMW
            if a.sem == 'fifo' and s['semq']:
                setthr(t, i, POST2)                          # waiters were registered at that instant: the dispatcher still has to run
            else:
                after_post(t, i, kind, left, seen)
            out.append(('post', t))
        elif pc == POST2:
            t = cp(s); dispatch(t, mut)                      # U2: under L
            after_post(t, i, kind, left, seen)
            out.append(('post_dispatch', t))
        # ---- ctl waiter ---------------------------------------------------------------------------------------------------------------
        elif pc == C_REGW:
            t = cp(s)
            if mut != 'hook_nowaiters_reg':
                t['waiters'] += 1
            setthr(t, i, C_SEEN if mut != 'seen_after_probe' else C_PROBE_SEEN_LATE)
            out.append(('reg_waiters', t))
        elif pc == C_SEEN:
            t = cp(s); setthr(t, i, C_PROBE, seen=s['word']); out.append(('read_seen', t))
        elif pc == C_PROBE_SEEN_LATE:
            # mutation: probe first, read the word only afterwards (the wrong order)
            if s['owner'] == -1 and s['handoffs'] == 0:
                t = cp(s); t['owner'] = i; t['gs'] += 1; setthr(t, i, C_ACQ); out.append(('get', t))
            else:
                t = cp(s); setthr(t, i, C_SEEN_LATE); out.append(('busy', t))
        elif pc == C_SEEN_LATE:
            t = cp(s); setthr(t, i, C_WAIT, seen=s['word']); out.append(('read_seen_late', t))
        elif pc == C_AFTER:
            if a.timeout:
                t = cp(s); setthr(t, i, C_GAVE); out.append(('timeout', t))   # deadline reached
            t = cp(s); setthr(t, i, C_WAIT); out.append(('wait_begin', t))
        elif pc == C_WAIT:
            if s['word'] != seen:                                          # the release hook fired since `seen`
                t = cp(s); setthr(t, i, C_SEEN); out.append(('wait_woken', t))
            if a.timeout:
                t = cp(s); setthr(t, i, C_SEEN); out.append(('timeout', t))   # a slice timed out: loop, re-probe
                t = cp(s); setthr(t, i, C_GAVE); out.append(('timeout', t))   # EINTR
        elif pc == C_ACQ:                                                  # acquired inside the loop: give back the waiter count, hold
            t = cp(s)
            if mut != 'hook_nowaiters_reg':
                t['waiters'] -= 1
            setthr(t, i, HOLD); out.append(('unreg', t))
        elif pc == C_GAVE:                                                 # gave up: EBUSY/EINTR, nothing held, nothing owed
            t = cp(s)
            if mut != 'hook_nowaiters_reg':
                t['waiters'] -= 1
            nxt = left - 1
            setthr(t, i, C_WANT if nxt > 0 else DONE, nxt); out.append(('gaveup', t))
        # ---- the rejected design: ctl registers as a sleeper and abandons -------------------------------------------------------------
        elif pc == C_SL_REG:
            t = cp(s)
            if t['sem'] > 0:
                t['sem'] -= 1; setthr(t, i, C_SL_WOKEN)
            else:
                setthr(t, i, C_SL_BLOCK)
            out.append(('sem_down', t))
        elif pc == C_SL_BLOCK:
            if s['sem'] > 0:
                t = cp(s); t['sem'] -= 1; setthr(t, i, C_SL_WOKEN); out.append(('wake', t))
            if a.timeout:                                                  # abandon: withdraw the registration the naive way
                t = cp(s)
                if t['sleepers'] > 0:
                    t['sleepers'] -= 1
                nxt = left - 1
                setthr(t, i, C_WANT if nxt > 0 else DONE, nxt); out.append(('timeout', t))
        elif pc == C_SL_WOKEN:
            t = cp(s)
            if t['handoffs']:
                t['handoffs'] -= 1
            if t['owner'] != -1 and t['owner'] != i:
                t['sleepers'] += 1; setthr(t, i, C_SL_REG); out.append(('woken_fail', t))
            else:
                t['barges'] = 0; t['owner'] = i; t['gs'] += 1; setthr(t, i, HOLD); out.append(('woken_get', t))
    if s['irq'] == 0:
        t = cp(s); t['irq'] = 1
        if not (t['owner'] == -1 and t['handoffs'] == 0):
            t['pend'] = 1                                                   # try_run_irq: busy or reserved -> pending, nobody woken
        out.append(('irq', t))
    return out


def after_post(t, i, kind, left, seen):
    """The thread finished its post: next round, done, or (a courtesy yield) park with the entry published at the release (publish_late: published only now)."""
    if isinstance(seen, tuple):
        setthr(t, i, Y_PARK, seen=(seen[1] if seen[0] == 'Y' else t['gs']))
    else:
        setthr(t, i, thr_start(kind) if left > 0 else DONE)


def thr_start(kind):
    return N_WANT if kind == 'n' else C_WANT


C_PROBE_SEEN_LATE = 40
C_SEEN_LATE = 41


def run(a, mut=None):
    s0 = initial(a)
    seen = {key(s0): None}
    q = deque([s0])
    bad = []
    while q:
        s = q.popleft()
        ns = succ(s, a, mut)
        unfinished = [i for i, th in enumerate(s['thr']) if th[1] != DONE]
        finished_all = not unfinished
        done = finished_all and s['irq'] == 1
        real = [x for x in ns if x[0] != 'timeout']
        if unfinished and not real:
            bad.append(('STUCK', s))
        if done and s['pend']:
            bad.append(('IRQ_LOST', s))
        if done and (s['sem'] or s['handoffs'] or s['sleepers'] or s['waiters'] or s['owner'] != -1):
            bad.append(('STRAND', s))
        if s['waiters'] < 0:
            bad.append(('NEG_WAITERS', s))
        if s['ord'] == 1:
            bad.append(('ORDER', s))
        if s['ord'] == 2:
            bad.append(('BARGE', s))
        if s['ord'] == 3:
            bad.append(('STARVE', s))
        if done and s['semq']:
            bad.append(('STRAND', s))
        for _, t in ns:
            k = key(t)
            if k not in seen:
                seen[k] = key(s)
                q.append(t)
    return len(seen), bad


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--normal', type=int, default=2)
    p.add_argument('--rounds', type=int, default=2)
    p.add_argument('--ctl', type=int, default=1)
    p.add_argument('--ctl-rounds', type=int, default=2)
    p.add_argument('--mutation', default=None)
    p.add_argument('--sem', choices=('fifo', 'counter'), default='fifo')
    p.add_argument('--no-timeout', dest='timeout', action='store_false')
    p.add_argument('--yield', dest='yield_', action='store_true', help='normal threads may take the courtesy yield at the end of a hold (park until the next outermost get or the safety timer)')
    p.add_argument('--no-yield-timer', dest='ytimer', action='store_false')
    p.add_argument('--selftest', action='store_true')
    p.add_argument('--semonly', action='store_true')
    p.add_argument('--downers', type=int, default=3)
    p.add_argument('--ups', type=int, default=3)
    p.add_argument('--dead', action='store_true')
    a = p.parse_args()
    if a.selftest:
        return selftest()
    if a.semonly:
        n, bad = run_sem(a.downers, a.ups, a.dead, a.mutation)
        kinds = sorted({b[0] for b in bad})
        print(f"semonly downers={a.downers} ups={a.ups} dead={a.dead} mutation={a.mutation} states={n} violations={len(bad)} {kinds}")
        for b in bad[:2]:
            print('  ', b[0], b[1])
        return 1 if bad else 0
    n, bad = run(a, a.mutation)
    kinds = sorted({b[0] for b in bad})
    print(f"normal={a.normal}x{a.rounds} ctl={a.ctl}x{a.ctl_rounds} sem={a.sem} timeout={a.timeout} mutation={a.mutation} states={n} violations={len(bad)} {kinds}")
    for b in bad[:2]:
        print('  ', b[0], {k: v for k, v in b[1].items() if k != 'thr'}, b[1]['thr'])
    return 1 if bad else 0


class A:
    def __init__(self, normal, rounds, ctl, ctl_rounds, timeout, sem='fifo', yield_=False, ytimer=True):
        self.normal, self.rounds, self.ctl, self.ctl_rounds, self.timeout, self.sem = normal, rounds, ctl, ctl_rounds, timeout, sem
        self.yield_, self.ytimer = yield_, ytimer


# ---- the semaphore alone (core/host/host_sem.c), with abandonment by DEAD of a queued thread --------------------------------------------------
D_FAST, D_SLOW, D_QUEUED, D_OK, D_ABAND = 0, 1, 2, 3, 4
U_RMW, U_DISP, U_DONE = 10, 11, 12


def run_sem(downers, ups, dead, mut):
    """Downers do one down each and finish holding the unit; uppers do one up each.  A queued, NOT granted downer may be abandoned by DEAD once
    (a grant that raced with DEAD is honoured, so the abandoner never owns a unit).  `wcnt` is the registered-waiter half of the state word."""
    thr = tuple(('d', D_FAST) for _ in range(downers)) + tuple(('u', U_RMW) for _ in range(ups))
    s0 = dict(count=0, wcnt=0, semq=(), tick=0, ord=0, thr=thr)

    def k(s):
        return (s['count'], s['wcnt'], s['semq'], s['tick'], s['ord'], s['thr'])

    def setp(t, i, pc):
        lst = list(t['thr']); lst[i] = (lst[i][0], pc); t['thr'] = tuple(lst)

    def disp(t):
        while t['semq'] and t['count'] > 0:
            idx = len(t['semq']) - 1 if mut == 'lifo_pop' else 0
            tid, ticket = t['semq'][idx]
            if ticket != min(q[1] for q in t['semq']):
                t['ord'] = 1
            t['semq'] = t['semq'][:idx] + t['semq'][idx + 1:]
            t['count'] -= 1; t['wcnt'] -= 1
            setp(t, tid, D_OK)

    def fast(t):
        return t['count'] > 0 and (t['wcnt'] == 0 or mut == 'barge_fast')

    seen = {k(s0): None}
    q = deque([s0])
    bad = []
    while q:
        s = q.popleft()
        out = []
        for i, (kind, pc) in enumerate(s['thr']):
            if kind == 'd' and pc == D_FAST:
                t = dict(s)
                if fast(s):
                    if s['wcnt'] > 0:
                        t['ord'] = 2
                    t['count'] -= 1; setp(t, i, D_OK)
                else:
                    setp(t, i, D_SLOW)
                out.append(('down1', t))
            elif kind == 'd' and pc == D_SLOW:
                t = dict(s)
                if fast(s):
                    if s['wcnt'] > 0:
                        t['ord'] = 2
                    t['count'] -= 1; setp(t, i, D_OK)
                else:
                    t['semq'] = t['semq'] + ((i, t['tick']),); t['tick'] += 1; t['wcnt'] += 1
                    setp(t, i, D_QUEUED)
                    disp(t)
                out.append(('down2', t))
            elif kind == 'd' and pc == D_QUEUED:
                if dead:
                    t = dict(s)
                    t['semq'] = tuple(e for e in t['semq'] if e[0] != i)
                    if mut != 'abandon_keep_waiter':
                        t['wcnt'] -= 1
                    setp(t, i, D_ABAND)
                    out.append(('timeout', t))              # DEAD is an event, not progress
            elif kind == 'u' and pc == U_RMW:
                t = dict(s); t['count'] += 1
                setp(t, i, U_DISP if s['wcnt'] > 0 else U_DONE)
                out.append(('up1', t))
            elif kind == 'u' and pc == U_DISP:
                t = dict(s); disp(t); setp(t, i, U_DONE); out.append(('up2', t))
        unfinished = [i for i, (kd, pc) in enumerate(s['thr']) if pc not in (D_OK, D_ABAND, U_DONE)]
        real = [x for x in out if x[0] != 'timeout']
        if unfinished and not real:
            bad.append(('STUCK', s))
        if not unfinished:
            if s['semq'] or s['wcnt'] != len(s['semq']):
                bad.append(('STRAND', s))
        if s['ord'] == 1:
            bad.append(('ORDER', s))
        if s['ord'] == 2:
            bad.append(('BARGE', s))
        for _, t in out:
            kk = k(t)
            if kk not in seen:
                seen[kk] = None
                q.append(t)
    return len(seen), bad


def selftest():
    """The banked result: clean configurations stay clean, every mutation that must be caught is caught."""
    ok = True
    clean = [(2, 2, 1, 2, True), (2, 2, 1, 2, False), (3, 1, 1, 2, True), (3, 1, 1, 2, False), (2, 1, 2, 2, True), (2, 1, 2, 2, False), (1, 2, 2, 2, True), (3, 2, 1, 1, False)]
    for cfg in clean:
        n, bad = run(A(*cfg, sem='counter'))
        print(f"clean   sem=counter normal={cfg[0]}x{cfg[1]} ctl={cfg[2]}x{cfg[3]} timeout={cfg[4]}: states={n} violations={len(bad)}")
        ok &= not bad
    must_catch = [('hook_noword', (2, 2, 1, 2, False)), ('hook_nowaiters_reg', (2, 2, 1, 2, False)), ('seen_after_probe', (2, 2, 1, 2, False)),
                  ('sleeper_abandon', (2, 2, 1, 2, True))]
    for mut, cfg in must_catch:
        n, bad = run(A(*cfg, sem='counter'), mut)
        print(f"mutated sem=counter {mut:20s} timeout={cfg[4]}: states={n} violations={len(bad)} {sorted({b[0] for b in bad})}")
        ok &= bool(bad)
    n, bad = run(A(2, 2, 1, 2, False, sem='counter'), 'hook_always')
    print(f"variant hook_always (no waiters test, harmless): states={n} violations={len(bad)}")
    ok &= not bad
    # the strictly FIFO host_sem (default --sem fifo) and the previous counter, with the lease protocol and the ctl waiter
    for cfg in [(2, 2, 1, 2, True), (2, 2, 1, 2, False), (3, 1, 1, 2, True), (3, 1, 1, 2, False), (2, 1, 2, 2, True), (4, 1, 1, 1, True)]:
        n, bad = run(A(*cfg, sem='fifo'))
        print(f"clean   sem=fifo    normal={cfg[0]}x{cfg[1]} ctl={cfg[2]}x{cfg[3]} timeout={cfg[4]}: states={n} violations={len(bad)} {sorted({b[0] for b in bad})}")
        ok &= not bad
    for mut in ('lifo_pop', 'barge_fast', 'lost_handoff'):
        found = False
        for cfg in [(2, 2, 1, 2, False), (3, 1, 1, 1, False)]:
            n, bad = run(A(*cfg, sem='fifo'), mut)
            print(f"mutated sem=fifo {mut:13s} normal={cfg[0]}x{cfg[1]} ctl={cfg[2]}x{cfg[3]}: states={n} violations={len(bad)} {sorted({b[0] for b in bad})}")
            found |= bool(bad)
        ok &= found
    # the courtesy yield (cpu_irq.inc): any normal thread may park at the end of a hold until the next outermost get or the 2 ms safety timer
    for cfg in [(1, 2, 0, 2, False), (2, 2, 0, 2, False), (2, 2, 1, 1, True), (3, 1, 1, 1, False)]:
        n, bad = run(A(*cfg, sem='fifo', yield_=True))
        print(f"clean   yield    normal={cfg[0]}x{cfg[1]} ctl={cfg[2]}x{cfg[3]} timeout={cfg[4]}: states={n} violations={len(bad)} {sorted({b[0] for b in bad})}")
        ok &= not bad
    for mut in ('publish_late', 'no_wake_on_get'):                  # with the safety timer a lost wake is only latency: no violation
        n, bad = run(A(2, 2, 0, 2, False, sem='fifo', yield_=True), mut)
        print(f"timer   yield {mut:14s} normal=2x2: states={n} violations={len(bad)} (benign with the safety timer)")
        ok &= not bad
    for mut in (None, 'publish_late', 'no_wake_on_get'):            # without the timer the last parked thread can sleep for ever: the timer is REQUIRED
        n, bad = run(A(2, 2, 0, 2, False, sem='fifo', yield_=True, ytimer=False), mut)
        print(f"notimer yield {str(mut):14s} normal=2x2: states={n} violations={len(bad)} {sorted({b[0] for b in bad})}")
        ok &= bool(bad)
    # the semaphore alone, abandonment by DEAD
    for d, u, dead in [(2, 2, False), (3, 3, False), (3, 3, True), (4, 4, True)]:
        n, bad = run_sem(d, u, dead, None)
        print(f"clean   semonly downers={d} ups={u} dead={dead}: states={n} violations={len(bad)} {sorted({b[0] for b in bad})}")
        ok &= not bad
    for mut in ('lifo_pop', 'barge_fast', 'abandon_keep_waiter'):
        found = False
        for d, u, dead in [(3, 3, True), (4, 4, True)]:
            n, bad = run_sem(d, u, dead, mut)
            print(f"mutated semonly {mut:20s} downers={d} ups={u} dead={dead}: states={n} violations={len(bad)} {sorted({b[0] for b in bad})}")
            found |= bool(bad)
        ok &= found
    print('RESULT', 'OK' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
