/*
 * ps5_trail.c - the PS5 part of the core trail (core/entry/trail.c): the body of `ps5: trail t:` once a second.  Counters only: no lock, no Linux call (the same sources as the 15 s `ps5: stats` line, which stops
 * with the guest's tick); the one kernel read is ps5_ptpool_refresh, a lock-free walk of Sony's page-table pool free list that feeds the pool gauges.
 *
 *   pt=<last_free>/<min_free>/<reserve_exhausted>               domain-0 page-table pool: free pages at the last walk, the lowest any walk saw, reserve -EAGAINs
 *   res=<pages>/<last_free>/<min_free>/<room_refused>           the private reserve, last_free as of its last walk (absent: zeros)
 *   mm=<attached>/<live>/<shortage>/<naps>/<err>                user-memory projector: maps attached, live, map shortages, backoff naps, errors
 *   inval=<calls>/<pages>/<max_cyc>                             all-CPU invalidations issued by the own-PT layer: calls, translations rewritten, longest one in TSC cycles
 *   kmap=<unmap_calls>/<max_cyc>                                kernel-alias unmaps with a synchronous shootdown
 *   pgo=<violations>/<dropped>                                  page-ownership ledger (core/mm/pgown.h): double-handout violations seen, and ones the 128-slot ring could not hold; this carrier also prints the pending `ps5: pgown VIOLATION` lines
 * The vm free / reserve / threshold counters of Sony's allocator (ps5_stage.c dump_vm_counters) are read from kernel memory at fixed offsets; they are not repeated here.
 */
#include "ps5_ptpool.h"
#include "ps5_mm_adapt.h"
#include "ps5_kmap.h"
#include "pgown.h"
#include "lkl_mm.h"
#include "trail.h"

extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) __attribute__((visibility("hidden")));
extern void lkl_mm_stats(struct lkl_mm_stats *out) __attribute__((weak));       /* absent in the staged bring-up image (no projector linked) */

#define LU(x) ((unsigned long long)(x))

int
lkl_target_trail_line(char *buf, unsigned long n)
{
    static struct ps5_ptpool_stats p;                   /* one thread calls this (the watchdog): static keeps the wakewd stack small */
    static struct ps5_ptres_stats rs;
    static struct lkl_mm_stats ms;
    static struct ps5_mm_stats is;
    static struct ps5_kmap_stats ks;
    unsigned long long calls = 0;
    struct lkl_pgown_stats po;
    unsigned k;
    int r;

    if (n == 0)
        return 0;
    ps5_ptpool_refresh();                               /* the pool gauges (pt=, the stats line, gg= vitals) are as fresh as this once-a-second carrier */
    lkl_pgown_flush();                                  /* the page-ownership ledger's pending violations (core/mm/pgown.h): at most a few `ps5: pgown VIOLATION` lines, here because the mm paths that record them must not print */
    lkl_pgown_stats_get(&po);
    ps5_ptpool_stats_get(&p);
    if (ps5_ptres_active())
        ps5_ptres_stats_get(&rs);
    else
        rs.pages = rs.last_free = rs.min_free = rs.room_refused = 0;
    if (lkl_mm_stats != 0)
        lkl_mm_stats(&ms);
    ps5_mm_stats(&is);
    for (k = 0; k < PS5_INVAL_KINDS; k++)
        calls += is.inval_kind[k];
    ps5_kmap_stats_get(&ks);
    r = host_snprintf(buf, n, "pt=%u/%u/%u res=%u/%u/%u/%u mm=%llu/%llu/%llu/%llu/%llu inval=%llu/%llu/%llu kmap=%llu/%llu pgo=%llu/%llu",
                      p.last_free, p.min_free, p.reserve_exhausted, rs.pages, rs.last_free, rs.min_free, rs.room_refused,
                      LU(ms.attached), LU(ms.vmproj_live), LU(ms.map_shortage), LU(ms.map_backoff_naps), LU(ms.errors),
                      calls, LU(is.inval_pages), LU(is.inval_max_cycles), LU(ks.unmap_calls), LU(ks.unmap_max_cycles), LU(po.violations), LU(po.dropped));
    return r < 0 ? 0 : (int)((unsigned long)r < n ? (unsigned long)r : n - 1);
}
