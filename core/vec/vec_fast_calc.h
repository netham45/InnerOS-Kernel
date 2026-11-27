/*
 * vec_fast_calc.h - the Linux generic vDSO time algorithm (lib/vdso/gettimeofday.c, Linux 6.12) over the vvar data the kernel
 * publishes, for the raw syscall fast path (vec_fast.c).  Pure code: no imports, no allocation, no waiting; the only machine
 * access is one ordered TSC read, hookable for the host tests.
 *
 * This is a line-for-line port of do_hres/do_coarse/do_hres_timens/do_coarse_timens/__cvdso_{clock_gettime,gettimeofday,time,
 * clock_getres}_common plus LKL's __arch_get_hw_counter (kernel/arch/lkl/include/asm/vdso/gettimeofday.h).  The deliberate
 * differences, each a refusal (-1 = "take the normal syscall path"), never a different answer:
 *   - one attempt: an odd sequence (outside TIMENS) or a sequence that changed while reading refuses instead of spinning;
 *   - a nanosecond overflow that would need more than FAST_DIV_MAX_ITER subtractions refuses (the vDSO would loop for it);
 *   - the vDSO's own syscall fallbacks (clock_gettime_fallback, ...) become the refusal.
 * tests/core_vec_fast_host.c compares every function with the real generic source built against the same data.
 */
#ifndef LKL_VEC_FAST_CALC_H
#define LKL_VEC_FAST_CALC_H

#include "lkl_vdso_abi.h"

#define FAST_NSEC_PER_SEC     1000000000ull
#define FAST_DIV_MAX_ITER     4096ull
#define FAST_HRES_MASK        ((1u << LKL_CLOCK_REALTIME) | (1u << LKL_CLOCK_MONOTONIC) | (1u << LKL_CLOCK_BOOTTIME) | (1u << LKL_CLOCK_TAI))
#define FAST_COARSE_MASK      ((1u << LKL_CLOCK_REALTIME_COARSE) | (1u << LKL_CLOCK_MONOTONIC_COARSE))
#define FAST_RAW_MASK         (1u << LKL_CLOCK_MONOTONIC_RAW)

struct fast_ts {
    lkl_s64 sec;
    lkl_s64 nsec;
};

#ifdef LKL_FAST_TEST
extern lkl_u64 (*fast_test_tsc)(void);
static inline lkl_u64 fast_rdtsc(void) { return fast_test_tsc(); }
#else
/* The vDSO's own ordered read (lkl_vdso_rdtsc). */
static inline lkl_u64 fast_rdtsc(void)
{
    lkl_u32 lo, hi;

    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((lkl_u64)hi << 32) | lo;
}
#endif

#define FAST_LOAD32(p)  __atomic_load_n((p), __ATOMIC_RELAXED)
#define FAST_LOAD64(p)  __atomic_load_n((p), __ATOMIC_RELAXED)
#define FAST_RMB()      __atomic_thread_fence(__ATOMIC_ACQUIRE)

/* __arch_get_hw_counter: the calibrated TSC line in nanoseconds; ~0 = unusable (also what vdso_cycles_ok() rejects). */
static inline lkl_u64 fast_hw_counter(lkl_s32 clock_mode, const struct lkl_vdso_data *vd)
{
    lkl_u64 now, base, delta, low;
    unsigned __int128 p;
    lkl_u32 mult = FAST_LOAD32(&vd->tsc_mult), shift = FAST_LOAD32(&vd->tsc_shift);

    if (clock_mode != LKL_VDSO_CLOCKMODE_LKL_TSC)
        return ~0ull;
    now = fast_rdtsc();
    base = FAST_LOAD64(&vd->tsc_base);
    delta = now < base ? 0 : now - base;
    p = (unsigned __int128)delta * mult;
    low = (lkl_u64)p;
    if (!shift)
        return FAST_LOAD64(&vd->ns_base) + low;
    return FAST_LOAD64(&vd->ns_base) + (lkl_u64)(p >> shift);
}

/* The LKL vDSO clamps a lagging host CPU's counter to cycle_last. */
static inline lkl_u64 fast_calc_ns(const struct lkl_vdso_data *vd, lkl_u64 cycles, lkl_u64 base)
{
    lkl_u64 last = FAST_LOAD64(&vd->cycle_last);
    lkl_u64 delta;

    if (cycles < last)
        return base >> FAST_LOAD32(&vd->shift);
    delta = (cycles - last) & FAST_LOAD64(&vd->mask);
    return ((delta * FAST_LOAD32(&vd->mult)) + base) >> FAST_LOAD32(&vd->shift);
}

