/*
 * Host test of the missed-wake counters (core/host/host_mw.c, lkl_mw.h) and of the periodic `ps5: mw` lines (core/target/ps5/ps5_mw_stats.c).  No host layer: the table is pure
 * atomics.  Usage: core_mw_host table | stats  (two modes, one process each: the table is static and the overflow test fills it).  ps5_mw_stats.c is included here so that
 * the line formatter can be fed hand-made counters (15-digit values no hook can reach in a test).
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lkl_mw.h"

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- mocks for ps5_mw_stats.c ------------------------------------------------------------------------------------------------------------------------ */
static char ring[1 << 20];
static int nrec, longest, partial;
static unsigned long long mock_pending, mock_oldest_ns;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[1024];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    nrec++;
    if (l == 0 || rec[l - 1] != '\n')
        partial++;                                       /* a fragment would be a record of its own in the ring */
    else if ((int)l - 1 > longest)
        longest = (int)l - 1;
    if (strlen(ring) + l < sizeof(ring))
        strcat(ring, rec);
    return 0;
}
lkl_u64 lkl_host_irq_pending(void) { return mock_pending; }
lkl_u64 lkl_host_irq_oldest_pending_ns(void) { return mock_oldest_ns; }
static unsigned long long mock_now_ns = 1000000000ull;
lkl_u64 lkl_mw_now(void) { return mock_now_ns; }

#include "../core/target/ps5/ps5_mw_stats.c"

static const struct lkl_mw_stat *find(const struct lkl_mw_stat *s, unsigned n, const char *name)
{
    unsigned i;

    for (i = 0; i < n; i++)
        if (strcmp(s[i].name, name) == 0)
            return &s[i];
    return NULL;
}

/* ---- table semantics --------------------------------------------------------------------------------------------------------------------------------- */
static void test_site_ids(void)
{
    static const char a[] = "t.site.a";
    char copy[16];
    unsigned ia, ib, ia2, ia3, i;
    struct lkl_mw_stat s[LKL_MW_SITES];

    ia = lkl_mw_site(a);
    ib = lkl_mw_site("t.site.b");
    CHECK(ia != ib && ia < LKL_MW_SITES - 1 && ib < LKL_MW_SITES - 1);
    CHECK(lkl_mw_site(a) == ia);                        /* by pointer */
    strcpy(copy, "t.site.a");
    ia2 = lkl_mw_site(copy);                            /* by string content, another pointer */
    CHECK(ia2 == ia);
    ia3 = lkl_mw_site("t.site.a");
    CHECK(ia3 == ia);
    CHECK(lkl_mw_site(NULL) == LKL_MW_SITES - 1);       /* no name: the overflow bucket */
    /* a hook with an id out of range lands in the overflow bucket too, never outside the table */
    lkl_mw_wait_done(LKL_MW_SITES + 5, 1000, 1);
    i = lkl_mw_snapshot(s, LKL_MW_SITES);
    CHECK(find(s, i, "mw.overflow") != NULL && find(s, i, "mw.overflow")->timeouts == 1);
    CHECK(find(s, i, "t.site.a") != NULL && find(s, i, "t.site.b") != NULL);
    CHECK(lkl_mw_snapshot(s, 1) == 1);                  /* max honoured */
    CHECK(lkl_mw_snapshot(s, 0) == 0);
}

