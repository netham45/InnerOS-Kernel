/* Host test of the function-level timers (core/host/host_ft.c, lkl_ft.h) and of ps5_ft_stats_line (core/target/ps5/ps5_ft_stats.c).
 *
 * Built twice by tests/core_ft_host.py: with the real host_ft.c (modes sites, hist, conc, overflow: one fresh process per mode, the table is process-global) and with FT_STATS_MOCK, where
 * lkl_ft_snapshot is a scripted mock so the stats lines can be checked with 15-digit values and exact deltas (mode stats). */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include "lkl_ft.h"

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- the printed lines ---- */
static char lines[256][400];
static int nlines, longest, partial;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[1024];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    if (l == 0 || rec[l - 1] != '\n')
        partial++;
    else if ((int)l - 1 > longest)
        longest = (int)l - 1;
    if (nlines < 256) {
        strncpy(lines[nlines], rec, sizeof(lines[0]) - 1);
        nlines++;
    }
    return 0;
}
void ps5_ft_stats_line(void);

#ifdef FT_STATS_MOCK
static struct lkl_ft_stat mock[LKL_FT_SITES];
static unsigned nmock;
unsigned lkl_ft_snapshot(struct lkl_ft_stat *out, unsigned max)
{
    unsigned i;

    for (i = 0; i < nmock && i < max; i++)
        out[i] = mock[i];
    return i < nmock ? i : nmock;
}
unsigned lkl_ft_site(const char *name) { (void)name; return 0; }
void lkl_ft_add_impl(unsigned s, lkl_u64 c) { (void)s; (void)c; }

static char names[64][16];
static void reset_lines(void) { nlines = 0; longest = 0; partial = 0; }
static int find_line(const char *name)
{
    char key[64];
    int i;

    snprintf(key, sizeof(key), "ps5: ft %s ", name);
    for (i = 0; i < nlines; i++)
        if (strncmp(lines[i], key, strlen(key)) == 0)
            return i;
    return -1;
}
static unsigned long long field(int line, const char *key)
{
    const char *p = strstr(lines[line], key);

    return p == NULL ? ~0ull : strtoull(p + strlen(key), NULL, 10);
}

