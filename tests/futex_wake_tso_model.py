#!/usr/bin/env python3
"""Exhaustive x86-TSO model of the lease-free private FUTEX_WAKE (docs/PS5_FUTEX_WAKE_FAST.md).

Two threads share the futex word `word` (0 = the value the waiter saw before sleeping) and the hash bucket counter `cnt`:

  waker  (the core's fast path, no lease)      waiter (futex_wait_setup, under the lease)
    A1  word = 1        (user store)             B1  cnt = 1               (futex_hb_waiters_inc: the counter store)
    A2  FENCE           (B: the fast path)       B2  FENCE                 (futex_hb_waiters_inc: the barrier (A))
    A3  c = cnt; hit iff c == 0                  B3  r = word; sleeps iff r == 0   (futex_get_value_locked)

Memory model: TSO.  Every thread has a FIFO store buffer; a load reads the newest entry of its own buffer for that variable, else memory;
buffer entries drain to memory at any time, oldest first; a FENCE (mfence / the locked instruction a seq_cst fence compiles to) executes only
with an empty own buffer.  Every interleaving of the program steps and the drain steps is explored.

SAFETY: it must never happen that the waker HITS (answers "0 woken") while the waiter SLEEPS (did not see the waker's store): that is a lost wakeup.
(A refusal, `cnt != 0`, is always safe: the ordinary entry wakes under the lease.)  The model also runs the broken variants (no waker fence, no waiter fence, counter
read before the store is fenced ...) and requires each to be caught: the checker must be able to see the bug it guards.
"""
import sys

WAKER = [("st", "word", 1), ("fence",), ("ld", "cnt", "c")]
WAITER = [("st", "cnt", 1), ("fence",), ("ld", "word", "r")]


def run(waker, waiter):
    # state: (pcA, pcB, bufA, bufB, word, cnt, c, r)
    init = (0, 0, (), (), 0, 0, None, None)
    seen, stack = set(), [init]
    bad = 0
    while stack:
        st = stack.pop()
        if st in seen:
            continue
        seen.add(st)
        pcA, pcB, bufA, bufB, word, cnt, c, r = st
        mem = {"word": word, "cnt": cnt}
        if pcA == len(waker) and pcB == len(waiter) and not bufA and not bufB:
            hit = c == 0
            slept = r == 0
            if hit and slept:
                bad += 1
            continue
        # drain steps
        if bufA:
            (v, x), rest = bufA[0], bufA[1:]
            m = dict(mem); m[v] = x
            stack.append((pcA, pcB, rest, bufB, m["word"], m["cnt"], c, r))
        if bufB:
            (v, x), rest = bufB[0], bufB[1:]
            m = dict(mem); m[v] = x
            stack.append((pcA, pcB, bufA, rest, m["word"], m["cnt"], c, r))
        # program steps
        for who in (0, 1):
            prog = waker if who == 0 else waiter
            pc = pcA if who == 0 else pcB
            buf = bufA if who == 0 else bufB
            if pc >= len(prog):
                continue
            op = prog[pc]
            nb, nc, nr = buf, c, r
            if op[0] == "st":
                nb = buf + ((op[1], op[2]),)
            elif op[0] == "fence":
                if buf:
                    continue                      # a fence waits for the buffer to drain
            else:                                 # load
                val = None
                for (v, x) in reversed(buf):
                    if v == op[1]:
                        val = x
                        break
                if val is None:
                    val = mem[op[1]]
                if op[2] == "c":
                    nc = val
                else:
                    nr = val
            if who == 0:
                stack.append((pcA + 1, pcB, nb, bufB, word, cnt, nc, nr))
            else:
                stack.append((pcA, pcB + 1, bufA, nb, word, cnt, nc, nr))
    return len(seen), bad


def main():
    fails = 0
    cases = [
        ("protocol (both fences)", WAKER, WAITER, 0),
        ("no waker fence", [op for op in WAKER if op[0] != "fence"], WAITER, 1),
        ("no waiter fence", WAKER, [op for op in WAITER if op[0] != "fence"], 1),
        ("no fences at all", [op for op in WAKER if op[0] != "fence"], [op for op in WAITER if op[0] != "fence"], 1),
        ("waker reads the counter before storing the word", [("ld", "cnt", "c"), ("st", "word", 1), ("fence",)], WAITER, 1),
        ("waiter reads the word before the counter increment", [op for op in WAKER], [("ld", "word", "r"), ("st", "cnt", 1), ("fence",)], 1),
    ]
    for name, w, b, want_bad in cases:
        states, bad = run(w, b)
        ok = (bad > 0) == bool(want_bad)
        print(("ok  " if ok else "FAIL"), name, "states=%d lost-wakeup-outcomes=%d (expected %s)" % (states, bad, "some" if want_bad else "none"))
        fails += 0 if ok else 1
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
