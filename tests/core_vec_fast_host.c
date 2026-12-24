/*
 * core_vec_fast_host.c - core/vec/vec_fast_calc.h against the real generic vDSO (tests/core_vec_fast_ref.c) at a mocked,
 * deterministic TSC.  Every function, every clock id, plain and TIMENS records, odd/changing sequences, clock modes.
 *
 * The contract being tested: wherever the port answers, the reference answers and the answers are identical; the port may refuse
 * (-1: normal syscall path) only where the vDSO would take its syscall fallback or would spin/retry (odd or changing seq, which the
 * port never waits for) or loop absurdly (nanosecond overflow beyond FAST_DIV_MAX_ITER).  Build: tests/core_vec_fast_host.py.
 */
#define LKL_FAST_TEST 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "vec_fast_calc.h"

lkl_u64 (*fast_test_tsc)(void);

/* the reference (core_vec_fast_ref.c) */
int ref_low_res_nsec(void);
void ref_set_tsc(unsigned long long (*fn)(void));
int ref_clock_gettime(const void *vd, const void *real, int clock, long long *sec, long long *nsec);
int ref_gettimeofday(const void *vd, const void *real, int want_tv, int want_tz, long long *sec, long long *usec, int *minw, int *dst);
long long ref_time(const void *vd, const void *real);
int ref_clock_getres(const void *vd, const void *real, int clock, unsigned long long *ns);
unsigned ref_getcpu_cpu(const void *vd);
unsigned ref_getcpu_node(const void *vd);

static int g_checks, g_fail;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    if (g_fail < 40) fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}
static uint64_t rndr(uint64_t lo, uint64_t hi) { return lo + rnd() % (hi - lo + 1); }

static unsigned long long tsc_now;
static unsigned long long fake_tsc(void) { return tsc_now; }
/* Hook: a writer publishes a new generation while the reader is between its two sequence reads. */
static struct lkl_vdso_data *mutate_page;
static unsigned long long mutating_tsc(void)
{
    if (mutate_page)
        __atomic_add_fetch(&mutate_page->seq, 2, __ATOMIC_SEQ_CST);
    return tsc_now;
}

static struct lkl_vdso_data canon[2], tns[2];

/* One high-resolution record the way LKL's timekeeping publishes it (ns clocksource: mult = 1 << shift, mask all ones). */
static void rand_record(struct lkl_vdso_data *d, int raw)
{
    unsigned shift = (unsigned)rndr(8, 24), i;
    uint64_t now_ns = rndr(1000000000ull, 4000000000000ull);

    memset(d, 0, sizeof(*d));
    d->seq = (uint32_t)(rndr(0, 1u << 20) & ~1u);
    d->clock_mode = LKL_VDSO_CLOCKMODE_LKL_TSC;
    d->cycle_last = now_ns - rndr(0, 3000000);       /* the clocksource counter is never behind cycle_last */
    d->mask = (rnd() & 1) ? ~0ull : ((1ull << rndr(20, 62)) - 1);    /* LKL's ns clocksource masks nothing; other values must still agree */
    d->shift = shift;
    d->mult = 1u << shift;
    for (i = 0; i < LKL_VDSO_BASES; i++) {
        d->basetime[i].sec = rndr(0, 3000000000ull);
        /* hres nsec is left shifted by `shift`; coarse nsec (5, 6) is plain nanoseconds < 1e9 */
        if (i == LKL_CLOCK_REALTIME_COARSE || i == LKL_CLOCK_MONOTONIC_COARSE)
            d->basetime[i].nsec = rndr(0, 999999999ull);
        else
            d->basetime[i].nsec = rndr(0, 999999999ull) << shift;
    }
    (void)raw;
    d->tz_minuteswest = (int)rndr(0, 1440) - 720;
    d->tz_dsttime = (int)rndr(0, 2);
    d->hrtimer_res = (uint32_t)rndr(1, 100000);
    d->tsc_shift = 24;
    d->tsc_mult = (uint32_t)rndr(3000000, 20000000);       /* 0.84 .. 5.6 GHz */
    d->tsc_base = rndr(1ull << 20, 1ull << 50);
    d->ns_base = now_ns;
    d->cpu = 0;
    d->node = 0;
}

