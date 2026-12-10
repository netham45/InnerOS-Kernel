#!/usr/bin/env python3
"""Check SMP advisory CPU-token wake, strict fallback and ctl deadline schedules."""
from collections import Counter, defaultdict, deque
from dataclasses import dataclass
from itertools import permutations, product
from pathlib import Path
import re
import os
import subprocess
import tempfile


SOURCE = Path(__file__).resolve().parents[1] / 'kernel/arch/lkl/kernel/cpu_lease.inc'
IRQ_SOURCE = SOURCE.with_name('cpu_irq.inc')
ADVICE, STRICT = 'advice', 'strict'


def target(cpu):
    return 'target', cpu


@dataclass
class Slot:
    owner: str | None = None
    slow: bool = False
    online: bool = True
    busy: bool = False
    hard: object = None
    last_targeted: bool = False
    event: bool = False
    credit: bool = False
    nominated: bool = False
    ready: bool = False


class Lease:
    def __init__(self, size, retries, cadence):
        self.slots = [Slot() for _ in range(size)]
        self.retries, self.cadence = retries, cadence
        self.locked = self.closed = self.destroyed = False
        self.wait = {}
        self.losses = Counter()
        self.unnotified, self.notified = Counter(), Counter()
        self.posts = defaultdict(deque)  # producer's granted but physically unposted wakes
        self.fifo = defaultdict(deque)   # host down() order, not registration order
        self.units = Counter()           # posted before down()
        self.received = set()            # delivered but not acknowledged by the protocol
        self.turn = self.event = self.commits = 0

    def check(self):
        if self.closed:
            return
        registered = Counter(self.wait.values())
        assert registered == self.unnotified + self.notified
        accounted = Counter(q for posts in self.posts.values() for q in posts)
        accounted.update(self.units)
        accounted.update(self.wait[t] for t in self.received)
        assert accounted == +self.notified
        assert Counter(s.hard for s in self.slots if s.hard) == Counter(
            {q: n for q, n in self.notified.items()
             if q != ADVICE and n and (q == STRICT or self.slots[q[1]].online)})
        assert len({s.owner for s in self.slots if s.owner}) == sum(bool(s.owner) for s in self.slots)
        for s in self.slots:
            assert not (s.owner and s.hard)
        if self.unnotified[ADVICE] or self.unnotified[STRICT]:
            assert all(s.slow for s in self.slots)

    def probe(self, who, requested=None, grant=None, fast=False, provisional=False):
        if self.closed:
            return None
        for i in range(len(self.slots)) if requested is None else (requested,):
            s = self.slots[i]
            if (s.owner or not s.online or s.hard != grant or
                    ((not grant) and s.busy) or (fast and s.slow)):
                continue
            s.owner = who
            s.hard = None
            if not provisional:
                self.commits += 1
            return i
        return None

    def mark(self, requested=None):
        for i in range(len(self.slots)) if requested is None else (requested,):
            self.slots[i].slow = True

    def clear_slow(self, i):
        if not (self.unnotified[ADVICE] or self.unnotified[STRICT] or
                self.unnotified[target(i)] or self.slots[i].hard):
            self.slots[i].slow = False

    def rearm(self, who, requested=None):
        assert who not in self.wait
        self.mark(requested)
        i = self.probe(who, requested)
        if i is not None:
            self.clear_slow(i)
        elif not self.closed and (requested is None or self.slots[requested].online):
            q = target(requested) if requested is not None else (
                ADVICE if self.losses[who] < self.retries else STRICT)
            self.wait[who] = q
            self.unnotified[q] += 1
        self.check()
        return i

    def down(self, who):
        assert not self.destroyed
        q = self.wait[who]
        if self.units[q]:
            self.units[q] -= 1
            self.received.add(who)
        else:
            self.fifo[q].append(who)
        self.check()

    def choose(self, producer, q):
        assert self.unnotified[q] > 0
        self.unnotified[q] -= 1
        self.notified[q] += 1
        self.posts[producer].append(q)

    def post(self, producer):
        assert not self.destroyed
        q = self.posts[producer].popleft()
        if not self.posts[producer]:
            del self.posts[producer]
        if self.fifo[q]:
            self.received.add(self.fifo[q].popleft())
        else:
            self.units[q] += 1
        self.check()
        return q

    def release(self, i, producer, *, reservation=False, marked=None):
        s = self.slots[i]
        assert s.owner == producer and not s.hard
        if reservation:
            assert self.commits == 0 or producer == 'ctl'
        if s.busy and not self.closed:
            s.event = True
        if not s.slow and marked:
            marked()  # registrar wins between fast release load and CAS
        if s.slow and s.online and not s.busy and not self.closed:
            pin = target(i)
            if self.unnotified[pin] and (not self.unnotified[STRICT] or not s.last_targeted):
                s.hard, s.last_targeted = pin, True
            elif self.unnotified[STRICT]:
                s.hard, s.last_targeted = STRICT, False
            if s.hard:
                self.choose(producer, s.hard)
            if self.unnotified[ADVICE]:
                self.turn += bool(s.hard)
                if not s.hard or self.turn == self.cadence:
                    self.turn = 0
                    self.choose(producer, ADVICE)
        s.owner = None
        self.clear_slow(i)
        self.event += 1  # owner clear precedes the ctl event
        if s.event and not s.hard:
            s.credit = True
        self.check()

    def receive(self, who):
        assert who in self.received
        self.received.remove(who)
        q = self.wait.pop(who)
        if self.closed:
            return None
        self.notified[q] -= 1
        if q == ADVICE:
            i = self.probe(who)
            if i is None:
                self.losses[who] += 1
        else:
            if q != STRICT and not self.slots[q[1]].online:
                self.check()
                return None
            i = self.probe(who, None if q == STRICT else q[1], grant=q)
            assert i is not None
        if i is not None:
            self.clear_slow(i)
        self.check()
        return i

    def stop(self, i):
        s = self.slots[i]
        assert s.owner and s.hard is None
        s.online = False
        q = target(i)
        for _ in range(self.unnotified[q]):
            self.choose('stop', q)
        s.owner = None

    def close(self):
        if self.closed:
            return
        self.closed = True
        for q, count in self.unnotified.items():
            self.posts['cancel'].extend([q] * count)
        if not self.posts['cancel']:
            del self.posts['cancel']
        self.unnotified.clear()
        self.notified.clear()
        for s in self.slots:
            s.hard = None

    def dead_dequeue(self, who):
        self.fifo[self.wait[who]].remove(who)
        del self.wait[who]

    def can_confirm(self):
        return self.closed and not (self.posts or self.wait or any(s.owner for s in self.slots))

    def ctl_retry(self, *, deadline, entry, validate, fast, wake):
        if wake == 'signal':
            return 'EINTR'
        if wake == 'dead' or self.closed:
            return 'ESHUTDOWN'
        if entry >= deadline:
            return 'EBUSY'
        i = self.probe('ctl', fast=fast, provisional=True)
        if i is None:
            return 'EBUSY' if validate >= deadline else 'retry'
        if validate >= deadline:
            self.release(i, 'ctl', reservation=True)
            return 'EBUSY'
        self.commits += 1
        return 'ok'


