#!/usr/bin/env python3
"""Exhaustively check any-free-CPU IRQ delivery and exact-once deferred drain."""
from itertools import product


def deliver(ncpus, affinity, held, idle, preferred, irq, queues, seen):
    targets = [cpu for delta in range(ncpus)
               if (cpu := (preferred + delta) % ncpus) in affinity]
    for prefer_idle in (True, False):
        for cpu in targets:
            if cpu not in held and (not prefer_idle or cpu in idle):
                seen.append((irq, cpu))
                return
    queues[targets[0]].append(irq)


def check(ncpus, affinity, held, idle):
    queues = [[] for _ in range(ncpus)]
    seen = []
    for irq, preferred in enumerate((0, ncpus - 1)):
        deliver(ncpus, affinity, held, idle, preferred, irq, queues, seen)
    free = set(range(ncpus)) - held
    if free & affinity:
        assert not any(queues), (ncpus, affinity, held, idle, queues)
    # Every owner eventually releases; a pending source can be taken only by
    # its designated CPU, and exchanging its queue clears each bit once.
    for cpu in range(ncpus):
        seen.extend((irq, cpu) for irq in queues[cpu])
        queues[cpu].clear()
    assert len(seen) == 2
    assert sorted(irq for irq, _ in seen) == [0, 1]
    assert all(cpu in affinity for _, cpu in seen)
    assert all(not q for q in queues)


def main():
    cases = 0
    for ncpus in range(1, 5):
        for bits in range(1, 1 << ncpus):
            affinity = {cpu for cpu in range(ncpus) if bits & (1 << cpu)}
            for states in product((0, 1, 2), repeat=ncpus):
                # 0 = held; 1 = free idle carrier; 2 = free non-idle.
                held = {cpu for cpu, state in enumerate(states) if state == 0}
                idle = {cpu for cpu, state in enumerate(states) if state == 1}
                check(ncpus, affinity, held, idle)
                cases += 1
    print(f"smp_irq_affinity_model PASS cases={cases}")


if __name__ == "__main__":
    main()