/* ts = sec + ns, ns normalized with __iter_div_u64_rem; refuses when that would loop absurdly. */
static inline int fast_norm(lkl_u64 sec, lkl_u64 ns, struct fast_ts *ts)
{
    lkl_u64 q = 0;

    if (ns / FAST_NSEC_PER_SEC > FAST_DIV_MAX_ITER)
        return -1;
    while (ns >= FAST_NSEC_PER_SEC) {
        __asm__("" : "+rm"(ns));            /* as __iter_div_u64_rem: no modulo optimisation */
        ns -= FAST_NSEC_PER_SEC;
        q++;
    }
    ts->sec = (lkl_s64)(sec + q);
    ts->nsec = (lkl_s64)ns;
    return 0;
}

/* do_hres_timens: `vd` selected by the caller is the TIMENS record (offsets); the data comes from the canonical page. */
static inline int fast_do_hres_timens(const struct lkl_vdso_data *vdns, lkl_s32 clk, const struct lkl_vdso_data *real,
                                      struct fast_ts *ts)
{
    const struct lkl_vdso_timestamp *offs = &vdns->basetime[clk];
    const struct lkl_vdso_data *vd = &real[clk == LKL_CLOCK_MONOTONIC_RAW ? LKL_VDSO_CS_RAW : LKL_VDSO_CS_HRES_COARSE];
    const struct lkl_vdso_timestamp *vdso_ts = &vd->basetime[clk];
    lkl_u64 cycles, ns;
    lkl_u32 seq;
    lkl_s64 sec;

    seq = FAST_LOAD32(&vd->seq);
    if (seq & 1)
        return -1;                              /* vdso_read_begin would spin */
    FAST_RMB();
    if (vd->clock_mode != LKL_VDSO_CLOCKMODE_LKL_TSC)          /* vdso_clocksource_ok */
        return -1;
    cycles = fast_hw_counter(vd->clock_mode, vd);
    if (cycles == ~0ull)
        return -1;
    ns = fast_calc_ns(vd, cycles, vdso_ts->nsec);
    sec = (lkl_s64)vdso_ts->sec;
    FAST_RMB();
    if (FAST_LOAD32(&vd->seq) != seq)
        return -1;                              /* vdso_read_retry would loop */
    sec += (lkl_s64)offs->sec;
    ns += offs->nsec;
    return fast_norm((lkl_u64)sec, ns, ts);
}

static inline int fast_do_hres(const struct lkl_vdso_data *vd, lkl_s32 clk, const struct lkl_vdso_data *real, struct fast_ts *ts)
{
    const struct lkl_vdso_timestamp *vdso_ts = &vd->basetime[clk];
    lkl_u64 cycles, sec, ns;
    lkl_u32 seq;

    seq = FAST_LOAD32(&vd->seq);
    if (seq & 1) {
        if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)
            return fast_do_hres_timens(vd, clk, real, ts);
        return -1;                              /* a writer is active: the vDSO spins, we do not */
    }
    FAST_RMB();
    if (vd->clock_mode != LKL_VDSO_CLOCKMODE_LKL_TSC)
        return -1;
    cycles = fast_hw_counter(vd->clock_mode, vd);
    if (cycles == ~0ull)
        return -1;
    ns = fast_calc_ns(vd, cycles, vdso_ts->nsec);
    sec = vdso_ts->sec;
    FAST_RMB();
    if (FAST_LOAD32(&vd->seq) != seq)
        return -1;
    return fast_norm(sec, ns, ts);
}

static inline int fast_do_coarse_timens(const struct lkl_vdso_data *vdns, lkl_s32 clk, const struct lkl_vdso_data *real,
                                        struct fast_ts *ts)
{
    const struct lkl_vdso_data *vd = real;      /* record CS_HRES_COARSE of the canonical page */
    const struct lkl_vdso_timestamp *vdso_ts = &vd->basetime[clk];
    const struct lkl_vdso_timestamp *offs = &vdns->basetime[clk];
    lkl_u64 nsec;
    lkl_s64 sec;
    lkl_u32 seq;

