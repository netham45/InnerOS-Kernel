/*
 * ps5_ft_stats.c - the periodic `ps5: ft` ring lines: where the time of the core's devices and host threads goes (core/host/lkl_ft.h, docs/PS5_FN_TIMERS.md).
 *
 * ps5_ft_stats_line() prints ONE summary line and, for the (at most) 20 time sites with the most cycles added since the previous call, one line each (value sites follow, see below):
 *
 *   ps5: ft <name> n=<dn> ms=<dcycles/1599000> max_ms=<max/1599000> at=<max_tsc/1599000000>s avg_us=<dcycles/dn/1599> p99_us<=<upper bound of the 99th percentile bucket of this interval>
 *
 * A VALUE site (name starts with '#', lkl_ft_add_value: a queue depth, a byte count ...) prints plain numbers instead:
 *
 *   ps5: ft #<name> n=<dn> avg=<dvalue/dn> max=<max> at=<max_tsc/1599000000>s p99<=<upper bound of the value's 99th percentile bucket>
 *
 * Value sites are not ranked (their "cycles" are values, not time) and not part of the summary totals: every value site with n > 0 in the interval is printed after the ranked time sites.
 *
 * n, ms, avg and p99 are DELTAS over the interval since the previous call (the first call covers the time since boot); max_ms (max) is the site's all-time maximum (a maximum has no delta) and at= the TSC
 * of that longest region in seconds (the same clock as the `tsc=` of the `ps5: lease:` lines divided by 1599000000: correlate a stall with the other lines).  The p99 bound is
 * the upper edge of the histogram bucket (b = significant bits of cycles >> 10) holding the 99th percentile of the interval's regions, capped by the all-time maximum.  Sites with n == 0 in the interval
 * print nothing.  ms and us use the PS5's 1599 MHz TSC.  Every line is ONE lkl_printf shorter than 199 characters (host_log.c formats into a 200 byte buffer).  Counters only: the sampler thread calls
 * this every 15 s; it takes no lease and no lock.
 */
#include <stddef.h>
#include "lkl_ft.h"

extern int lkl_printf(const char *fmt, ...) __attribute__((visibility("hidden")));

#define LU(x) ((unsigned long long)(x))
#define FT_CYC_MS 1599000ull
#define FT_CYC_US 1599ull
#define FT_CYC_S  1599000000ull
#define FT_TOP 28u

struct ft_row {
    const char *name;
    lkl_u64 n, cycles, max, max_tsc, hist[LKL_FT_HIST];
};

static struct lkl_ft_stat ft_cur[LKL_FT_SITES], ft_prev[LKL_FT_SITES];
static unsigned ft_nprev;
static struct ft_row ft_row[LKL_FT_SITES];
static lkl_u32 ft_busy;

static int
ft_is_overflow(const char *name)
{
    static const char want[] = "ft.overflow";
    unsigned i;

    for (i = 0; i < sizeof(want); i++)
        if (name[i] != want[i])
            return 0;
    return 1;
}

static lkl_u64
ft_delta(lkl_u64 now, lkl_u64 before)
{
    return now >= before ? now - before : now;           /* a counter that went backwards (a table reset) restarts from zero */
}

/* Upper bound in cycles of the bucket holding the 99th percentile of the interval's histogram (ceil(0.99 * total)-th region), capped by the all-time maximum.  For a value site the bucket b holds
 * the values of b significant bits, so the caller passes max in value units and gets the bound back as `(1 << b) - 1`, capped by max (value_site != 0). */
static lkl_u64
ft_p99_bound(const lkl_u64 *h, lkl_u64 max, int value_site)
{
    lkl_u64 total = 0, target, run = 0, upper;
    unsigned b;

    for (b = 0; b < LKL_FT_HIST; b++)
        total += h[b];
    if (total == 0)
        return 0;
    target = (total * 99u + 99u) / 100u;
    for (b = 0; b < LKL_FT_HIST - 1u; b++) {
        run += h[b];
        if (run >= target)
            break;
    }
    if (b == LKL_FT_HIST - 1u)
        return max;                                      /* the open-ended top bucket: the maximum is the only bound */
    upper = value_site ? ((lkl_u64)1u << b) - 1u : (lkl_u64)1024u << b;
    return upper < max ? upper : max;
}

