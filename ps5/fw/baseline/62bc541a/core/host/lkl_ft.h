/*
 * lkl_ft.h - function-level timers of the core's devices and host threads (docs/PS5_FN_TIMERS.md).
 *
 * A timed region is one work item of a thread (a virtio request, a gpu command, a bridge call, an irq source dispatch, a control op) from the moment it is taken until it is done, or one
 * wait on the host inside it; never an idle wait.  A region costs one rdtsc pair plus relaxed atomic adds into a static table: always on, O(1), lock-free, no allocation, no printing, safe in
 * any thread context (a DEAD unwind simply skips the end of the region it unwinds through).  Freestanding and portable: nothing here selects a target.
 *
 *     lkl_u64 t0 = lkl_ft_tsc();
 *     ... the work ...
 *     LKL_FT_END("blk.read", t0);          // the call site caches its site id; the name MUST be a string literal (or any string that lives as long as the blob)
 *
 * Histogram bucket b of a site counts the regions of b significant bits of (cycles >> 10): b0 < 1k cycles, b1 1k..2k, b2 2k..4k ... b22 2G..4G, b23 >= 4G (about 0.6 us ... 2.5 s on the PS5's
 * 1.6 GHz TSC).  Reader: ps5_ft_stats_line() (core/target/ps5/ps5_ft_stats.c) prints the per-interval deltas.
 */
#ifndef LKL_FT_H
#define LKL_FT_H

#include "lkl_core_abi.h"
#include "lkl_target.h"

#define LKL_FT_SITES 96u                 /* the last id is the shared overflow site (named "ft.overflow" in snapshots) */
#define LKL_FT_HIST 24u
#define LKL_FT_OVERFLOW (LKL_FT_SITES - 1u)

struct lkl_ft_stat {
    lkl_u64 n, cycles, max;
    lkl_u64 max_tsc;                     /* TSC at the end of the longest region (max): correlates a stall with other timestamped lines (tsc / 1599000000 = seconds) */
    lkl_u64 hist[LKL_FT_HIST];
    const char *name;
};

/* Id of the site `name` (registered on first use, idempotent by pointer or string content, lock-free CAS on a static table).  A full table (or a NULL name) yields LKL_FT_OVERFLOW. */
unsigned lkl_ft_site(const char *name);
/* One region of `cycles` TSC cycles: n++, cycles += c, max, histogram.  A site >= LKL_FT_SITES is the overflow site. */
void lkl_ft_add_impl(unsigned site, lkl_u64 cycles);
/* inert unless the FT group is compiled in (LKL_TARGET_PROF_FT, lkl_target.h) */
static inline void lkl_ft_add(unsigned site, lkl_u64 cycles)
{
    if (LKL_TARGET_PROF_FT)
        lkl_ft_add_impl(site, cycles);
}
/* Copy the sites in use (registered ones in id order, then the overflow site when it was hit) into out[0..max); returns the count.  Relaxed reads: a site read while a region is being added
 * may show n one ahead of its histogram, never a torn 64-bit value. */
unsigned lkl_ft_snapshot(struct lkl_ft_stat *out, unsigned max);

/* VALUE sites: a site whose name starts with '#' records a plain count (a queue depth ...) instead of cycles: add it with lkl_ft_add_value().  The value is stored shifted left by 10 so that the
 * histogram bucket b is exactly "value has b significant bits" (b0: 0, b1: 1, b2: 2-3 ...) and ps5_ft_stats_line prints n, avg, max and a p99 bound as plain numbers. */
#define LKL_FT_VALUE_SHIFT 10u
static inline void lkl_ft_add_value(unsigned site, lkl_u64 value)
{
    lkl_ft_add(site, value << LKL_FT_VALUE_SHIFT);
}

static inline lkl_u64 lkl_ft_tsc(void)
{
    return LKL_TARGET_PROF_FT ? __builtin_ia32_rdtsc() : 0;
}

/* The cached lookup of both macros: `cache` is the call site's static, 0 until first use (then id + 1). */
static inline unsigned lkl_ft_cached_id(unsigned *cache, const char *name)
{
    unsigned id = __atomic_load_n(cache, __ATOMIC_RELAXED);

    if (!LKL_TARGET_PROF_FT)
        return LKL_FT_OVERFLOW;                          /* group off: no registration, the (inert) add goes nowhere */
    if (__builtin_expect(id == 0, 0)) {
        id = lkl_ft_site(name) + 1u;
        __atomic_store_n(cache, id, __ATOMIC_RELAXED);
    }
    return id - 1u;
}

static inline void lkl_ft_value_cached(unsigned *cache, const char *name, lkl_u64 value)
{
    lkl_ft_add_value(lkl_ft_cached_id(cache, name), value);
}

static inline void lkl_ft_end_cached(unsigned *cache, const char *name, lkl_u64 t0)
{
    const lkl_u64 t1 = lkl_ft_tsc();

    lkl_ft_add(lkl_ft_cached_id(cache, name), t1 >= t0 ? t1 - t0 : 0);         /* an unsynchronised TSC after a CPU migration would otherwise add a ~2^64 region */
}

/* A '#' value site (see lkl_ft_add_value) with the call site's cached id. */
#define LKL_FT_VALUE(name, value) do { static unsigned lkl_ft_vc_; lkl_ft_value_cached(&lkl_ft_vc_, (name), (value)); } while (0)

/* End the region begun at t0 on the site `name` (a string literal), caching the id in a static of this call site. */
#define LKL_FT_END(name, t0) do { static unsigned lkl_ft_c_; lkl_ft_end_cached(&lkl_ft_c_, (name), (t0)); } while (0)
/* A region whose two stamps were taken by the caller (several regions chained over the same stamps: queue wait, host work, completion): one add of t1 - t0, with the call site's cached id. */
#define LKL_FT_SPAN(name, t0, t1) do { static unsigned lkl_ft_sc_; lkl_ft_add(lkl_ft_cached_id(&lkl_ft_sc_, (name)), (t1) >= (t0) ? (t1) - (t0) : 0); } while (0)
/* The same with the caller's own cache word (a static unsigned [N] indexed by a small kind, for sites chosen at run time from a table of literals). */
#define LKL_FT_END_C(cache, name, t0) lkl_ft_end_cached((cache), (name), (t0))

#endif /* LKL_FT_H */