    seq = FAST_LOAD32(&vd->seq);
    if (seq & 1)
        return -1;
    FAST_RMB();
    sec = (lkl_s64)vdso_ts->sec;
    nsec = vdso_ts->nsec;
    FAST_RMB();
    if (FAST_LOAD32(&vd->seq) != seq)
        return -1;
    sec += (lkl_s64)offs->sec;
    nsec += offs->nsec;
    return fast_norm((lkl_u64)sec, nsec, ts);
}

static inline int fast_do_coarse(const struct lkl_vdso_data *vd, lkl_s32 clk, const struct lkl_vdso_data *real, struct fast_ts *ts)
{
    const struct lkl_vdso_timestamp *vdso_ts = &vd->basetime[clk];
    lkl_u32 seq;
    lkl_u64 sec, nsec;

    seq = FAST_LOAD32(&vd->seq);
    if (seq & 1) {
        if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)
            return fast_do_coarse_timens(vd, clk, real, ts);
        return -1;
    }
    FAST_RMB();
    sec = vdso_ts->sec;
    nsec = vdso_ts->nsec;
    FAST_RMB();
    if (FAST_LOAD32(&vd->seq) != seq)
        return -1;
    ts->sec = (lkl_s64)sec;
    ts->nsec = (lkl_s64)nsec;
    return 0;
}

/* __cvdso_clock_gettime_common over the two-record array `vd` (page 0 of the task's vvar), `real` = canonical page. */
static inline int fast_clock_gettime(const struct lkl_vdso_data *vd, const struct lkl_vdso_data *real, lkl_s32 clock,
                                     struct fast_ts *ts)
{
    lkl_u32 msk;

    if ((lkl_u32)clock >= LKL_VDSO_MAX_CLOCKS)
        return -1;
    msk = 1u << clock;
    if (msk & FAST_HRES_MASK)
        return fast_do_hres(&vd[LKL_VDSO_CS_HRES_COARSE], clock, real, ts);
    if (msk & FAST_COARSE_MASK)
        return fast_do_coarse(&vd[LKL_VDSO_CS_HRES_COARSE], clock, real, ts);
    if (msk & FAST_RAW_MASK)
        return fast_do_hres(&vd[LKL_VDSO_CS_RAW], clock, real, ts);
    return -1;
}

/* __cvdso_gettimeofday_data: the outputs are valid for the parts asked for. */
static inline int fast_gettimeofday(const struct lkl_vdso_data *vd, const struct lkl_vdso_data *real, int want_tv, int want_tz,
                                    lkl_s64 *sec, lkl_s64 *usec, lkl_s32 *minw, lkl_s32 *dst)
{
    if (want_tv) {
        struct fast_ts ts;

        if (fast_do_hres(&vd[LKL_VDSO_CS_HRES_COARSE], LKL_CLOCK_REALTIME, real, &ts))
            return -1;
        *sec = ts.sec;
        *usec = (lkl_s64)((lkl_u32)ts.nsec / 1000u);
    }
    if (want_tz) {
        if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)
            vd = real;
        *minw = vd[LKL_VDSO_CS_HRES_COARSE].tz_minuteswest;
        *dst = vd[LKL_VDSO_CS_HRES_COARSE].tz_dsttime;
    }
    return 0;
}

/* __cvdso_time_data: published REALTIME seconds (never refuses on clock mode, as the vDSO). */
static inline lkl_s64 fast_time(const struct lkl_vdso_data *vd, const struct lkl_vdso_data *real)
{
    if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)
        vd = real;
    return (lkl_s64)FAST_LOAD64(&vd[LKL_VDSO_CS_HRES_COARSE].basetime[LKL_CLOCK_REALTIME].sec);
}

/* __cvdso_clock_getres_common: *res_ns, or -1. */
static inline int fast_clock_getres(const struct lkl_vdso_data *vd, const struct lkl_vdso_data *real, lkl_u32 low_res_nsec,
                                    lkl_s32 clock, lkl_u64 *res_ns)
{
    lkl_u32 msk;

    if ((lkl_u32)clock >= LKL_VDSO_MAX_CLOCKS)
        return -1;
    if (vd->clock_mode == LKL_VDSO_CLOCKMODE_TIMENS)
        vd = real;
    msk = 1u << clock;
    if (msk & (FAST_HRES_MASK | FAST_RAW_MASK))
        *res_ns = FAST_LOAD32(&vd[LKL_VDSO_CS_HRES_COARSE].hrtimer_res);
    else if (msk & FAST_COARSE_MASK)
        *res_ns = low_res_nsec;
    else
        return -1;
    return 0;
}

#endif /* LKL_VEC_FAST_CALC_H */
