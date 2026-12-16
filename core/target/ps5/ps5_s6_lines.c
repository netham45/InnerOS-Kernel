/*
 * ps5_s6_lines.c - KQ1 line.  The S6 periodic lines (net, bridge, win, kq, kfds) are printed by the core trail (core/entry/trail.c) on the watchdog thread, so they keep coming in a
 * freeze; this file only produces the kq body.
 * kq line: kq ops=create/add_r/add_w/del_r/del_w/wait/wake events=<harvested> empty=<waits that returned nothing> wait_ms=total/max err=intr/badf/inval/noent/fault/io/other
 */
#include "fd_acct.h"
#include "lkl_host.h"
#include "lkl_kimports.h"
#include "ps5_ad_shmkq.h"

extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) __attribute__((visibility("hidden")));
#define LU(x) ((unsigned long long)(x))
#define LINE_MAX 199u
#define TSC_KHZ 1599000ull                              /* PS5 TSC: cycles / 1599000 = ms (ps5_ft_stats.c) */

int
lkl_kq_line(char *buf, unsigned long n)
{
    struct ps5_kq_stats s;
    int r;

    if (n == 0)
        return 0;
    ps5_ad_shmkq_kq_stats(&s);
    if (s.ops[LKL_KQ_WAIT] == 0 && s.ops[LKL_KQ_CREATE] == 0)
        return 0;                                       /* no kqueue was ever used */
    r = host_snprintf(buf, n,
        "kq ops=%llu/%llu/%llu/%llu/%llu/%llu/%llu events=%llu empty=%llu wait_ms=%llu/%llu err=%llu/%llu/%llu/%llu/%llu/%llu/%llu",
        LU(s.ops[1]), LU(s.ops[2]), LU(s.ops[6]), LU(s.ops[3]), LU(s.ops[7]), LU(s.ops[4]), LU(s.ops[5]),
        LU(s.events), LU(s.wait_empty), LU(s.wait_cycles / TSC_KHZ), LU(s.wait_max_cycles / TSC_KHZ),
        LU(s.errs[PS5_KQ_ERR_INTR]), LU(s.errs[PS5_KQ_ERR_BADF]), LU(s.errs[PS5_KQ_ERR_INVAL]), LU(s.errs[PS5_KQ_ERR_NOENT]),
        LU(s.errs[PS5_KQ_ERR_FAULT]), LU(s.errs[PS5_KQ_ERR_IO]), LU(s.errs[PS5_KQ_ERR_OTHER]));
    return r < 0 ? 0 : (int)((unsigned long)r < n ? (unsigned long)r : n - 1);
}