def rearm_races(make):
    for marked_first, abort, barger_releases in product((False, True), repeat=3):
        m = make(1)
        m.slots[0].owner = 'initial'
        if marked_first:
            m.release(0, 'initial', reservation=abort, marked=lambda: m.rearm('waiter'))
        else:
            m.release(0, 'initial', reservation=abort)
            assert m.rearm('waiter') == 0
            continue
        assert m.slots[0].hard is None and m.probe('barger', fast=True) == 0
        m.down('waiter')
        m.post('initial')
        assert m.receive('waiter') is None
        if barger_releases:
            m.release(0, 'barger')
            assert m.rearm('waiter') == 0
        else:
            assert m.rearm('waiter') is None
            m.release(0, 'barger')
            assert m.post('barger') == ADVICE
            m.down('waiter')
            assert m.receive('waiter') == 0


def physical_posts(make):
    for release_order, post_order, enqueue_order in product(
            permutations(range(2)), permutations(range(2)), permutations(('a', 'b'))):
        m = make(2)
        for i, s in enumerate(m.slots):
            s.owner = f'p{i}'
        for who in ('a', 'b'):
            m.rearm(who)
        m.down(enqueue_order[0])
        for i in release_order:
            m.release(i, f'p{i}')
        for i in post_order:
            m.post(f'p{i}')
        assert len(m.received) == 1 and m.unnotified[ADVICE] == 0
        assert m.notified[ADVICE] == 2 and m.units[ADVICE] == 1
        m.down(enqueue_order[1])
        assert m.receive('b') != m.receive('a')
        assert not (m.wait or m.received or m.posts)