static void rand_canon(void)
{
    rand_record(&canon[0], 0);
    rand_record(&canon[1], 1);
    canon[1].tsc_base = canon[0].tsc_base;
    canon[1].ns_base = canon[0].ns_base;
    canon[1].tsc_mult = canon[0].tsc_mult;
    canon[1].cycle_last = canon[0].cycle_last;
    tsc_now = canon[0].tsc_base + rndr(0, 40000000ull);   /* up to ~10-50 ms of cycles */
}

/* A time namespace page: TIMENS records, offsets in basetime[] (signed seconds, nanoseconds < 1e9). */
static void rand_timens(void)
{
    unsigned r, i;

    memset(tns, 0, sizeof(tns));
    for (r = 0; r < 2; r++) {
        tns[r].seq = 1;
        tns[r].clock_mode = LKL_VDSO_CLOCKMODE_TIMENS;
        for (i = 0; i < LKL_VDSO_BASES; i++) {
            if (i == LKL_CLOCK_MONOTONIC || i == LKL_CLOCK_BOOTTIME || i == LKL_CLOCK_MONOTONIC_RAW || i == LKL_CLOCK_MONOTONIC_COARSE) {
                tns[r].basetime[i].sec = (uint64_t)((int64_t)rndr(0, 2000000) - 1000000);
                tns[r].basetime[i].nsec = rndr(0, 999999999ull);
            }
        }
        tns[r].tz_minuteswest = 0;
    }
}

static int clock_ids[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 31, 32, 100, -1, -2, -5, -32, -31, -28, -27, -26, 0x7fffffff, (int)0x80000000, (int)0x80000001, (int)0x80000005 };

/* the same arithmetic as the port, used only to classify a refusal as the nanosecond-overflow class */
static int would_overflow(const struct lkl_vdso_data *d, int clk, int timens_off_nsec)
{
    unsigned __int128 p;
    uint64_t counter, delta, ns;

    if (clk == LKL_CLOCK_REALTIME_COARSE || clk == LKL_CLOCK_MONOTONIC_COARSE)
        return 0;
    p = (unsigned __int128)(tsc_now - d->tsc_base) * d->tsc_mult;
    counter = d->ns_base + (uint64_t)(p >> d->tsc_shift);
    delta = (counter - d->cycle_last) & d->mask;
    ns = ((delta * d->mult) + d->basetime[clk].nsec) >> d->shift;
    return (ns + (uint64_t)timens_off_nsec) / FAST_NSEC_PER_SEC > FAST_DIV_MAX_ITER;
}

/* Compare all five calls for one (vd, real) pair.  `ref_safe` = the reference terminates on this data (no odd sequence outside
 * TIMENS); when it does not, only the port's refusal behaviour is asserted by the caller. */