static void test_counters(void)
{
    unsigned id = lkl_mw_site("t.counters"), n;
    struct lkl_mw_stat s[LKL_MW_SITES];
    const struct lkl_mw_stat *c;

    lkl_mw_wait_done(id, 100, 0);
    lkl_mw_wait_done(id, 200, 1);
    lkl_mw_wait_done(id, 300, 1);
    lkl_mw_missed(id, 50);
    lkl_mw_missed(id, 70);
    lkl_mw_missed(id, 20);
    lkl_mw_missed_sig(id, 400);
    lkl_mw_missed_sig(id, 900);
    n = lkl_mw_snapshot(s, LKL_MW_SITES);
    c = find(s, n, "t.counters");
    CHECK(c != NULL);
    CHECK(c->waits == 3 && c->timeouts == 2 && c->wait_ns == 600);
    CHECK(c->missed == 3 && c->missed_ns == 140 && c->missed_max_ns == 70);
    CHECK(c->missed_sig == 2 && c->sig_ns == 1300 && c->sig_max_ns == 900);
    /* the latency helper: waits++/wait_ns, late (>= 5 ms) counted as a timeout, lost (>= 100 ms) as missed */
    id = lkl_mw_site("t.latency");
    lkl_mw_latency(id, 1000);                           /* prompt */
    lkl_mw_latency(id, LKL_MW_LATE_NS);                 /* late */
    lkl_mw_latency(id, LKL_MW_LOST_NS);                 /* lost: late too */
    n = lkl_mw_snapshot(s, LKL_MW_SITES);
    c = find(s, n, "t.latency");
    CHECK(c != NULL && c->waits == 3 && c->timeouts == 2 && c->missed == 1 && c->missed_ns == LKL_MW_LOST_NS && c->missed_max_ns == LKL_MW_LOST_NS);
    CHECK(c->wait_ns == 1000 + LKL_MW_LATE_NS + LKL_MW_LOST_NS);
    /* the live view: the first pending stamp is kept until cleared; no clock (0) is ignored */
    id = lkl_mw_site("t.pend");
    lkl_mw_pend_set(id, 0);
    n = lkl_mw_snapshot(s, LKL_MW_SITES);
    c = find(s, n, "t.pend");
    CHECK(c == NULL || c->pending_since_ns == 0);
    lkl_mw_pend_set(id, 1000);
    lkl_mw_pend_set(id, 5000);
    n = lkl_mw_snapshot(s, LKL_MW_SITES);
    c = find(s, n, "t.pend");
    CHECK(c != NULL && c->pending_since_ns == 1000);
    lkl_mw_pend_clear(id);
    n = lkl_mw_snapshot(s, LKL_MW_SITES);
    c = find(s, n, "t.pend");
    CHECK(c != NULL && c->pending_since_ns == 0);
}

/* lkl_mw_found: a timed-out wait with the word unmoved + producer-driven work found = a missed wake with the time that wait slept; a moved word is the ordinary race */
static void test_found(void)
{
    unsigned id = lkl_mw_site("t.found"), n;
    struct lkl_mw_w w = LKL_MW_W(id);
    struct lkl_mw_stat s[LKL_MW_SITES];
    lkl_u32 word = 5;

    lkl_mw_found(&w, &word);                            /* no timed-out wait before: nothing */
    w.to = 1; w.val = 5; w.to_ns = 7000;                /* what lkl_mw_wait_ms* leaves after a timeout */
    lkl_mw_found(&w, &word);                            /* word unmoved: missed, delay 7000 */
    lkl_mw_found(&w, &word);                            /* consumed: not twice */
    w.to = 1; w.val = 5; w.to_ns = 9000;
    word = 6;                                           /* the producer's bump arrived: not a missed wake */
    lkl_mw_found(&w, &word);
    n = lkl_mw_snapshot(s, LKL_MW_SITES);
    CHECK(find(s, n, "t.found") != NULL && find(s, n, "t.found")->missed == 1 && find(s, n, "t.found")->missed_ns == 7000);
}

/* concurrent increments: exact totals, and a reader that never sees an implied counter ahead of the one it needs */
#define NTHREADS 6
#define ITERS 200000
static unsigned conc_id;
static volatile int stop_reader;
static unsigned long long reader_bad, reader_snaps;

static void *writer(void *arg)
{
    long k = (long)arg;
    int i;

    for (i = 0; i < ITERS; i++) {
        int to = (i + k) % 3 == 0;

        lkl_mw_wait_done(conc_id, 10, to);
        if (to && (i % 2) == 0)
            lkl_mw_missed(conc_id, 5 + (lkl_u64)(i % 6));       /* at most the 10 ns of its wait */
        if (to && (i % 6) == 0)
            lkl_mw_missed_sig(conc_id, 3 + (lkl_u64)(i % 5));
    }
    return NULL;
}