static void test_stats(void)
{
    unsigned i;
    int k;
    unsigned long long big = 999999999999999ull;           /* 15 digits */

    /* 30 sites with 15-digit counters; site i has i+1 times 1e13 cycles, so sites 2..29 are the top 28 (FT_TOP) */
    for (i = 0; i < 30; i++) {
        snprintf(names[i], sizeof(names[i]), "t.site%02u", i);
        memset(&mock[i], 0, sizeof(mock[i]));
        mock[i].name = names[i];
        mock[i].n = big - i;
        mock[i].cycles = (i + 1) * 10000000000000ull;
        mock[i].max = big - 3 * i;
        mock[i].max_tsc = big * 1000ull - i;
        mock[i].hist[23] = big - i;
    }
    nmock = 30;
    reset_lines();
    ps5_ft_stats_line();
    CHECK(nlines == 29);                                   /* one summary + the 28 busiest */
    CHECK(partial == 0 && longest < 199);
    CHECK(strncmp(lines[0], "ps5: ft summary ", 16) == 0);
    CHECK(find_line("t.site29") == 1);                     /* sorted by cycles added, busiest first */
    CHECK(find_line("t.site02") == 28);
    CHECK(find_line("t.site01") == -1);
    k = find_line("t.site29");
    CHECK(field(k, " n=") == big - 29);
    CHECK(field(k, " ms=") == 300000000000000ull / 1599000ull);
    CHECK(field(k, " max_ms=") == (big - 87) / 1599000ull);
    CHECK(field(k, " at=") == (big * 1000ull - 29) / 1599000000ull);
    CHECK(field(k, " avg_us=") == 300000000000000ull / (big - 29) / 1599ull);
    /* all counters in the top bucket: the open-ended bucket is bounded by the all-time max only */
    CHECK(field(k, " p99_us<=") == (((big - 87) + 1598) / 1599ull));

    /* nothing changed: delta 0, no site line */
    reset_lines();
    ps5_ft_stats_line();
    CHECK(nlines == 1 && strncmp(lines[0], "ps5: ft summary ", 16) == 0);
    CHECK(strstr(lines[0], "active=0") != NULL);

    /* a delta of one site: 100 regions of 1.5 ms each ... */
    nmock = 3;
    mock[1].n += 100;
    mock[1].cycles += 100ull * 2398500ull;                  /* 1500 us each */
    mock[1].hist[11] += 99;                                 /* 2398500 >> 10 = 2342: 12 significant bits -> bucket 12; use the exact bucket below */
    mock[1].hist[11] -= 99;
    mock[1].hist[12] += 100;
    mock[1].max = 2500000;
    mock[1].max_tsc = 1599000000ull * 7 + 5;
    reset_lines();
    ps5_ft_stats_line();
    CHECK(nlines == 2);
    k = find_line("t.site01");
    CHECK(k == 1);
    CHECK(field(k, " n=") == 100);
    CHECK(field(k, " ms=") == 239850000ull / 1599000ull);   /* 150 ms */
    CHECK(field(k, " max_ms=") == 1);
    CHECK(field(k, " at=") == 7);
    CHECK(field(k, " avg_us=") == 1500);
    CHECK(field(k, " p99_us<=") == (2500000ull + 1598) / 1599ull);   /* bucket 12 upper bound 4096<<10 = 4194304 capped by max 2500000 */

    /* p99 maths: 99 of 100 in bucket 1 -> bound 2048 cycles = 2 us; 98 of 100 + 2 in bucket 10 -> bucket 10 bound (capped by max) */
    mock[1].n += 100; mock[1].cycles += 100000; mock[1].hist[1] += 99; mock[1].hist[10] += 1; mock[1].max = 3000000;
    reset_lines();
    ps5_ft_stats_line();
    k = find_line("t.site01");
    CHECK(field(k, " p99_us<=") == (2048 + 1598) / 1599ull);
    mock[1].n += 100; mock[1].cycles += 100000; mock[1].hist[1] += 98; mock[1].hist[10] += 2; mock[1].max = 3000000;
    reset_lines();
    ps5_ft_stats_line();
    k = find_line("t.site01");
    CHECK(field(k, " p99_us<=") == (1048576ull + 1598) / 1599ull);
    mock[1].n += 100; mock[1].cycles += 100000; mock[1].hist[10] += 100; mock[1].max = 3000;   /* the max caps the bucket bound */
    reset_lines();
    ps5_ft_stats_line();
    k = find_line("t.site01");
    CHECK(field(k, " p99_us<=") == (3000ull + 1598) / 1599ull);

    /* a value site prints plain numbers: 10 submits at depth 3 (b2), one at depth 40 (b6) */
    snprintf(names[40], sizeof(names[40]), "#t.depth");
    memset(&mock[3], 0, sizeof(mock[3]));
    mock[3].name = names[40];
    nmock = 4;
    reset_lines();
    ps5_ft_stats_line();                                    /* baseline */
    mock[3].n = 11;
    mock[3].cycles = (10ull * 3 + 40) << LKL_FT_VALUE_SHIFT;
    mock[3].max = 40ull << LKL_FT_VALUE_SHIFT;
    mock[3].max_tsc = 1599000000ull * 9;
    mock[3].hist[2] = 10;
    mock[3].hist[6] = 1;
    reset_lines();
    ps5_ft_stats_line();
    k = find_line("#t.depth");
    CHECK(k >= 0);
    CHECK(field(k, " n=") == 11 && field(k, " avg=") == 6 && field(k, " max=") == 40 && field(k, " at=") == 9);
    CHECK(field(k, " p99<=") == 63 || field(k, " p99<=") == 40);   /* 11 regions: the 11th is in bucket 6 -> (1<<6)-1 = 63 capped by max 40 */
    CHECK(field(k, " p99<=") == 40);
    CHECK(strstr(lines[k], "ms=") == NULL);

    /* a counter that went backwards restarts from zero */
    mock[1].n = 5; mock[1].cycles = 1599000; mock[1].hist[3] = 5; mock[1].max = 1599000;
    mock[1].hist[1] = 0; mock[1].hist[10] = 0; mock[1].hist[12] = 0; mock[1].hist[11] = 0;
    reset_lines();
    ps5_ft_stats_line();
    k = find_line("t.site01");
    CHECK(k >= 0 && field(k, " n=") == 5 && field(k, " ms=") == 1);


    /* value sites are not ranked: 30 busy time sites + one value site whose "cycles" are tiny -> summary + 20 ranked + the value line, and the value never enters the totals */
    for (i = 0; i < 30; i++) {
        memset(&mock[i], 0, sizeof(mock[i]));
        snprintf(names[i], sizeof(names[i]), "t.site%02u", i);
        mock[i].name = names[i];
        mock[i].n = 1000;
        mock[i].cycles = (i + 1) * 1599000ull * 10;        /* 10 ms * (i + 1) */
        mock[i].max = 1599000;
        mock[i].hist[11] = 1000;
    }
    snprintf(names[50], sizeof(names[50]), "#t.depth2");
    memset(&mock[30], 0, sizeof(mock[30]));
    mock[30].name = names[50];
    nmock = 31;
    reset_lines();
    ps5_ft_stats_line();                                    /* baseline: the interval since the previous scripted state */
    for (i = 0; i < 30; i++) {
        mock[i].n += 7;
        mock[i].cycles += (i + 1) * 1599000ull;
        mock[i].hist[11] += 7;
    }
    mock[30].n = 5;
    mock[30].cycles = (5ull * 2) << LKL_FT_VALUE_SHIFT;
    mock[30].max = 2ull << LKL_FT_VALUE_SHIFT;
    mock[30].hist[2] = 5;
    reset_lines();
    ps5_ft_stats_line();
    CHECK(nlines == 1 + 28 + 1);
    CHECK(partial == 0 && longest < 199);
    CHECK(find_line("t.site29") == 1 && find_line("t.site02") == 28 && find_line("t.site01") == -1);
    CHECK(strncmp(lines[29], "ps5: ft #t.depth2 n=5 avg=2 max=2 ", 34) == 0);
    CHECK(strstr(lines[0], "active=31") != NULL);
    CHECK(field(0, " n=") == 30 * 7);                       /* the value site's 5 is not a region count */

    /* the overflow site is reported (last snapshot entry) */
    snprintf(names[41], sizeof(names[41]), "ft.overflow");
    memset(&mock[4], 0, sizeof(mock[4]));
    mock[4].name = names[41];
    mock[4].n = 7; mock[4].cycles = 1599000ull * 70; mock[4].max = 1599000; mock[4].hist[11] = 7;
    nmock = 5;
    reset_lines();
    ps5_ft_stats_line();
    CHECK(strstr(lines[0], "overflow_n=7") != NULL);
    CHECK(find_line("ft.overflow") >= 1);
}

