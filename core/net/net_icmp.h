/*
 * net_icmp.h - state of the ICMP echo proxy (LKL_TARGET_NET_ICMP; included by net_sock.c, code in net_icmp.inc).  See lkl_net.h (lkl_net_icmp_echo) for the design.
 *
 * Memory is fixed: one heap block (struct net_icmp) allocated by lkl_net_init, no allocation per packet.  The pending ring is the hand-off from the guest's NIC transmit path (any thread,
 * hlock) to the lkl-net thread; the outstanding table, the raw socket and its buffer belong to the lkl-net thread alone.
 */
#ifndef LKL_NET_ICMP_H
#define LKL_NET_ICMP_H

#include "lkl_net.h"

#define ICMP_RING 32u                    /* echo requests waiting for the lkl-net thread */
#define ICMP_TAB 64u                     /* echoes sent and not yet answered */
#define ICMP_RX_BUF 2048u                /* one received IP packet (header + ICMP, an unfragmented 1500-byte datagram) */
#define ICMP_LIFETIME_NS 10000000000ull  /* an unanswered echo is forgotten after 10 s (ping -W default) */
#define ICMP_RETRY_NS 30000000000ull     /* after a failed raw socket the next attempt is at least this far away: no retry storm */
#define ICMP_RX_BUDGET 64u               /* replies taken per pump pass; the rest is picked up on the next pass (net_kick) */

struct icmp_pend {
    lkl_u8 dst[4];
    lkl_u32 len;
    lkl_u8 icmp[LKL_NET_ICMP_MAX];
};

struct icmp_ent {
    lkl_u8 used;
    lkl_u8 dst[4];
    lkl_u8 idseq[4];                     /* ICMP identifier and sequence, as on the wire */
    lkl_u64 deadline;                    /* OPS->time() ns */
};

enum { ICMP_SOCK_NONE = 0, ICMP_SOCK_OPEN = 1, ICMP_SOCK_FAILED = 2 };

struct net_icmp {
    void *lock;                          /* lkl_host_hlock: ring head/tail and the slot copy */
    lkl_u32 head, tail;                  /* ring indices, count up */
    struct icmp_pend ring[ICMP_RING];
    struct icmp_ent tab[ICMP_TAB];       /* lkl-net thread only */
    lkl_u8 rx[ICMP_RX_BUF];              /* lkl-net thread only */
    int fd;
    void *fp, *so;
    int src;                             /* irq source: the raw socket's readiness upcall raises it, its handler (lkl-irq kthread) kicks the lkl-net thread */
    lkl_u32 state;                       /* ICMP_SOCK_*, atomic: the producer side fails fast while FAILED */
    lkl_u64 retry_at;                    /* FAILED: no new attempt before this OPS->time() */
};

#endif