static void compare_all(const struct lkl_vdso_data *vd, const struct lkl_vdso_data *real, int timens)
{
    unsigned i;
    long long rs, rn, ru;
    int rminw, rdst;
    unsigned long long rres;

    for (i = 0; i < sizeof(clock_ids) / sizeof(clock_ids[0]); i++) {
        int clk = clock_ids[i];
        struct fast_ts ts;
        int rr = ref_clock_gettime(vd, real, clk, &rs, &rn);
        int pr = fast_clock_gettime(vd, real, clk, &ts);

        if (pr == 0) {
            CHECK(rr == 0);
            CHECK(rr != 0 || (ts.sec == rs && ts.nsec == rn));
        } else {
            /* refusal only where the vDSO would fall back (rr == 1) or the overflow class */
            const struct lkl_vdso_data *src = (clk == LKL_CLOCK_MONOTONIC_RAW) ? &real[LKL_VDSO_CS_RAW] : &real[LKL_VDSO_CS_HRES_COARSE];
            int off = timens ? (int)vd[clk == LKL_CLOCK_MONOTONIC_RAW ? 1 : 0].basetime[(unsigned)clk < 16 ? clk : 0].nsec : 0;

            CHECK(rr == 1 || (rr == 0 && (unsigned)clk < 16 && would_overflow(src, clk, off)));
        }
    }
    for (i = 0; i < 4; i++) {
        int want_tv = i & 1, want_tz = (i >> 1) & 1;
        long long ps = -1, pu = -1;
        int pminw = 77, pdst = 77;
        int pr = fast_gettimeofday(vd, real, want_tv, want_tz, &ps, &pu, &pminw, &pdst);
        int rr = ref_gettimeofday(vd, real, want_tv, want_tz, &rs, &ru, &rminw, &rdst);

        if (pr == 0) {
            CHECK(rr == 0);
            if (rr == 0) {
                if (want_tv)
                    CHECK(ps == rs && pu == ru);
                if (want_tz)
                    CHECK(pminw == rminw && pdst == rdst);
            }
        } else {
            CHECK(rr == 1 || want_tv);
        }
    }
    CHECK(fast_time(vd, real) == ref_time(vd, real));
    for (i = 0; i < sizeof(clock_ids) / sizeof(clock_ids[0]); i++) {
        unsigned long long pres = 0;
        int pr = fast_clock_getres(vd, real, (lkl_u32)ref_low_res_nsec(), clock_ids[i], &pres);
        int rr = ref_clock_getres(vd, real, clock_ids[i], &rres);

        CHECK((pr == 0) == (rr == 0));
        if (pr == 0 && rr == 0)
            CHECK(pres == rres);
    }
    CHECK(vd[0].cpu == ref_getcpu_cpu(vd) && vd[0].node == ref_getcpu_node(vd));
}

static void test_plain(void)
{
    int n;

    for (n = 0; n < 20000; n++) {
        rand_canon();
        compare_all(canon, canon, 0);
    }
}

static void test_timens(void)
{
    int n;

    for (n = 0; n < 20000; n++) {
        rand_canon();
        rand_timens();
        compare_all(tns, canon, 1);
    }
}

/* clock mode NONE (before TSC calibration): hres clocks refuse (the vDSO falls back), coarse clocks and time() still serve */
static void test_mode_none(void)
{
    int n;

    for (n = 0; n < 2000; n++) {
        struct fast_ts ts;
        int c;

        rand_canon();
        canon[0].clock_mode = canon[1].clock_mode = LKL_VDSO_CLOCKMODE_NONE;
        compare_all(canon, canon, 0);
        for (c = 0; c < 12; c++) {
            int hres = c == 0 || c == 1 || c == 4 || c == 7 || c == 11;
            int pr = fast_clock_gettime(canon, canon, c, &ts);

            if (hres)
                CHECK(pr != 0);
            if (c == 5 || c == 6)
                CHECK(pr == 0);
        }
    }
}