int main(void)
{
    test_stats();
    printf("core_ft_host stats: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
#else
/* ---- the real table ---- */
static char *keep[400];

static void test_sites(void)
{
    static char a[] = "t.alpha", b[] = "t.beta";
    char a2[] = "t.alpha";                                 /* same text, other address */
    unsigned ia = lkl_ft_site(a), ib = lkl_ft_site(b);

    CHECK(ia < LKL_FT_OVERFLOW && ib < LKL_FT_OVERFLOW && ia != ib);
    CHECK(lkl_ft_site(a) == ia);                           /* idempotent by pointer */
    CHECK(lkl_ft_site(a2) == ia);                          /* and by string */
    CHECK(lkl_ft_site("t.alpha") == ia);
    CHECK(lkl_ft_site(NULL) == LKL_FT_OVERFLOW);
    CHECK(ib == ia + 1);                                   /* claimed in order */
    {
        static unsigned c1, c2;
        lkl_u64 t0 = lkl_ft_tsc();
        struct lkl_ft_stat s[LKL_FT_SITES];
        unsigned n, i;

        lkl_ft_end_cached(&c1, "t.macro", t0);
        lkl_ft_end_cached(&c1, "t.macro", t0);
        lkl_ft_end_cached(&c2, "t.macro", t0);             /* another cache word, same site */
        LKL_FT_END("t.macro2", t0);
        LKL_FT_VALUE("#t.val", 5);
        n = lkl_ft_snapshot(s, LKL_FT_SITES);
        for (i = 0; i < n; i++)
            if (strcmp(s[i].name, "t.macro") == 0)
                CHECK(s[i].n == 3);
            else if (strcmp(s[i].name, "#t.val") == 0)
                CHECK(s[i].n == 1 && s[i].cycles == (5u << LKL_FT_VALUE_SHIFT) && s[i].hist[3] == 1);
        CHECK(n == 5);                                     /* alpha, beta, t.macro, t.macro2, #t.val (no overflow yet) */
        /* a backwards TSC adds a zero region, never ~2^64 */
        lkl_ft_end_cached(&c1, "t.macro", t0 + 1000000000000ull);
        n = lkl_ft_snapshot(s, LKL_FT_SITES);
        for (i = 0; i < n; i++)
            if (strcmp(s[i].name, "t.macro") == 0)
                CHECK(s[i].n == 4 && s[i].cycles < 1000000000000ull);
    }
}

static unsigned find_site(const char *name, struct lkl_ft_stat *out)
{
    struct lkl_ft_stat s[LKL_FT_SITES];
    unsigned n = lkl_ft_snapshot(s, LKL_FT_SITES), i;

    for (i = 0; i < n; i++)
        if (strcmp(s[i].name, name) == 0) {
            *out = s[i];
            return 1;
        }
    return 0;
}

static void test_hist(void)
{
    static const struct { lkl_u64 c; unsigned b; } t[] = {
        { 0, 0 }, { 1, 0 }, { 1023, 0 }, { 1024, 1 }, { 2047, 1 }, { 2048, 2 }, { 4095, 2 }, { 4096, 3 }, { 1ull << 20, 11 }, { (1ull << 20) - 1, 10 },
        { 1ull << 31, 22 }, { (1ull << 32) - 1, 22 }, { 1ull << 32, 23 }, { 1ull << 40, 23 }, { ~0ull, 23 },
    };
    unsigned id = lkl_ft_site("t.hist"), i, b;
    struct lkl_ft_stat s;
    lkl_u64 want[LKL_FT_HIST] = { 0 }, sum = 0, max = 0;

    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        lkl_ft_add(id, t[i].c);
        want[t[i].b]++;
        sum += t[i].c;                                     /* wraps like the counter */
        if (t[i].c > max)
            max = t[i].c;
    }
    CHECK(find_site("t.hist", &s));
    CHECK(s.n == sizeof(t) / sizeof(t[0]));
    CHECK(s.cycles == sum);
    CHECK(s.max == max);
    CHECK(s.max_tsc != 0);
    for (b = 0; b < LKL_FT_HIST; b++)
        CHECK(s.hist[b] == want[b]);
    /* max_tsc follows the longest region only */
    {
        unsigned id2 = lkl_ft_site("t.maxtsc");
        struct lkl_ft_stat a, c;
        lkl_u64 t0, t1;

        lkl_ft_add(id2, 5000);
        t0 = lkl_ft_tsc();
        CHECK(find_site("t.maxtsc", &a));
        CHECK(a.max == 5000 && a.max_tsc <= t0);
        lkl_ft_add(id2, 100);
        CHECK(find_site("t.maxtsc", &c) && c.max == 5000 && c.max_tsc == a.max_tsc);
        lkl_ft_add(id2, 6000);
        t1 = lkl_ft_tsc();
        CHECK(find_site("t.maxtsc", &c) && c.max == 6000 && c.max_tsc >= t0 && c.max_tsc <= t1);
    }
    /* an out-of-range id is the overflow site */
    lkl_ft_add(LKL_FT_SITES + 7, 123);
    CHECK(find_site("ft.overflow", &s) && s.n == 1 && s.cycles == 123);
}

#define NTHR 8
#define NADD 200000
static unsigned conc_site;
static void *conc_main(void *arg)
{
    unsigned t = (unsigned)(unsigned long)arg, i;

    for (i = 0; i < NADD; i++)
        lkl_ft_add(conc_site, 1 + ((unsigned long long)t << 12) + (i & 1023));     /* distinct per-thread maxima */
    return NULL;
}
static void *conc_reg(void *arg)                            /* all threads register the same names at once */
{
    unsigned i, *out = arg;

    for (i = 0; i < 20; i++) {
        char *n = keep[i];

        out[i] = lkl_ft_site(n);
    }
    return NULL;
}

static void test_conc(void)
{
    pthread_t th[NTHR];
    unsigned ids[NTHR][20], i, j;
    struct lkl_ft_stat s;
    lkl_u64 sum = 0, max = 0;

    for (i = 0; i < 20; i++) {
        keep[i] = malloc(16);
        snprintf(keep[i], 16, "t.race%02u", i);
    }
    for (i = 0; i < NTHR; i++)
        pthread_create(&th[i], NULL, conc_reg, ids[i]);
    for (i = 0; i < NTHR; i++)
        pthread_join(th[i], NULL);
    for (i = 0; i < NTHR; i++)
        for (j = 0; j < 20; j++)
            CHECK(ids[i][j] == ids[0][j]);                  /* every thread got the same id per name */
    for (j = 1; j < 20; j++)
        CHECK(ids[0][j] != ids[0][j - 1]);                  /* and each name its own slot (no duplicate claim) */
    {
        struct lkl_ft_stat all[LKL_FT_SITES];
        unsigned n = lkl_ft_snapshot(all, LKL_FT_SITES), races = 0;

        for (i = 0; i < n; i++)
            if (strncmp(all[i].name, "t.race", 6) == 0)
                races++;
        CHECK(races == 20);
    }
    conc_site = lkl_ft_site("t.conc");
    for (i = 0; i < NTHR; i++)
        pthread_create(&th[i], NULL, conc_main, (void *)(unsigned long)i);
    for (i = 0; i < NTHR; i++)
        pthread_join(th[i], NULL);
    for (i = 0; i < NTHR; i++) {
        unsigned k;

        for (k = 0; k < NADD; k++)
            sum += 1 + ((unsigned long long)i << 12) + (k & 1023);
    }
    max = 1 + ((unsigned long long)(NTHR - 1) << 12) + 1023;
    CHECK(find_site("t.conc", &s));
    CHECK(s.n == (lkl_u64)NTHR * NADD);
    CHECK(s.cycles == sum);
    CHECK(s.max == max);
    {
        lkl_u64 h = 0;
        unsigned b;

        for (b = 0; b < LKL_FT_HIST; b++)
            h += s.hist[b];
        CHECK(h == s.n);
    }
}

static void test_overflow(void)
{
    unsigned i, ids[200], distinct = 0, ovf = 0;
    struct lkl_ft_stat s[LKL_FT_SITES];
    unsigned n;

    for (i = 0; i < 200; i++) {
        keep[i] = malloc(16);
        snprintf(keep[i], 16, "t.ovf%03u", i);
        ids[i] = lkl_ft_site(keep[i]);
    }
    for (i = 0; i < 200; i++) {
        if (ids[i] == LKL_FT_OVERFLOW)
            ovf++;
        else
            distinct++;
    }
    CHECK(distinct == LKL_FT_SITES - 1);                    /* every slot but the overflow one */
    CHECK(ovf == 200 - (LKL_FT_SITES - 1));
    CHECK(ids[0] == 0 && ids[LKL_FT_SITES - 2] == LKL_FT_SITES - 2 && ids[LKL_FT_SITES - 1] == LKL_FT_OVERFLOW);
    CHECK(lkl_ft_site(keep[0]) == 0);                       /* idempotent when full */
    CHECK(lkl_ft_site(keep[199]) == LKL_FT_OVERFLOW);
    n = lkl_ft_snapshot(s, LKL_FT_SITES);
    CHECK(n == LKL_FT_SITES - 1);                           /* the overflow site appears only once hit */
    lkl_ft_add(ids[199], 2048);
    lkl_ft_add(ids[198], 2048);
    n = lkl_ft_snapshot(s, LKL_FT_SITES);
    CHECK(n == LKL_FT_SITES);
    CHECK(strcmp(s[n - 1].name, "ft.overflow") == 0 && s[n - 1].n == 2 && s[n - 1].hist[2] == 2);
    CHECK(lkl_ft_snapshot(s, 5) == 5);                      /* max bounds the copy */
}

int main(int argc, char **argv)
{
    const char *m = argc > 1 ? argv[1] : "";

    if (strcmp(m, "sites") == 0) test_sites();
    else if (strcmp(m, "hist") == 0) test_hist();
    else if (strcmp(m, "conc") == 0) test_conc();
    else if (strcmp(m, "overflow") == 0) test_overflow();
    else { printf("usage: core_ft_host sites|hist|conc|overflow\n"); return 2; }
    printf("core_ft_host %s: %d checks, %d failures\n", m, checks, failures);
    return failures != 0;
}
#endif