static void *reader(void *arg)
{
    struct lkl_mw_stat s[LKL_MW_SITES];

    (void)arg;
    while (!__atomic_load_n(&stop_reader, __ATOMIC_ACQUIRE)) {
        unsigned n = lkl_mw_snapshot(s, LKL_MW_SITES), i;

        for (i = 0; i < n; i++) {
            if (s[i].name == NULL || strcmp(s[i].name, "t.concurrent") != 0)
                continue;                           /* the other sites hold hand-made values */
            if (s[i].waits < s[i].timeouts || s[i].timeouts < s[i].missed || s[i].timeouts < s[i].missed_sig || s[i].missed_ns < s[i].missed_max_ns || s[i].sig_ns < s[i].sig_max_ns ||
                s[i].wait_ns < s[i].missed_ns)
                reader_bad++;
        }
        reader_snaps++;
    }
    return NULL;
}

static void test_concurrent(void)
{
    pthread_t t[NTHREADS], r;
    long k;
    struct lkl_mw_stat s[LKL_MW_SITES];
    unsigned n;
    unsigned long long to = 0, miss = 0, sig = 0, i;
    const struct lkl_mw_stat *c;

    conc_id = lkl_mw_site("t.concurrent");
    pthread_create(&r, NULL, reader, NULL);
    for (k = 0; k < NTHREADS; k++)
        pthread_create(&t[k], NULL, writer, (void *)k);
    for (k = 0; k < NTHREADS; k++)
        pthread_join(t[k], NULL);
    __atomic_store_n(&stop_reader, 1, __ATOMIC_RELEASE);
    pthread_join(r, NULL);
    for (k = 0; k < NTHREADS; k++)
        for (i = 0; i < ITERS; i++) {
            int tt = (int)((i + (unsigned long long)k) % 3 == 0);

            to += (unsigned long long)tt;
            miss += (unsigned long long)(tt && (i % 2) == 0);
            sig += (unsigned long long)(tt && (i % 6) == 0);
        }
    n = lkl_mw_snapshot(s, LKL_MW_SITES);
    c = find(s, n, "t.concurrent");
    CHECK(c != NULL);
    CHECK(c->waits == (unsigned long long)NTHREADS * ITERS && c->wait_ns == 10ull * NTHREADS * ITERS);
    CHECK(c->timeouts == to && c->missed == miss && c->missed_sig == sig);
    CHECK(reader_snaps > 0 && reader_bad == 0);
    printf("concurrent: %llu snapshots, %llu inconsistent\n", reader_snaps, reader_bad);
}

static const char *const reg_names[8] = { "t.reg.0", "t.reg.1", "t.reg.2", "t.reg.3", "t.reg.4", "t.reg.5", "t.reg.6", "t.reg.7" };
struct reg_arg { unsigned k; unsigned ids[8]; };

static void *registrar(void *arg)
{
    struct reg_arg *a = arg;
    unsigned i;

    for (i = 0; i < 8; i++) {
        unsigned j = (i + a->k) % 8;                    /* every thread starts at another name: they race for the same free slots */

        a->ids[j] = lkl_mw_site(reg_names[j]);
    }
    return NULL;
}

/* many threads registering the same names race for the slots: one id per name for everybody, no name twice */
static void test_concurrent_register(void)
{
    pthread_t t[NTHREADS];
    struct reg_arg args[NTHREADS];
    unsigned i, j, want[8];

    for (i = 0; i < NTHREADS; i++) {
        args[i].k = i;
        pthread_create(&t[i], NULL, registrar, &args[i]);
    }
    for (i = 0; i < NTHREADS; i++)
        pthread_join(t[i], NULL);
    for (j = 0; j < 8; j++)
        want[j] = lkl_mw_site(reg_names[j]);
    for (j = 0; j < 8; j++)
        for (i = j + 1; i < 8; i++)
            CHECK(want[j] != want[i]);
    for (i = 0; i < NTHREADS; i++)
        for (j = 0; j < 8; j++)
            CHECK(args[i].ids[j] == want[j]);
}