def strict_fallback(make):
    for final_probe in (False, True):
        m = make(1)
        assert m.probe('owner') == 0
        for n in range(m.retries):
            m.rearm('a')
            assert m.wait['a'] == ADVICE and m.losses['a'] == n
            m.release(0, 'owner')
            assert m.probe('owner', fast=True) == 0
            m.post('owner')
            m.down('a')
            assert m.receive('a') is None
        assert m.losses['a'] == m.retries
        if final_probe:
            m.release(0, 'owner')
            assert m.rearm('a') == 0
            continue
        m.rearm('a')
        assert m.wait['a'] == STRICT
        strict = deque(('a', 'b'))
        pinned = deque(('p0', 'p1'))
        m.losses['b'] = m.retries
        m.rearm('b')
        m.down('a')
        m.down('b')
        for name in pinned:
            m.rearm(name, 0)
            m.down(name)
        m.rearm('fresh')
        owner, old_queue = 'owner', None
        for turn in range(1, 2 * m.cadence + 1):
            q = target(0) if turn % 2 else STRICT
            queue = pinned if q == target(0) else strict
            recipient = queue.popleft()
            m.release(0, owner)
            assert m.slots[0].hard == q and m.probe('barger') is None
            assert m.post(owner) == q
            assert m.receive(recipient) == 0
            if turn % m.cadence == 0:
                assert m.post(owner) == ADVICE  # same release has two posts
                m.down('fresh')
                assert m.receive('fresh') is None
                m.losses['fresh'] = 0  # a continuing stream of new advisory callers
                m.rearm('fresh')
            if old_queue is not None:
                m.rearm(owner, 0 if old_queue is pinned else None)
                m.down(owner)
                old_queue.append(owner)
            owner, old_queue = recipient, queue


def pinned_rq_carrier(make):
    m = make(2)
    assert m.probe('holder', 0) == 0
    m.rearm('pinned', 0)  # migration disabled: CPU1 free is irrelevant
    m.down('pinned')
    m.stop(0)
    assert m.post('stop') == target(0)
    assert not m.slots[0].online and not m.slots[0].hard
    assert m.probe('resume', 0) is None and m.probe('unbound') == 1
    # STOP's waiter consumes its notification but cannot claim an offline CPU.
    assert m.receive('pinned') is None
    m.rearm('waiter')
    m.release(1, 'unbound')
    m.post('unbound')
    m.down('waiter')
    m.slots[1].busy = True  # Linux remote enqueue outruns the advisory wake
    assert m.receive('waiter') is None
    for kick_first in (False, True):
        m = make(1)
        assert m.probe('owner') == 0
        s = m.slots[0]
        m.locked = True
        # Failed IRQ trylock queues: the kick cannot take a partial token.
        assert m.locked and s.owner == 'owner'
        s.event = kick_first
        m.release(0, 'owner')
        if not kick_first:
            s.event = True
            s.credit = not s.owner and not s.hard
        assert s.credit
        # An early credit isn't scheduler readiness; publish the successor
        # without a FREE gap, then READY, keeping a single pending credit.
        assert m.probe('predecessor') == 0
        s.nominated = True
        s.owner = 'carrier'
        assert s.credit and not s.ready and m.probe('other') is None
        s.ready = True
        assert s.credit and s.nominated
        s.credit = s.nominated = s.ready = False
        assert s.owner == 'carrier'


