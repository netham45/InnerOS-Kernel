#!/usr/bin/env python3
"""Decode a `lklctl test-prof dump` (core/include/lkl_prof.h ring of a TEST blob) into per-wake stage timings.

Input lines: "tsc cpu ev who arg" (hex who/arg), as printed by `lklctl test-prof dump`.
One wake = a waker thread entering a syscall (SYS_ENTER), its Linux entry waking a sleeping task through the lease hand-off (sem up with a queued
waiter: UP_WAKE0/UP_WAKE1), and the woken task's thread resuming (DOWN_WOKE on that semaphore) and returning to user mode (SYS_EXIT).

Stages (microseconds):
  enter    SYS_ENTER(waker)    -> LINUX_BEGIN     core entry path before Linux runs (vec_handle: lease/bind/stack)
  linux    LINUX_BEGIN         -> UP_BEGIN        Linux: syscall entry, futex_wake, scheduler, switch_to up to sem_up of the next task
  lock     UP_BEGIN            -> UP_WAKE0        host sem: bucket lock + dispatch
  wakeup   UP_WAKE0            -> UP_WAKE1        the FreeBSD wakeup() call (sched_add, IPI to the target CPU)
  resume   UP_WAKE1            -> DOWN_WOKE       the woken thread leaves its sleep (negative = it ran before wakeup() returned: same-CPU preemption)
  lat      UP_WAKE0            -> DOWN_WOKE       wakeup() call to the wakee running: the FreeBSD wake latency
  return   DOWN_WOKE           -> SYS_EXIT(wakee) wakee thread back in Linux/core up to its return to FreeBSD
  total    SYS_ENTER(waker)    -> SYS_EXIT(wakee)
and the two CPUs involved (waker thread's, wakee's): same / cross.
usage: lkl-wake-profile.py DUMP [--tsc-mhz F] [--show N]
"""
import argparse
import statistics
import sys

ENTER, LBEGIN, LEND, EXIT = 1, 2, 3, 4
UPB, UPW0, UPW1, UPE, DNB, DNS, DNW, DNE = 10, 11, 12, 13, 20, 21, 22, 23
NAMES = {1: 'SYS_ENTER', 2: 'LINUX_BEGIN', 3: 'LINUX_END', 4: 'SYS_EXIT', 10: 'UP_BEGIN', 11: 'UP_WAKE0', 12: 'UP_WAKE1', 13: 'UP_END',
         20: 'DOWN_BEGIN', 21: 'DOWN_SLEEP', 22: 'DOWN_WOKE', 23: 'DOWN_END'}


def load(path):
    recs = []
    for line in open(path):
        if line.startswith('#') or line.startswith('{') or not line.strip():
            continue
        t, cpu, ev, who, arg = line.split()
        recs.append((int(t), int(cpu), int(ev), int(who, 16), int(arg, 16)))
    recs.sort(key=lambda r: r[0])
    return recs


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p / 100))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump')
    ap.add_argument('--tsc-mhz', type=float, default=2000.0, help='TSC ticks per microsecond (default 2000)')
    ap.add_argument('--show', type=int, default=0, help='print the raw timelines of the first N wakes')
    a = ap.parse_args()
    recs = load(a.dump)
    us = lambda d: d / a.tsc_mhz
    stages = {k: [] for k in ('enter', 'linux', 'lock', 'wakeup', 'resume', 'lat', 'return', 'total')}
    cross = same = 0
    shown = 0
    n = len(recs)
    for i, r in enumerate(recs):
        if r[2] != UPW0:
            continue
        sem = r[3]
        # the waker: the last SYS_ENTER before, on the same CPU if possible
        enter = next((recs[j] for j in range(i, -1, -1) if recs[j][2] == ENTER), None)
        if enter is None:
            continue
        lbeg = next((recs[j] for j in range(i, -1, -1) if recs[j][2] == LBEGIN and recs[j][3] == enter[3]), None)
        upb = next((recs[j] for j in range(i, -1, -1) if recs[j][2] == UPB and recs[j][3] == sem), None)
        w1 = next((recs[j] for j in range(i, n) if recs[j][2] == UPW1 and recs[j][3] == sem), None)
        woke = next((recs[j] for j in range(i, n) if recs[j][2] == DNW and recs[j][3] == sem), None)
        if lbeg is None or upb is None or w1 is None or woke is None:
            continue
        jw = recs.index(woke)
        ex = next((recs[j] for j in range(jw, n) if recs[j][2] == EXIT and recs[j][3] != enter[3]), None)
        if ex is None:
            continue
        stages['enter'].append(us(lbeg[0] - enter[0]))
        stages['linux'].append(us(upb[0] - lbeg[0]))
        stages['lock'].append(us(r[0] - upb[0]))
        stages['wakeup'].append(us(w1[0] - r[0]))
        stages['resume'].append(us(woke[0] - w1[0]))
        stages['lat'].append(us(woke[0] - r[0]))
        stages['return'].append(us(ex[0] - woke[0]))
        stages['total'].append(us(ex[0] - enter[0]))
        if woke[1] == r[1]:
            same += 1
        else:
            cross += 1
        if shown < a.show:
            shown += 1
            t0 = enter[0]
            print('--- wake %d: waker cpu %d -> wakee cpu %d' % (shown, r[1], woke[1]))
            lo = recs.index(enter)
            for q in recs[lo:recs.index(ex) + 1]:
                print('  %+8.2f us cpu%-2d %-11s who=%x arg=%x' % (us(q[0] - t0), q[1], NAMES.get(q[2], str(q[2])), q[3] & 0xfffff, q[4]))
    if not stages['total']:
        print('no complete wake found in %d records' % n)
        return 1
    print('%d wakes, wakee on the same CPU as the waker %d, on another CPU %d' % (len(stages['total']), same, cross))
    print('%-8s %8s %8s %8s %8s' % ('stage', 'p50', 'p90', 'p99', 'mean'))
    for k, v in stages.items():
        print('%-8s %8.2f %8.2f %8.2f %8.2f' % (k, pct(v, 50), pct(v, 90), pct(v, 99), statistics.mean(v)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