/* odd sequence outside TIMENS: the vDSO spins for a bounded time and takes the system call, whatever the writer does; the port refuses at once (never waits).  getres/time/getcpu do not read seq. */
static void test_odd_seq(void)
{
    int n;

    for (n = 0; n < 2000; n++) {
        struct fast_ts ts;
        long long s, u;
        int mw, d, c;

        rand_canon();
        canon[0].seq |= 1;
        canon[1].seq |= 1;
        for (c = 0; c < 12; c++) {
            if (c == 2 || c == 3 || (c >= 8 && c <= 10))
                continue;
            CHECK(fast_clock_gettime(canon, canon, c, &ts) != 0);
            CHECK(ref_clock_gettime(canon, canon, c, &s, &u) == 1);
        }
        CHECK(fast_gettimeofday(canon, canon, 1, 0, &s, &u, &mw, &d) != 0);
        CHECK(ref_gettimeofday(canon, canon, 1, 0, &s, &u, &mw, &d) == 1);
        CHECK(fast_gettimeofday(canon, canon, 0, 1, &s, &u, &mw, &d) == 0);     /* tz only: no sequence read */
        {
            unsigned long long res;

            CHECK(fast_clock_getres(canon, canon, 10000000u, 1, &res) == 0);
        }
        CHECK(fast_time(canon, canon) == (lkl_s64)canon[0].basetime[0].sec);
    }
    /* a TIMENS page whose canonical page has a writer active */
    rand_canon();
    rand_timens();
    canon[0].seq |= 1;
    canon[1].seq |= 1;
    {
        struct fast_ts ts;
        long long s, u;

        CHECK(fast_clock_gettime(tns, canon, 1, &ts) != 0);
        CHECK(fast_clock_gettime(tns, canon, 6, &ts) != 0);
        CHECK(fast_clock_gettime(tns, canon, 4, &ts) != 0);
        CHECK(fast_clock_gettime(tns, canon, 0, &ts) != 0);
        CHECK(ref_clock_gettime(tns, canon, 1, &s, &u) == 1);
        CHECK(ref_clock_gettime(tns, canon, 6, &s, &u) == 1);
    }
}

/* the sequence changes between the two reads (a timekeeping update lands in the middle): refuse, never return a torn value */
static void test_seq_changes(void)
{
    int n, c;

    fast_test_tsc = mutating_tsc;
    for (n = 0; n < 2000; n++) {
        struct fast_ts ts;

        rand_canon();
        mutate_page = &canon[0];
        for (c = 0; c < 12; c++)
            if (c == 0 || c == 1 || c == 7 || c == 11)
                CHECK(fast_clock_gettime(canon, canon, c, &ts) != 0);
        mutate_page = &canon[1];
        CHECK(fast_clock_gettime(canon, canon, 4, &ts) != 0);
        mutate_page = NULL;
        CHECK(fast_clock_gettime(canon, canon, 4, &ts) == 0);
        /* TIMENS: the change is on the canonical record the offsets are added to */
        rand_timens();
        mutate_page = &canon[0];
        CHECK(fast_clock_gettime(tns, canon, 1, &ts) != 0);
        mutate_page = NULL;
    }
    fast_test_tsc = fake_tsc;
}

static void test_overflow(void)
{
    struct fast_ts ts;

    rand_canon();
    /* more than FAST_DIV_MAX_ITER seconds of nanoseconds: the vDSO would loop that long, the port refuses */
    canon[0].basetime[LKL_CLOCK_MONOTONIC].nsec = (FAST_DIV_MAX_ITER + 10) * FAST_NSEC_PER_SEC << canon[0].shift;
    CHECK(fast_clock_gettime(canon, canon, LKL_CLOCK_MONOTONIC, &ts) != 0);
    canon[0].basetime[LKL_CLOCK_MONOTONIC].nsec = (FAST_DIV_MAX_ITER - 1) * FAST_NSEC_PER_SEC << canon[0].shift;
    canon[0].cycle_last = canon[0].ns_base;          /* delta ~ 0: ns ~ basetime */
    tsc_now = canon[0].tsc_base;
    CHECK(fast_clock_gettime(canon, canon, LKL_CLOCK_MONOTONIC, &ts) == 0);
    /* coarse */
    canon[0].basetime[LKL_CLOCK_MONOTONIC_COARSE].nsec = (FAST_DIV_MAX_ITER + 10) * FAST_NSEC_PER_SEC;
    /* coarse nsec is not normalized by the vDSO: it is returned as published */
    CHECK(fast_clock_gettime(canon, canon, LKL_CLOCK_MONOTONIC_COARSE, &ts) == 0 && (uint64_t)ts.nsec == canon[0].basetime[LKL_CLOCK_MONOTONIC_COARSE].nsec);
}

/* Host CPU migration can put a TSC-derived clocksource read slightly behind
 * cycle_last. A masked unsigned delta must not turn that into a 2^41 ns jump. */
