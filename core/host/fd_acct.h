/*
 * fd_acct.h - per-owner ledger of the descriptors the core holds in the kproc "lkl" table (KF1).  One relaxed add per install or close; never read on a
 * hot path.  live = opened - closed: an owner whose live count only grows is the one that exhausts the table.  An owner with opened == 0 has no
 * install site yet (see fd_acct.c for which sites exist).
 *
 * The counters are a weak, hidden definition so that every translation unit that counts (and every host test that builds one of them alone)
 * links without listing fd_acct.c; fd_acct.c only formats them.
 */
#ifndef LKL_FD_ACCT_H
#define LKL_FD_ACCT_H

#include "lkl_core_abi.h"

enum lkl_fd_owner {
    LKL_FA_BRIDGE,      /* bridge: connection sockets, endpoint directory fds, rights received from the server before they are classified */
    LKL_FA_RELAY,       /* bridge pipe relays (socketpair ends, adopted pipe ends) */
    LKL_FA_WIN,         /* window objects handed to the server as rights (bridge side); window.c exports, object create and grow */
    LKL_FA_SOCK,        /* guest sockets (net_sock.c) and the ICMP proxy socket */
    LKL_FA_GPU,         /* GPU blob exports handed to the server as rights; dev_gpu.c's own fds are not counted yet (GP1 owner) */
    LKL_FA_SND,         /* virtio-snd directory fd and its kqueue */
    LKL_FA_KQ,          /* kqueues other than snd's: no site yet */
    LKL_FA_PART,        /* block partition files: no site yet (dev_blk_file.c belongs to BlkDurabilityFix) */
    LKL_FA_N
};

/* [owner][0] = opened, [owner][1] = closed */
extern lkl_u64 lkl_fd_acct[LKL_FA_N][2] __attribute__((weak, visibility("hidden")));
lkl_u64 lkl_fd_acct[LKL_FA_N][2] __attribute__((weak, visibility("hidden")));

static inline void lkl_fd_acct_open(unsigned owner)
{
    __atomic_add_fetch(&lkl_fd_acct[owner][0], 1, __ATOMIC_RELAXED);
}

static inline void lkl_fd_acct_close(unsigned owner)
{
    __atomic_add_fetch(&lkl_fd_acct[owner][1], 1, __ATOMIC_RELAXED);
}

/* Move one descriptor between owners (it stays open). */
static inline void lkl_fd_acct_move(unsigned from, unsigned to)
{
    lkl_fd_acct_close(from);
    lkl_fd_acct_open(to);
}

/* Line producers (body only, no "ps5: stats: " prefix, no newline, always NUL-terminated, at most n-1 characters).  Return the length, 0 when there is nothing to say. */
int lkl_fd_acct_line(char *buf, unsigned long n);      /* kfds bridge=live/opened relay=... */
int lkl_net_io_line(char *buf, unsigned long n);       /* net q=... (net_sock.c) */
int lkl_bridge_line(char *buf, unsigned long n);       /* bridge conns=... (bridge.c) */
int lkl_win_line(char *buf, unsigned long n);          /* win slots=... (window.c) */
int lkl_kq_line(char *buf, unsigned long n);           /* kq ops=... (target/ps5/ps5_s6_lines.c over ps5_ad_shmkq counters) */
/* Print all of the above through lkl_printf as "ps5: stats: <body>"; the 15 s stats line calls this. */
void lkl_s6_stats_lines(void);   /* target/ps5/ps5_s6_lines.c */

#endif
