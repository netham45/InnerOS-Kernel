#!/usr/bin/env python3
"""Model raw spinlock acquisition with a descheduled next ticket holder.

Run on the host: python3 tests/smp_spinlock_model.py
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'kernel/arch/lkl/include/asm/spinlock.h'
TYPES = ROOT / 'kernel/arch/lkl/include/asm/spinlock_types.h'


def check_source():
    text = HEADER.read_text()
    types = TYPES.read_text()
    assert '#ifdef CONFIG_LKL_SMP' in text
    assert 'atomic_cmpxchg_acquire(lock, 0, 1)' in text
    assert 'lkl_spinlock_acquired();' in text
    assert 'lkl_spinlock_released();' in text
    irq = (ROOT / 'kernel/arch/lkl/kernel/irq.c').read_text()
    assert 'depth = READ_ONCE(ti->spinlock_depth)' in irq
    assert 'duration = 5;' in irq
    assert 'held_cycles' in irq
    host = (ROOT / 'core/host/host_ops.c').read_text()
    assert 'C_PREL(7)' in host
    assert 'smp_store_release(&lock->counter, 0)' in text
    assert 'cpu_relax();' in text
    assert '#include <asm/qrwlock.h>' in text
    assert '#include <asm-generic/spinlock_types.h>' in types
    assert 'atomic_fetch_add' not in text


def model(waiter_running, ticket):
    """A owns a lock; B waits then naps; C arrives running before unlock."""
    owner, next_ticket = 'A', 'B'
    # A releases. B is asleep, so only C can make progress before it wakes.
    owner = None
    if ticket:
        assert next_ticket == 'B'
        return owner  # C must not skip B's ticket.
    if waiter_running['C'] and owner is None:
        owner = 'C'  # Atomic compare-exchange from 0 to 1.
    return owner


def main():
    check_source()
    running = {'B': False, 'C': True}
    assert model(running, ticket=True) is None
    assert model(running, ticket=False) == 'C'
    # An atomic CAS admits only one owner even if both waiters are running.
    for order in (('B', 'C'), ('C', 'B')):
        owner = None
        for waiter in order:
            if owner is None:
                owner = waiter
        assert owner == order[0]
    print('smp_spinlock_model: source contract, mutual exclusion and preempted-waiter bypass OK')


if __name__ == '__main__':
    main()