def ctl_deadline(make):
    for fast, wake, expire_before_cas in product((False, True), ('timeout', 'late event'), (False, True)):
        m = make(1)
        assert m.probe('holder') == 0
        m.rearm('endpoint')
        before_probe = m.event
        assert m.ctl_retry(deadline=7, entry=3, validate=4, fast=fast, wake='event') == 'retry'
        m.release(0, 'holder')
        # Release before host sleep: don't miss the event even with the
        # advisory physical post stalled. A later retry is still bounded.
        assert m.event != before_probe and not m.slots[0].hard
        before = m.commits
        assert m.ctl_retry(deadline=7, entry=9 if expire_before_cas else 6,
                           validate=9, fast=fast, wake=wake) == 'EBUSY'
        assert m.commits == before and m.slots[0].owner is None
        assert m.ctl_retry(deadline=7, entry=5, validate=6, fast=fast, wake='event') == 'ok'
        assert m.ctl_retry(deadline=7, entry=8, validate=9, fast=fast, wake='signal') == 'EINTR'
        assert m.ctl_retry(deadline=7, entry=8, validate=9, fast=fast, wake='dead') == 'ESHUTDOWN'


def terminal_and_pi(make):
    for closure, before_free, enqueue_first in product(
            ('HALT', 'DEAD', 'shutdown'), (False, True), (False, True)):
        m = make(1)
        assert m.probe('owner') == 0
        m.rearm('advice')
        m.rearm('pinned', 0)
        m.rearm('more')
        if enqueue_first:
            m.down('advice')
        m.turn = m.cadence - 1
        if before_free:
            m.close()
            assert not m.can_confirm()
            m.release(0, 'owner')
        else:
            m.release(0, 'owner')
            assert list(m.posts['owner']) == [target(0), ADVICE]
            m.post('owner')        # close between the producer's two posts
            m.close()
        assert not m.can_confirm()
        old_posts = {p: tuple(q) for p, q in m.posts.items()}
        m.close()
        assert old_posts == {p: tuple(q) for p, q in m.posts.items()}
        if closure == 'DEAD' and enqueue_first:
            m.dead_dequeue('advice')  # before pinned producer finishes
        for who in list(m.wait):
            if who not in m.received and who not in m.fifo[m.wait[who]]:
                m.down(who)
        for producer in tuple(m.posts):
            while producer in m.posts:
                assert not m.can_confirm()
                m.post(producer)
        for who in tuple(m.received):
            assert m.receive(who) is None
        assert m.can_confirm()
        m.destroyed = True
    # Linux's PI owner, not a donation from the native token mutex, must run
    # to resolve the futex. Native progress delivers wakes; bounded fallback
    # then keeps a competing native endpoint from consuming the strict slot.
    m = make(1)
    assert m.probe('medium') == 0
    linux_prio = {'low': 80, 'high': 10}
    linux_prio['low'] = min(linux_prio['low'], linux_prio['high'])
    for _ in range(m.retries):
        m.rearm('low')
        m.release(0, 'medium')
        assert m.probe('medium') == 0
        m.post('medium')
        m.down('low')
        assert m.receive('low') is None
    m.rearm('low')
    m.release(0, 'medium')
    assert m.probe('medium') is None and m.post('medium') == STRICT
    m.down('low')
    assert m.receive('low') == 0 and linux_prio['low'] == 10
    m.release(0, 'low')
    assert m.probe('high') == 0


