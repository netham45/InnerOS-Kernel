#!/usr/bin/env python3
"""Exhaustive model of the guest's readiness cache with post-call masks and cacheable listeners (kernel/arch/lkl/kernel/host_socket.c host_ready_eval / host_ready_used /
host_accept_impl; core/net/net_sock.c op_recv / op_send post_mask, op_poll's listener pre-accept).

Part 1 - a recv's post-call mask.  Shared: data (what the native socket holds), gen (the direction's generation), pub (the mask the last upcall published), the guest cache
(valid, mask, seen generation).  Threads, one atomic step each, every interleaving:
  upcall x2 (data arrives):     data += 1 ; gen += 1 ; pub = (data > 0)         (sockbuf lock: the append and its upcall are one step)
  recv:  sample gen ; consume all data (core, under the lock) ; read the post mask (core, unlocked: data > 0 NOW) ; apply (guest): valid and gen == sample -> mask = post,
         seen = gen ; otherwise valid = false
  poll (once, anywhere): valid and seen != gen -> adopt pub ; valid -> its mask ; else a host POLL (mask = data > 0, valid, seen = gen)
Safety: at the end a poll answers exactly data > 0 - a stale negative would be a hang (nobody is told), a stale positive a spurious ready.

Part 2 - a listener.  Connections queue in the native accept queue; a POLL pre-accepts one into a stash; ACCEPT takes the stash first.  A new connection is an upcall (gen++,
pub = unknown: the guest always re-polls on a generation change).  Safety: after every ACCEPT the cache must not still claim readable when nothing is left to accept.
"""
import sys

sys.setrecursionlimit(100000)


def recv_model(check_gen=True, sample_before=True, apply=True):
    seen = set()
    bad = 0
    # (data, gen, pub, valid, mask, seen_gen, u, rpc, g0, post, ppc)
    stack = [(1, 0, True, True, True, 0, 0, 0, 0, False, 0)]          # start: one item queued, cache valid and readable
    while stack:
        s = stack.pop()
        if s in seen:
            continue
        seen.add(s)
        data, gen, pub, valid, mask, sgen, u, rpc, g0, post, ppc = s
        moves = []
        if u < 2:                                                      # an item arrives (append + upcall are one step)
            moves.append((data + 1, gen + 1, True, valid, mask, sgen, u + 1, rpc, g0, post, ppc))
        if rpc == 0 and sample_before:
            moves.append((data, gen, pub, valid, mask, sgen, u, 1, gen, post, ppc))
        elif rpc == 0:
            moves.append((data, gen, pub, valid, mask, sgen, u, 1, g0, post, ppc))
        elif rpc == 1:                                                 # the core consumes everything
            moves.append((0, gen, pub, valid, mask, sgen, u, 2, g0, post, ppc))
        elif rpc == 2:                                                 # the core reads the post mask, unlocked
            moves.append((data, gen, pub, valid, mask, sgen, u, 3, g0, data > 0, ppc))
        elif rpc == 3:                                                 # the guest applies it
            g_sample = g0 if sample_before else gen
            if not apply or (valid and check_gen and gen != g_sample):
                moves.append((data, gen, pub, False, mask, sgen, u, 4, g0, post, ppc))
            elif valid:
                moves.append((data, gen, pub, True, post, gen, u, 4, g0, post, ppc))
            else:
                moves.append((data, gen, pub, valid, mask, sgen, u, 4, g0, post, ppc))
        if ppc == 0:                                                   # one poll evaluation at any point
            v, m, sg = valid, mask, sgen
            if v and sg != gen:
                m, sg = pub, gen
            if not v:
                v, m, sg = True, data > 0, gen
            moves.append((data, gen, pub, v, m, sg, u, rpc, g0, post, 1))
        if not moves:
            # terminal: a final poll must answer the truth
            v, m, sg = valid, mask, sgen
            if v and sg != gen:
                m, sg = pub, gen
            if not v:
                m = data > 0
            if m != (data > 0):
                bad += 1
            continue
        stack.extend(moves)
    return len(seen), bad


def listener_model(invalidate=True):
    seen = set()
    bad = 0
    # (queue, stash, gen, valid, mask, seen_gen, arrived, apc, polled)
    stack = [(0, 0, 0, True, False, 0, 0, 0, 0)]
    while stack:
        s = stack.pop()
        if s in seen:
            continue
        seen.add(s)
        queue, stash, gen, valid, mask, sgen, arrived, apc, polled = s
        moves = []
        if arrived < 2:                                                # a connection arrives (upcall: gen++, mask unknown)
            moves.append((queue + 1, stash, gen + 1, valid, mask, sgen, arrived + 1, apc, polled))
        # a poll evaluation: valid and generation unchanged -> the cache; else a host POLL (pre-accept one into the stash)
        if polled < 2:
            if valid and sgen == gen:
                moves.append((queue, stash, gen, valid, mask, sgen, arrived, apc, polled + 1))
            else:
                q, st = queue, stash
                if st == 0 and q > 0:
                    q, st = q - 1, 1
                moves.append((q, st, gen, True, st > 0, gen, arrived, apc, polled + 1))
        # the guest ACCEPT: takes the stash, else a connection from the queue (the native accept), else EAGAIN
        if apc < 2:
            q, st, took = queue, stash, False
            if st > 0:
                st, took = st - 1, True
            elif q > 0:
                q, took = q - 1, True
            if took:
                moves.append((q, st, gen, False if invalidate else valid, mask, sgen, arrived, apc + 1, polled))
            else:                                                      # EAGAIN: the cached "readable" is cleared when the generation is unchanged
                nm = mask and not (valid and sgen == gen)
                moves.append((q, st, gen, valid, nm if invalidate else mask, sgen, arrived, apc + 1, polled))
        if not moves:
            # terminal: a poll right now must not report readable with nothing to accept, nor miss a connection
            if valid and sgen == gen:
                answer = mask
            else:
                answer = stash + queue > 0
            if answer != (stash + queue > 0):
                bad += 1
            continue
        stack.extend(moves)
    return len(seen), bad


def check():
    states, bad = recv_model()
    assert bad == 0, 'post-call mask: a stale cache survives'
    print(f'  post-call mask: {states} states, no stale cache')
    for name, kw in (('applied without the generation check', dict(check_gen=False)),
                     ('generation sampled after the call', dict(sample_before=False))):
        _, bad = recv_model(**kw)
        assert bad > 0, f'mutant survived: {name}'
        print(f'  mutant killed: {name}')
    states, bad = listener_model()
    assert bad == 0, 'listener: a stale cache survives'
    print(f'  listener cache: {states} states, no stale cache')
    _, bad = listener_model(invalidate=False)
    assert bad > 0, 'mutant survived: accept does not invalidate the cache'
    print('  mutant killed: accept does not invalidate the cache')
    print('PASS net_post_mask_model')


if __name__ == '__main__':
    check()