static void
ft_print(const struct ft_row *r)
{
    if (r->name[0] == '#')
        lkl_printf("ps5: ft %.31s n=%llu avg=%llu max=%llu at=%llus p99<=%llu\n", r->name, LU(r->n), LU((r->cycles >> LKL_FT_VALUE_SHIFT) / r->n), LU(r->max >> LKL_FT_VALUE_SHIFT),
                   LU(r->max_tsc / FT_CYC_S), LU(ft_p99_bound(r->hist, r->max >> LKL_FT_VALUE_SHIFT, 1)));
    else
        lkl_printf("ps5: ft %.31s n=%llu ms=%llu max_ms=%llu at=%llus avg_us=%llu p99_us<=%llu\n", r->name, LU(r->n), LU(r->cycles / FT_CYC_MS), LU(r->max / FT_CYC_MS),
                   LU(r->max_tsc / FT_CYC_S), LU(r->cycles / r->n / FT_CYC_US), LU((ft_p99_bound(r->hist, r->max, 0) + FT_CYC_US - 1u) / FT_CYC_US));
}

void
ps5_ft_stats_line(void)
{
    unsigned n, i, j, nrow = 0, shown = 0;
    lkl_u64 sum_n = 0, sum_c = 0, over_n = 0;
    unsigned char taken[LKL_FT_SITES];

    if (__atomic_exchange_n(&ft_busy, 1, __ATOMIC_ACQUIRE))
        return;
    n = lkl_ft_snapshot(ft_cur, LKL_FT_SITES);
    for (i = 0; i < n; i++) {
        const struct lkl_ft_stat *c = &ft_cur[i];
        const struct lkl_ft_stat *p = NULL;
        struct ft_row *r = &ft_row[nrow];
        unsigned b;

        for (j = 0; j < ft_nprev; j++)
            if (ft_prev[j].name == c->name) {
                p = &ft_prev[j];
                break;
            }
        r->name = c->name;
        r->n = ft_delta(c->n, p != NULL ? p->n : 0);
        r->cycles = ft_delta(c->cycles, p != NULL ? p->cycles : 0);
        r->max = c->max;
        r->max_tsc = c->max_tsc;
        for (b = 0; b < LKL_FT_HIST; b++)
            r->hist[b] = ft_delta(c->hist[b], p != NULL ? p->hist[b] : 0);
        if (r->n == 0)
            continue;
        if (i == n - 1u && ft_is_overflow(c->name))
            over_n = r->n;                               /* "ft.overflow": regions of sites that did not fit the table (always the last snapshot entry) */
        if (c->name[0] != '#') {                         /* a value site's "cycles" are its values: not part of the time totals */
            sum_n += r->n;
            sum_c += r->cycles;
        }
        nrow++;
    }
    for (i = 0; i < n; i++) {                            /* field by field: a struct assignment of this size may compile to a memcpy call, which the freestanding blob does not have */
        unsigned b;

        ft_prev[i].name = ft_cur[i].name;
        ft_prev[i].n = ft_cur[i].n;
        ft_prev[i].cycles = ft_cur[i].cycles;
        ft_prev[i].max = ft_cur[i].max;
        ft_prev[i].max_tsc = ft_cur[i].max_tsc;
        for (b = 0; b < LKL_FT_HIST; b++)
            ft_prev[i].hist[b] = ft_cur[i].hist[b];
    }
    ft_nprev = n;
    for (i = 0; i < nrow; i++)
        taken[i] = ft_row[i].name[0] == '#';             /* value sites are not ranked by their (value) "cycles": they follow the ranked time sites */
    lkl_printf("ps5: ft summary sites=%u active=%u n=%llu ms=%llu overflow_n=%llu\n", n, nrow, LU(sum_n), LU(sum_c / FT_CYC_MS), LU(over_n));
    while (shown < FT_TOP) {
        unsigned best = nrow;

        for (i = 0; i < nrow; i++)
            if (!taken[i] && (best == nrow || ft_row[i].cycles > ft_row[best].cycles))
                best = i;
        if (best == nrow)
            break;
        taken[best] = 1;
        ft_print(&ft_row[best]);
        shown++;
    }
    for (i = 0; i < nrow; i++)
        if (ft_row[i].name[0] == '#')
            ft_print(&ft_row[i]);
    __atomic_store_n(&ft_busy, 0, __ATOMIC_RELEASE);
}
