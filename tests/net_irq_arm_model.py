#!/usr/bin/env python3
"""Exhaustive model of the host-socket one-shot IRQ arm protocol (core/net/net_sock.c net_upcall, kernel/arch/lkl/kernel/host_socket.c host_arm / host_ready / host_ready_used).

Shared state: the socket's data count (what the native stack holds), the direction's generation, the arm bit, an IRQ-pending flag (the slot and word bits raised, the guest handler
not yet run).  Two threads, every listed step one atomic action, interleaved in every possible order:

  core upcall, once per arriving item:
      data += 1 ; gen += 1 ; FENCE ; if arm: { arm = 0 ; raise }
  guest waiter (host_ready / the data-call paths):
      sample gen ; try to consume (data > 0: take it all, start over) ; arm ; FENCE ; re-read gen (moved: start over) ; sleep until the IRQ is delivered

A lost wakeup is a terminal state: the waiter asleep, items outstanding, nothing left that can wake it.  The protocol must have none; every mutant below must have one.

Memory model: x86-like store buffering.  A store (the guest's arm bit, the core's generation) is visible to the OTHER side only after a flush; a FENCE flushes the executing
side's own buffer; the core's claim of the arm bit (a locked fetch_and) is globally visible at once.  The mutants delete a fence or the re-read.
"""
import sys

sys.setrecursionlimit(1_000_000)


def run(items, recheck=True, guest_fence=True, core_fence=True, core_raises=True):
    """Explore every interleaving; return (states visited, lost-wakeup terminal states)."""
    seen = set()
    lost = 0
    # (data, gen, gen_vis, arm, arm_vis, irq, cpc, produced, wpc, g0, consumed, asleep)
    #   gen_vis: the generation as the waiter sees it; arm_vis: the arm bit as the core sees it.
    stack = [(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)]
    while stack:
        s = stack.pop()
        if s in seen:
            continue
        seen.add(s)
        data, gen, gen_vis, arm, arm_vis, irq, cpc, produced, wpc, g0, consumed, asleep = s
        moves = []
        # ---- core upcall
        if produced < items:
            if cpc == 0:                       # the native stack appends the item
                moves.append((data + 1, gen, gen_vis, arm, arm_vis, irq, 1, produced, wpc, g0, consumed, asleep))
            elif cpc == 1:                     # generation++ : sits in the core's store buffer until the fence / a flush
                moves.append((data, gen + 1, gen_vis, arm, arm_vis, irq, 2, produced, wpc, g0, consumed, asleep))
            elif cpc == 2:                     # FENCE: drain the core's buffer (the generation becomes visible to the waiter)
                moves.append((data, gen, gen if core_fence else gen_vis, arm, arm_vis, irq, 3, produced, wpc, g0, consumed, asleep))
            elif cpc == 3:                     # read the arm bit as the core sees it; if set, claim it and raise
                if core_raises and arm_vis:
                    moves.append((data, gen, gen_vis, 0, 0, 1, 0, produced + 1, wpc, g0, consumed, asleep))
                else:
                    moves.append((data, gen, gen_vis, arm, arm_vis, irq, 0, produced + 1, wpc, g0, consumed, asleep))
        # ---- spontaneous flushes of the buffered stores
        if gen_vis != gen:
            moves.append((data, gen, gen, arm, arm_vis, irq, cpc, produced, wpc, g0, consumed, asleep))
        if arm_vis != arm and arm == 1:
            moves.append((data, gen, gen_vis, arm, arm, irq, cpc, produced, wpc, g0, consumed, asleep))
        # ---- guest waiter
        if consumed < items and not asleep:
            if wpc == 0:                       # sample the generation
                moves.append((data, gen, gen_vis, arm, arm_vis, irq, cpc, produced, 1, gen_vis, consumed, asleep))
            elif wpc == 1:                     # the data call: take what is there, or find nothing
                if data > 0:
                    moves.append((0, gen, gen_vis, arm, arm_vis, irq, cpc, produced, 0, 0, consumed + data, asleep))
                else:
                    moves.append((data, gen, gen_vis, arm, arm_vis, irq, cpc, produced, 2, g0, consumed, asleep))
            elif wpc == 2:                     # arm: the store is buffered
                moves.append((data, gen, gen_vis, 1, arm_vis, irq, cpc, produced, 3, g0, consumed, asleep))
            elif wpc == 3:                     # FENCE (the locked set_bit): drain the guest's buffer
                moves.append((data, gen, gen_vis, arm, arm if guest_fence else arm_vis, irq, cpc, produced, 4, g0, consumed, asleep))
            elif wpc == 4:                     # re-read the generation
                if recheck and gen_vis != g0:
                    moves.append((data, gen, gen_vis, arm, arm_vis, irq, cpc, produced, 0, 0, consumed, asleep))
                else:
                    moves.append((data, gen, gen_vis, arm, arm_vis, irq, cpc, produced, 5, g0, consumed, 1))   # sleep
        if asleep and irq:                     # the IRQ is delivered and wakes the waiter
            moves.append((data, gen, gen_vis, arm, arm_vis, 0, cpc, produced, 0, 0, consumed, 0))
        if not moves:
            if consumed < items:
                lost += 1
            continue
        stack.extend(moves)
    return len(seen), lost


MUTANTS = {
    'no re-read of the generation after arming': dict(recheck=False),
    'no full barrier between arm and re-read (guest side)': dict(guest_fence=False),
    'no full barrier between generation++ and the arm read (core side)': dict(core_fence=False),
    'the core never raises': dict(core_raises=False),
}


def check():
    total = 0
    for items in (1, 2, 3):
        states, lost = run(items)
        assert lost == 0, f'the protocol loses a wakeup ({items} items)'
        total += states
        print(f'  protocol, {items} item(s): {states} states, 0 lost wakeups')
    for name, kw in MUTANTS.items():
        bad = max(run(items, **kw)[1] for items in (1, 2, 3))
        assert bad > 0, f'mutant survived (no lost wakeup found): {name}'
        print(f'  mutant killed: {name}')
    print(f'PASS net_irq_arm_model ({total} states; protocol safe, {len(MUTANTS)} mutants lose a wakeup)')


if __name__ == '__main__':
    check()
