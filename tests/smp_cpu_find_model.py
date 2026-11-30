#!/usr/bin/env python3
"""Check native token lookup while a scheduler handoff precedes slot installation."""
from itertools import product
from pathlib import Path

from _src import read_source

SELF, OTHER, FREE = 7, 8, 0


def find(owners, ti):
    """Mirror lkl_cpu_find: cached TI owner first, then the mismatched-slot scan."""
    if ti is not None:
        cpu, _tid = ti
        if cpu < len(owners) and owners[cpu] == SELF:
            return cpu
    return next((cpu for cpu, owner in enumerate(owners) if owner == SELF), -1)


def main():
    root = Path(__file__).resolve().parents[1]
    source = read_source(root, 'kernel/arch/lkl/kernel/cpu.c')
    lookup = source.split('static int lkl_cpu_find(lkl_thread_t self)', 1)[1]
    lookup = lookup.split('\nint lkl_cpu_self(void)', 1)[0]
    fast, scan = lookup.split('for (nr = 0; nr < lkl_ncpus(); nr++)', 1)
    # A stale/missing slot cannot reject ownership before the owner scan.
    assert 'return -1;' not in fast
    assert 'return nr;' in fast and 'return nr;' in scan

    checked = 0
    slots = (None, *((cpu, tid) for cpu in (0, 1, 2)
                     for tid in (SELF, OTHER)))
    for owners in product((FREE, SELF, OTHER), repeat=2):
        if owners.count(SELF) > 1:
            continue  # a native thread may hold at most one token
        expected = owners.index(SELF) if SELF in owners else -1
        for ti in slots:
            assert find(owners, ti) == expected, (owners, ti)
            checked += 1

    old_ti = (0, SELF)
    assert find((OTHER, FREE), old_ti) == -1
    # __switch_to publishes CPU1's owner before waking SELF; its old slot
    # still names SELF's task on CPU0. The previous early return on ti->tid
    # incorrectly reported -1 here, causing a second sem_down on a held token.
    assert find((OTHER, SELF), old_ti) == 1
    assert find((OTHER, SELF), (1, SELF)) == 1
    assert find((OTHER, SELF), None) == 1  # bootstrap/missing native slot
    print(f'ok cross-CPU owner-before-slot handoff: {checked} owner/slot states')


if __name__ == '__main__':
    main()
