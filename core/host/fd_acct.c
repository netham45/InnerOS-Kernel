/*
 * fd_acct.c - KF1 core ledger lines and the S6 periodic line set (NT1 net, BR1 bridge, KQ1 kqueue, KF1 fds).  The counters themselves are in fd_acct.h
 * (weak data), bumped at each install and close site:
 *   bridge  bridge.c: connection sockets, endpoint directory fds, rights received from the server (until classified)
 *   relay   bridge.c: relay socketpair ends and adopted pipe ends
 *   win     window.c: export, object create and grow installs; bridge.c counts their closes
 *   gpu     bridge.c: GPU blob exports handed to the server (dev_gpu.c's own fds are not counted: GP1 owner)
 *   sock    net_sock.c guest sockets (create, accept, READABLE pre-accept), net_icmp.inc proxy socket
 *   snd     dev_snd.c: directory fd and its kqueue
 *   kq, part: no site yet (gpu kqueues are in dev_gpu.c, partition files in dev_blk_file.c)
 *
 * lkl_fd_acct_line: kfds <owner>=<live>/<opened> ...   (live = opened - closed)
 * Producers are `int x_line(char *buf, unsigned long n)`: body only (no prefix, no newline), at most n-1 characters.  The other S6 producers are
 * lkl_net_io_line (net_sock.c), lkl_bridge_line (bridge.c), lkl_win_line (window.c) and lkl_kq_line (target/ps5/ps5_s6_lines.c); the core trail (entry/trail.c) prints all of them.
 */
#include "fd_acct.h"

extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) __attribute__((visibility("hidden")));

#define LU(x) ((unsigned long long)(x))
#define LL(x) ((long long)(x))

int
lkl_fd_acct_line(char *buf, unsigned long n)
{
    static const char *const names[LKL_FA_N] = { "bridge", "relay", "win", "sock", "gpu", "snd", "kq", "part" };
    unsigned long o = 0;
    unsigned i;
    int r;

    if (n == 0)
        return 0;
    r = host_snprintf(buf, n, "kfds");
    if (r < 0)
        return 0;
    o = (unsigned long)r < n ? (unsigned long)r : n - 1;
    for (i = 0; i < LKL_FA_N && o + 1 < n; i++) {
        lkl_u64 op = __atomic_load_n(&lkl_fd_acct[i][0], __ATOMIC_RELAXED);
        lkl_u64 cl = __atomic_load_n(&lkl_fd_acct[i][1], __ATOMIC_RELAXED);

        r = host_snprintf(buf + o, n - o, " %s=%lld/%llu", names[i], LL(op - cl), LU(op));     /* live/opened */
        if (r < 0)
            break;
        o += (unsigned long)r < n - o ? (unsigned long)r : n - o - 1;
    }
    return (int)o;
}