def irq_sharding_contended():
    source = IRQ_SOURCE.read_text()
    start = source.index('int lkl_cpu_try_run_irq(int irq)')
    end = source.index('\n}\n', start) + 2
    # Compile the actual SMP IRQ selection function with deterministic host
    # lease-lock probes.  A regex or a duplicate Python queue model can pass
    # while the C function still defers to the busy preferred CPU.
    fixture = r'''
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#define BIT(n) (1UL << (n))
#define READ_ONCE(x) (x)
#define LKL_IDLE_WAITING 1
#define LKL_IDLE_CREDIT 2
#define LKL_IDLE_CANCELLED 4
#define LKL_CPU_PROBE 1
#define LKL_CPU_ACCT_HOLD_IRQ 1
#define PF_TOKEN_TRY 1
#define PF_TOKEN_STAMP(name) unsigned long name = 0
#define pf_token_acquired(nr, count, kind, flags, extra, request, start) ((void)(request))
struct lkl_cpu { int carrier_wake, count, acct_hint; unsigned long acct_start; };
static struct lkl_cpu lkl_cpus[4];
static int online[4], slots, idle, queued, probes[4], lock_contended;
static unsigned long eligible;
static unsigned long lkl_irq_target_mask(int irq) { (void)irq; return eligible; }
static unsigned lkl_ncpus(void) { return (unsigned)slots; }
static int cpu_online(int nr) { return online[nr]; }
static int __cpu_try_get_lock(int n, int wake, int nr, bool nowait,
                              unsigned long deadline, struct lkl_cpu **cpu)
{
    (void)n; (void)wake; (void)nowait; (void)deadline;
    probes[nr]++;
    if (nr == idle && lock_contended) return -EAGAIN;
    if (nr != idle) return -EBUSY;
    *cpu = &lkl_cpus[nr];
    return 2;
}
static void __cpu_try_get_unlock(int ret, int n) { (void)ret; (void)n; }
static void lkl_cpu_enter(struct lkl_cpu *cpu) { (void)cpu; }
static void lkl_irq_queue(int nr, int irq) { (void)irq; queued = nr; }
''' + source[start:end] + r'''
int main(void)
{
    unsigned cases = 0;
    slots = 4;
    for (int preferred = 0; preferred < slots; preferred++)
        for (idle = 0; idle < slots; idle++) {
            if (idle == preferred) continue;
            eligible = (1UL << slots) - 1;
            for (int nr = 0; nr < slots; nr++) {
                online[nr] = 1;
                lkl_cpus[nr].carrier_wake = nr == idle ? LKL_IDLE_WAITING : 0;
                lkl_cpus[nr].count = 1;
                probes[nr] = 0;
            }
            lock_contended = 1;
            queued = -1;
            if (lkl_cpu_try_run_irq(preferred) != 0 || queued != idle ||
                probes[idle] != 1 || probes[preferred] != 0) {
                fprintf(stderr, "idle contention: preferred=%d idle=%d queued=%d\n",
                        preferred, idle, queued);
                return 1;
            }
            cases++;
            lock_contended = 0;
            queued = -1;
            if (lkl_cpu_try_run_irq(preferred) <= 0 || queued != -1) return 2;
            cases++;
        }
    printf("irq idle-candidate contention: %u real-function cases OK\n", cases);
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='irq-routing-') as td:
        src, exe = Path(td) / 'irq.c', Path(td) / 'irq'
        src.write_text(fixture)
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall',
                        '-Wextra', '-Werror', '-Wno-sign-compare',
                        str(src), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


def selftest():
    source = SOURCE.read_text()
    retries, cadence = (int(re.search(rf'#define LKL_CPU_ADVISORY_{key} (\d+)U', source)[1])
                        for key in ('RETRIES', 'CADENCE'))
    assert (retries, cadence) == (2, 4)
    for start, end in (('static int lkl_cpu_try_fast(', 'static int lkl_cpu_get_locked('),
                       ('static int lkl_cpu_get_locked(', 'static int __cpu_try_get_lock(')):
        body = source[source.index(start):source.index(end)]
        assert body.index('lkl_cpu_deadline_expired') < body.index('lkl_cpu_abort_reservation') < body.index('lkl_cpu_commit_hold')
    irq_sharding_contended()
    print('irq idle-candidate contention: OK')
    for case in (rearm_races, physical_posts, strict_fallback, pinned_rq_carrier,
                 ctl_deadline, terminal_and_pi):
        case(lambda size: Lease(size, retries, cadence))
        print(f'advisory {case.__name__}: OK')
    return True


if __name__ == '__main__':
    selftest()