static void test_backward_clocksource_read(void)
{
    struct fast_ts ts;
    long long sec, nsec;

    rand_canon();
    canon[0].seq = 2;
    canon[0].mask = ~0ull;
    canon[0].mult = 8388245;
    canon[0].shift = 23;
    canon[0].tsc_base = 1105555667334ull;
    canon[0].ns_base = 272795654723ull;
    canon[0].tsc_mult = 4423445;
    canon[0].tsc_shift = 24;
    canon[0].cycle_last = 272795720685ull;
    canon[0].basetime[LKL_CLOCK_MONOTONIC].sec = 169;
    canon[0].basetime[LKL_CLOCK_MONOTONIC].nsec = 0;
    tsc_now = 1105555780156ull;    /* counter 272795684469: 36,216 ns behind cycle_last */
    CHECK(ref_clock_gettime(canon, canon, LKL_CLOCK_MONOTONIC, &sec, &nsec) == 0);
    CHECK(sec == 169 && nsec == 0);
    CHECK(fast_clock_gettime(canon, canon, LKL_CLOCK_MONOTONIC, &ts) == 0);
    CHECK(ts.sec == 169 && ts.nsec == 0);
    tsc_now = canon[0].tsc_base - 20000;   /* host CPU TSC can lag the vvar's TSC base too */
    CHECK(ref_clock_gettime(canon, canon, LKL_CLOCK_MONOTONIC, &sec, &nsec) == 0);
    CHECK(sec == 169 && nsec == 0);
    CHECK(fast_clock_gettime(canon, canon, LKL_CLOCK_MONOTONIC, &ts) == 0);
    CHECK(ts.sec == 169 && ts.nsec == 0);
}

/* clock_settime / adjtime / timezone / TAI / suspend change what Linux publishes, never how it is read: model each as the writer
 * would (new basetime and mult, bumped seq) and require agreement with the reference before and after. */
static void test_writer_updates(void)
{
    int n;

    for (n = 0; n < 5000; n++) {
        struct lkl_vdso_data *h = &canon[0];
        unsigned k;

        rand_canon();
        compare_all(canon, canon, 0);
        for (k = 0; k < 4; k++) {
            h->seq += 1;                                     /* writer active */
            switch (k) {
            case 0:                                          /* clock_settime(REALTIME): realtime steps, monotonic compensated */
                h->basetime[LKL_CLOCK_REALTIME].sec += rndr(1, 100000);
                h->basetime[LKL_CLOCK_TAI].sec = h->basetime[LKL_CLOCK_REALTIME].sec + 37;
                break;
            case 1:                                          /* adjtime / NTP: mono multiplier slews, raw does not */
                h->mult += (uint32_t)rndr(0, 50);
                h->basetime[LKL_CLOCK_MONOTONIC].nsec += rndr(0, 1000) << h->shift;
                break;
            case 2:                                          /* settimeofday timezone */
                h->tz_minuteswest = (int)rndr(0, 800) - 400;
                h->tz_dsttime = 1;
                break;
            case 3:                                          /* suspend injection: boottime moves */
                h->basetime[LKL_CLOCK_BOOTTIME].sec += rndr(1, 10000);
                break;
            }
            {
                struct fast_ts ts;

                CHECK(fast_clock_gettime(canon, canon, LKL_CLOCK_REALTIME, &ts) != 0);   /* mid-update: refuse, never spin */
            }
            h->seq += 1;
            compare_all(canon, canon, 0);
        }
    }
}

int main(void)
{
    fast_test_tsc = fake_tsc;
    ref_set_tsc(fake_tsc);
    _Static_assert(sizeof(struct lkl_vdso_data) == 272, "mirror");
    test_plain();
    test_timens();
    test_mode_none();
    test_odd_seq();
    test_seq_changes();
    test_overflow();
    test_backward_clocksource_read();
    test_writer_updates();
    printf("{\"test\":\"core_vec_fast_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", g_checks, g_fail, g_fail ? 1 : 0);
    return g_fail ? 1 : 0;
}
