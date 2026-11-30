#!/usr/bin/env python3
"""Check SMP's lazy sleep-stack suffix clear against the eager UP behavior.

A copied task inherits a valid zero-terminated frame array from its parent;
all subsequent schedule() captures must preserve that invariant, including
alternating shallow/deep call stacks. A nonzero first missing frame is the
only case that needs to clear the old suffix.
"""
from itertools import product
from pathlib import Path


def capture(previous, frames):
    slots = list(previous)
    slots[0] = frames[0]
    cleared = False
    for level in range(1, len(slots)):
        if level == len(frames):
            if slots[level]:
                slots[level:] = [0] * (len(slots) - level)
                cleared = True
            break
        slots[level] = frames[level]
    return slots, cleared


def main():
    source = (Path(__file__).resolve().parents[1] / "kernel/kernel/sched/core.c").read_text()
    body = source.split("static __always_inline void lkl_note_sleep_site", 1)[1].split(
        "static bool lkl_try_direct_block", 1
    )[0]
    assert "#ifndef CONFIG_LKL_SMP\n\tmemset(&tsk->thread.sleep_pc[1]" in body
    assert "if (unlikely(READ_ONCE(tsk->thread.sleep_pc[level])))" in body
    assert "memset(&tsk->thread.sleep_pc[level], 0," in body
    assert "level * sizeof(tsk->thread.sleep_pc[0])" in body

    for n in (6, 12):  # ordinary and LKL_SLEEP_DIAG frame counts
        cases = skips = 0
        for depths in product(range(1, n + 1), repeat=3):
            slots = [0] * n
            for generation, depth in enumerate(depths, 1):
                frames = [generation * 100 + i for i in range(depth)]
                slots, cleared = capture(slots, frames)
                assert slots == frames + [0] * (n - depth), (depths, slots)
                cases += 1
                skips += not cleared
        assert skips > 0
        print(f"ok SMP sleep-site {n}-frame zero-tail equivalence: "
              f"{cases} captures, {skips} clears skipped")


if __name__ == "__main__":
    main()