static void test_overflow(void)
{
    char names[100][16];
    unsigned i, id, last = LKL_MW_SITES - 1, over = 0, first_over = 0;
    struct lkl_mw_stat s[LKL_MW_SITES];
    unsigned n;

    for (i = 0; i < 100; i++) {
        snprintf(names[i], sizeof(names[i]), "t.ov.%u", i);
        id = lkl_mw_site(names[i]);
        CHECK(id < LKL_MW_SITES);
        if (id == last) {
            if (!over)
                first_over = i;
            over++;
        } else {
            CHECK(over == 0);                           /* the bucket is only used once the table is full */
            CHECK(lkl_mw_site(names[i]) == id);
        }
    }
    CHECK(over > 0);
    CHECK(lkl_mw_site(names[first_over]) == last);      /* an overflowed name stays in the bucket */
    lkl_mw_wait_done(last, 500, 1);
    lkl_mw_missed(last, 9);
    n = lkl_mw_snapshot(s, LKL_MW_SITES);
    CHECK(n == LKL_MW_SITES);                           /* all slots + the overflow bucket */
    CHECK(strcmp(s[n - 1].name, "mw.overflow") == 0 && s[n - 1].timeouts >= 1 && s[n - 1].missed >= 1);
}

/* ---- the periodic lines -------------------------------------------------------------------------------------------------------------------------------- */
static void reset_ring(void) { ring[0] = 0; nrec = longest = partial = 0; }

static int count_lines(const char *pre)
{
    int n = 0;
    const char *p = ring;

    while ((p = strstr(p, pre)) != NULL) {
        n++;
        p += strlen(pre);
    }
    return n;
}

static void test_stats_lines(void)
{
    unsigned a = lkl_mw_site("quiet.site"), b = lkl_mw_site("busy.site"), c = lkl_mw_site("sig.site"), d = lkl_mw_site("a_site_with_a_very_long_name_that_is_cut");
    unsigned e = lkl_mw_site("name with space");

    lkl_mw_wait_done(a, 1000, 0);                           /* never timed out: not printed */
    lkl_mw_wait_done(b, 3000000, 1);
    lkl_mw_missed(b, 3000000);
    lkl_mw_missed_sig(c, 8000000);                          /* signal without a timeout: printed, with its delay line */
    lkl_mw_wait_done(c, 8000000, 0);
    lkl_mw_wait_done(d, 1, 1);
    lkl_mw_wait_done(e, 1, 1);
    reset_ring();
    mock_pending = 0;
    ps5_mw_stats_line();
    CHECK(strstr(ring, "ps5: mw busy.site w=1 to=1 miss=1 ms=3/3 wait_ms=3 sig=0\n") != NULL);
    CHECK(strstr(ring, "ps5: mw quiet.site") == NULL);
    CHECK(strstr(ring, "ps5: mw sig.site w=1 to=0 miss=0 ms=0/0 wait_ms=8 sig=1\n") != NULL);
    CHECK(strstr(ring, "ps5: mw sigdelay sig.site ms=8/8\n") != NULL);
    CHECK(strstr(ring, "ps5: mw a_site_with_a_very_long_ w=1") != NULL);    /* cut at 24 characters */
    CHECK(strstr(ring, "ps5: mw name_with_space w=1") != NULL);            /* a space would break the fields */
    CHECK(strstr(ring, "irq pending") == NULL);
    CHECK(count_lines("ps5: mw total sites=") == 1);
    CHECK(partial == 0);
    /* a pending host irq adds its line */
    reset_ring();
    mock_pending = 0x5;
    mock_oldest_ns = 1234000000ull;
    ps5_mw_stats_line();
    CHECK(strstr(ring, "ps5: mw irq pending=0x5 oldest_ms=1234\n") != NULL);
    mock_pending = 0;
    /* a latency site with an event waiting for >= 100 ms shows its age (the stall while it lasts); a younger one does not */
    {
        unsigned p = lkl_mw_site("t.pending.site");

        reset_ring();
        lkl_mw_pend_set(p, mock_now_ns - 50000000ull);
        ps5_mw_stats_line();
        CHECK(strstr(ring, "ps5: mw pend") == NULL);
        reset_ring();
        lkl_mw_pend_clear(p);
        lkl_mw_pend_set(p, mock_now_ns - 250000000ull);
        ps5_mw_stats_line();
        CHECK(strstr(ring, "ps5: mw pend t.pending.site age_ms=250\n") != NULL);
        lkl_mw_pend_clear(p);
    }
}

