#!/usr/bin/env python3
"""The per-CPU idle carrier (idle_host/N) must never compete with a runnable guest task.

Defect (live pf46 session, kvmhost collect-pf46-20261212T010307Z): idle_host/N was a plain SCHED_NORMAL kernel thread that is always runnable
(kernel/arch/lkl/kernel/syscalls.c idle_host_task_loop).  While it was rq->curr and any other task was runnable, lkl_sched_needs_pass() was true, the loop
called schedule(), and EEVDF re-picked the carrier (equal weight, earliest deadline) without a switch: ~4M passes/s, 250 ms lease holds with 241 ms on CPU
(`lease-long cpu=0 comm=idle_host/0 held_ms=250 pass=1049822`), ~50 % of a busy vCPU (kcompactd0) and up to a slice of wake latency.

Fix: lkl_create_idle_host() gives the carrier SCHED_IDLE (weight 3, still the fair class, so its vruntime still passes the token) and threads.c keeps its
host thread off the SCHED_IDLE native priority.  This test (1) runs a small EEVDF model of the carrier loop for both policies and (2) checks that the
source carries the fix and the fair-class rules the model relies on.

Model: one vCPU, entities with weight / vruntime / deadline (virtual slice = slice * 1024 / weight), eligibility vruntime <= weighted average, pick =
eligible entity with the earliest deadline, run-to-parity slice protection for the current entity, preempt-on-wake rule of check_preempt_wakeup_fair
(a SCHED_IDLE current is always preempted by a non-idle wake).  The carrier loop is idle_host_task_loop: while another task is runnable it calls
schedule() (one pass costs PASS_NS) and, when schedule() re-picks the carrier, spins again.

Usage: idle_carrier_sched_model.py [--selftest]
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _src import read_source  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
NICE0 = 1024
IDLE_W = 3
SLICE_NS = 3_000_000
PASS_NS = 250
TICK_NS = 1_000_000


class Ent:
    def __init__(self, name, weight, idle_policy):
        self.name, self.weight, self.idle = name, weight, idle_policy
        self.v = 0.0
        self.deadline = 0.0
        self.ran_ns = 0


def avg_v(ents):
    return sum(e.v * e.weight for e in ents) / sum(e.weight for e in ents)


def pick(ents, curr, protected):
    if protected and curr is not None and curr.v <= avg_v(ents):
        return curr
    avg = avg_v(ents)
    elig = [e for e in ents if e.v <= avg + 1e-9] or ents
    return min(elig, key=lambda e: e.deadline)


def charge(e, ns):
    e.ran_ns += ns
    e.v += ns * NICE0 / e.weight


def new_slice(e):
    e.deadline = e.v + SLICE_NS * NICE0 / e.weight


def busy_vcpu(carrier_idle, total_ns=200_000_000, exclusive=False):
    """A task that is always runnable (kcompactd0) next to the carrier.  Returns (carrier share, carrier passes, task wait ns)."""
    task = Ent('task', NICE0, False)
    carrier = Ent('idle_host', IDLE_W if carrier_idle else NICE0, carrier_idle)
    ents = [task, carrier]
    for e in ents:
        new_slice(e)
    now, passes, curr, slice_start = 0, 0, carrier, 0
    max_wait, wait_start = 0, 0
    while now < total_ns:
        if curr is carrier:
            # the carrier loop: needs_pass is true (task runnable) -> schedule() -> pick
            now += PASS_NS
            charge(carrier, PASS_NS)
            passes += 1
            protected = (now - slice_start) < SLICE_NS and carrier.v <= avg_v(ents)
            nxt = task if exclusive else pick(ents, carrier, protected)
            if nxt is not carrier:
                curr, slice_start = nxt, now
                new_slice(curr)
                max_wait = max(max_wait, now - wait_start)
        else:
            run = min(TICK_NS, total_ns - now)
            now += run
            charge(task, run)
            protected = (now - slice_start) < SLICE_NS and task.v <= avg_v(ents)
            nxt = task if exclusive else pick(ents, task, protected)
            if nxt is not task:
                curr, slice_start, wait_start = nxt, now, now
                new_slice(curr)
            elif now - slice_start >= SLICE_NS:
                new_slice(task)
                slice_start = now
    return carrier.ran_ns / total_ns, passes, max_wait


def wake_latency(carrier_idle):
    """The carrier is rq->curr, spinning; a sleeper wakes.  Returns the time until the sleeper runs (ns)."""
    sleeper = Ent('kwin', NICE0, False)
    carrier = Ent('idle_host', IDLE_W if carrier_idle else NICE0, carrier_idle)
    carrier.v = 5e6          # the carrier has been running; the waker enters with lag 0 at the average
    sleeper.v = carrier.v
    for e in (sleeper, carrier):
        new_slice(e)
    # check_preempt_wakeup_fair: a SCHED_IDLE current is always preempted by a non-idle wake (fair.c cse_is_idle && !pse_is_idle)
    if carrier.idle:
        return 0
    # equal-weight peers: no preemption while the carrier is slice-protected; it spins until its slice ends
    return SLICE_NS - 1_000


def model_checks():
    fails = []
    share_n, passes_n, wait_n = busy_vcpu(False)
    share_i, passes_i, wait_i = busy_vcpu(True)
    share_x, passes_x, wait_x = busy_vcpu(True, exclusive=True)
    print('SCHED_NORMAL carrier              : share=%.1f%% passes=%d max task wait=%d us' % (share_n * 100, passes_n, wait_n // 1000))
    print('SCHED_IDLE carrier (policy only)  : share=%.2f%% passes=%d max task wait=%d us' % (share_i * 100, passes_i, wait_i // 1000))
    print('SCHED_IDLE + never-picked (fix)   : share=%.2f%% passes=%d max task wait=%d ns' % (share_x * 100, passes_x, wait_x))
    if not (share_n > 0.30 and passes_n > 100_000):
        fails.append('model does not reproduce the defect with a SCHED_NORMAL carrier (share %.2f passes %d)' % (share_n, passes_n))
    if not share_i < 0.01:
        fails.append('SCHED_IDLE carrier still takes %.2f%% of a busy vCPU' % (share_i * 100))
    if not passes_i * 50 < passes_n:
        fails.append('carrier pass count did not collapse (%d vs %d)' % (passes_i, passes_n))
    # the shipped rule (fair.c pick_next_entity): no pick, no slice, one pass to hand over
    if round(share_x * 200_000_000) > PASS_NS or passes_x != 1:
        fails.append('carrier ran against runnable work: share %.6f, passes %d' % (share_x, passes_x))
    if not wait_x <= PASS_NS:
        fails.append('runnable task waited %d ns behind the carrier' % wait_x)
    lat_n, lat_i = wake_latency(False), wake_latency(True)
    print('wake latency behind a spinning carrier: SCHED_NORMAL=%d us, SCHED_IDLE=%d us' % (lat_n // 1000, lat_i // 1000))
    if lat_n < 1_000_000:
        fails.append('model does not show the SCHED_NORMAL wake delay')
    if lat_i != 0:
        fails.append('wake behind SCHED_IDLE carrier is not immediate (%d ns)' % lat_i)
    return fails


def source_checks():
    fails = []
    sysc = read_source(ROOT, 'kernel/arch/lkl/kernel/syscalls.c')
    b = sysc.index('struct task_struct *lkl_create_idle_host(unsigned int cpu)')
    body = sysc[b:sysc.index('\n}\n', b)]
    if 'sched_setscheduler_nocheck(task, SCHED_IDLE' not in body:
        fails.append('lkl_create_idle_host does not set SCHED_IDLE')
    if body.index('sched_setscheduler_nocheck') > body.rindex('return task;'):
        fails.append('SCHED_IDLE is set after the carrier is returned')
    thr = read_source(ROOT, 'kernel/arch/lkl/kernel/threads.c')
    if 'p->policy) == SCHED_IDLE && !lkl_cpu_is_idle_host(p)' not in thr:
        fails.append('the carrier host thread is not exempt from the SCHED_IDLE native priority')
    fair = read_source(ROOT, 'kernel/kernel/sched/fair.c')
    if 'if (cse_is_idle && !pse_is_idle)\n\t\tgoto preempt;' not in fair:
        fails.append('fair.c lost the idle-current wake preemption rule the carrier relies on')
    core = read_source(ROOT, 'kernel/kernel/sched/core.c')
    if 'unlikely(need_resched() && lkl_cpu_is_idle_host(current))' not in core:
        fails.append('__schedule_loop lost the carrier single-pass exit')
    if not ('lkl_se_is_carrier(se)) && cfs_rq->nr_running > 1' in fair and 'lkl_pick_non_carrier(cfs_rq)' in fair):
        fails.append('pick_next_entity does not exclude the carrier while another entity is queued')
    if 'if (lkl_se_is_carrier(se))\n\t\t\tcontinue;' not in fair:
        fails.append('lkl_pick_non_carrier does not skip the carrier')
    return fails


def main():
    fails = model_checks() + source_checks()
    for f in fails:
        print('FAIL', f)
    print('idle_carrier_sched_model: %d failures' % len(fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