/* 15-digit counters and the longest name: every line stays short enough for lkl_printf's 200 byte buffer */
static void test_line_length(void)
{
    struct lkl_mw_stat s;
    const lkl_u64 big = 999999999999999ull;                 /* 15 digits */

    s.waits = s.timeouts = s.missed = big;
    s.wait_ns = s.missed_ns = s.missed_max_ns = s.sig_ns = s.sig_max_ns = 0xffffffffffffffffull;       /* ns -> ms is 14 digits at most */
    s.missed_sig = big;
    s.name = "012345678901234567890123456789012345678901";  /* 42 characters */
    reset_ring();
    site_line(&s);
    CHECK(nrec == 2 && partial == 0);
    CHECK(longest < 199 && longest > 150);
    CHECK(strstr(ring, "ps5: mw 012345678901234567890123 w=999999999999999 ") != NULL);        /* cut at 24 */
    printf("longest line: %d characters\n", longest);
}

/* more than 40 candidate sites: the 40 with the most missed wakes, largest first; the summary counts all */
static void test_cap_and_order(void)
{
    char names[50][16];
    unsigned i;

    for (i = 0; i < 50; i++) {
        unsigned id;
        unsigned k;

        snprintf(names[i], sizeof(names[i]), "c.%02u", i);
        id = lkl_mw_site(names[i]);
        lkl_mw_wait_done(id, 1000, 1);
        for (k = 0; k < i; k++)
            lkl_mw_missed(id, 1000);                        /* c.NN missed NN times */
    }
    reset_ring();
    mock_pending = 0;
    ps5_mw_stats_line();
    CHECK(count_lines("ps5: mw ") - count_lines("ps5: mw total") - count_lines("ps5: mw sigdelay") - count_lines("ps5: mw irq pending") == 40);
    CHECK(partial == 0 && longest < 199);
    {   /* the 40 most urgent of the 50 (c.49 .. c.10), largest first; the least urgent are gone */
        const char *p49 = strstr(ring, "ps5: mw c.49 "), *p48 = strstr(ring, "ps5: mw c.48 "), *p10 = strstr(ring, "ps5: mw c.10 ");

        CHECK(p49 != NULL && p48 != NULL && p49 < p48);
        CHECK(p10 != NULL);
        CHECK(strstr(ring, "ps5: mw c.00 ") == NULL);
        CHECK(strstr(ring, "ps5: mw c.09 ") == NULL);
    }
    /* the summary counts every site, printed or not */
    {
        unsigned long long sum = 0;
        struct lkl_mw_stat s[LKL_MW_SITES];
        unsigned n = lkl_mw_snapshot(s, LKL_MW_SITES);
        char want[64];

        for (i = 0; i < n; i++)
            sum += s[i].missed;
        snprintf(want, sizeof(want), "miss=%llu ", sum);
        CHECK(strstr(strstr(ring, "ps5: mw total"), want) != NULL);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2 || (strcmp(argv[1], "table") != 0 && strcmp(argv[1], "stats") != 0)) {
        printf("usage: core_mw_host table|stats\n");
        return 2;
    }
    if (strcmp(argv[1], "table") == 0) {
        test_site_ids();
        test_counters();
        test_found();
        test_concurrent();
        test_concurrent_register();
        test_overflow();
    } else {
        test_stats_lines();
        test_line_length();
        test_cap_and_order();
    }
    printf("%s: %d checks, %d failures\n", argv[1], checks, failures);
    return failures != 0;
}
