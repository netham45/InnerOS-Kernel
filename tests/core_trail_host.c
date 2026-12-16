/*
 * Host test of the core trail (core/entry/trail.c): the one-second carrier, line length and field set, stats overdue, decimation of the producer lines, the alarm that starts the
 * H0 self-dump, its line cap, thinning, tags, rate limits and per-class limit.  Every other subsystem is a mock.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/entry/trail.c"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct lkl_keep lkl_keep;

#define MAXLINES 4096
static char lines[MAXLINES][256];
static int nlines, too_long;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[1024];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    if (l > 199)                                    /* lkl_printf's buffer is 200 bytes: 199 characters, the newline included */
        too_long++;
    if (nlines < MAXLINES) {
        strncpy(lines[nlines], rec, 255);
        lines[nlines][255] = 0;
        nlines++;
    }
    return (int)l;
}
int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int r;

    va_start(ap, fmt);
    r = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return r;
}

/* mocks */
static struct lkl_host_log_counts mlc = { 1500000000ull, 40000, 9000000000ull, 35000, 3, 8000000000ull, 123456789ull };
void lkl_host_log_counts(struct lkl_host_log_counts *o) { *o = mlc; }
void lkl_host_stats(struct lkl_host_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->nkthread = 61; o->ncallout = 7; o->nparked = 0; o->nwaiters = 40; o->nobject = 3000; o->ntask_stack = 120; o->ram_wired_bytes = 6ull << 30;
}
void lkl_host_timer_counts(lkl_u64 *s, lkl_u64 *c, lkl_u64 *r) { *s = 9000000; *c = 8999999; *r = 8999990; }
lkl_u64 lkl_host_irq_pending(void) { return 12345; }
int lkl_host_thread_runstate(void *td) { (void)td; return 4; }
static lkl_u64 due;
lkl_u64 host_stats_due_ns(void) { return due; }
int lkl_host_life_line(char *b, unsigned long n) { return snprintf(b, n, "host thr=61/70000/0 stk=120/900 tmr=3/3/0 sem=900/99999 mtx=300/9999 tls=0/0 mem=1800/9999999 thr_retry=0"); }
void lkl_proc_stats_get(struct lkl_proc_stats *o) { memset(o, 0, sizeof(*o)); o->live = 3; o->endpoints_created = 20000; o->reaped = 19997; o->fork1_retries = 4; }
static lkl_u64 lease_held;
int lkl_cpu_lease_peek_cpu(int cpu, struct k_peek *p)
{
    memset(p, 0, sizeof(*p));
    p->owner = cpu == 0 ? 0xfffff80012345678ull : 0;
    p->held_ms = cpu == 0 ? lease_held : 0;
    p->sleepers = 2; p->cur_pid = 77;
    return 0;
}
static int vq_calls;
void dev_virtio_vq_watch(int s) { if (s) vq_calls++; }
int lkl_net_io_line(char *b, unsigned long n) { return snprintf(b, n, "net q=0 oldest_ms=0"); }
int lkl_bridge_line(char *b, unsigned long n) { return snprintf(b, n, "bridge conns=1/64"); }
int lkl_win_line(char *b, unsigned long n) { return snprintf(b, n, "win slots=3/64"); }
int lkl_kq_line(char *b, unsigned long n) { return snprintf(b, n, "kq ops=1"); }
int lkl_fd_acct_line(char *b, unsigned long n) { return snprintf(b, n, "kfds bridge=1/1"); }
int lkl_dev_gpu_line(char *b, unsigned long n) { return snprintf(b, n, "gpu live ctx=1"); }

static void reset_out(void) { nlines = 0; too_long = 0; }
static int count_prefix(const char *p)
{
    int i, n = 0;

    for (i = 0; i < nlines; i++)
        if (strstr(lines[i], p) == lines[i])
            n++;
    return n;
}
static int find(const char *sub)
{
    int i;

    for (i = 0; i < nlines; i++)
        if (strstr(lines[i], sub))
            return i;
    return -1;
}

static struct lkl_host_wd_stats wd;
static lkl_u64 now;
static void tick(void) { lkl_trail_tick(now, &wd); }
static void advance_sec(void)
{
    int i;

    for (i = 0; i < 4; i++) {
        now += 250000000ull;
        tick();
    }
}

int main(void)
{
    int i, a_lines;

    lkl_trail_reset();
    lkl_keep.state = LKL_STATE_RUNNING;
    now = 5000000000ull;
    wd.scans = 100000; wd.events = 12;

    /* the first tick prints a sample at once; a, b, c (lease), and the first producer line */
    tick();
    CHECK(count_prefix("ps5: trail a: seq=1 ") == 1);
    CHECK(count_prefix("ps5: trail b: kth=61 ") == 1);
    CHECK(count_prefix("ps5: trail c: lease n=1 0=") == 1);
    CHECK(count_prefix("ps5: trail proc live=3 ") == 1);      /* seq 1 selects producer 1 (proc) of the 15 s cycle */
    reset_out();
    now += 250000000ull;
    tick();
    CHECK(nlines == 0);                                         /* within the second: nothing */

    /* a healthy minute: 4 lines a second plus one producer in 15, nothing longer than 199 characters, all key=value */
    reset_out();
    lkl_trail_reset();
    now = 5000000000ull;
    due = now + 15000000000ull;
    for (i = 0; i < 60; i++) {
        advance_sec();
        if (now > due)
            due = now + 15000000000ull;                         /* the guest's tick keeps the 15 s line coming */
    }
    CHECK(too_long == 0);
    a_lines = count_prefix("ps5: trail a: ");
    CHECK(a_lines >= 59 && a_lines <= 61);
    CHECK(count_prefix("ps5: trail b: ") == a_lines);
    CHECK(count_prefix("ps5: trail host ") == 4 && count_prefix("ps5: trail proc ") == 4 && count_prefix("ps5: trail net ") == 4);
    CHECK(count_prefix("ps5: trail bridge ") == 4 && count_prefix("ps5: trail win ") == 4 && count_prefix("ps5: trail kq ") == 4);
    CHECK(count_prefix("ps5: trail kfds ") == 4 && count_prefix("ps5: trail gpu ") == 4);
    CHECK(count_prefix("ps5: trail deep=") == 0);
    CHECK(find("ovd_ms=0 ") >= 0 && find("ovd_ms=0 ") == find("ps5: trail a: "));
    for (i = 0; i < nlines; i++)
        if (strstr(lines[i], "ps5: trail a: ")) {
            CHECK(strstr(lines[i], " up_ms=") && strstr(lines[i], " dt_ms=") && strstr(lines[i], " lg=") && strstr(lines[i], " lost=") && strstr(lines[i], " trunc=") && strstr(lines[i], " wd="));
            CHECK(strstr(lines[i], "lg=1500000000/40000/35000/8789062K") != NULL);   /* K2: ring production, writes, printfs, bytes */
            CHECK(strstr(lines[i], "lost=120563K trunc=3") != NULL);
            break;
        }

    /* K1: the guest's tick stops: stats_due is not renewed and ovd_ms grows with the thread's clock */
    reset_out();
    due = now;                                                  /* the line was due now and never comes */
    for (i = 0; i < 20; i++)
        advance_sec();
    {
        int k = -1;

        for (i = 0; i < nlines; i++)
            if (strstr(lines[i], "ps5: trail a: "))
                k = i;
        {
            long ov = k >= 0 && strstr(lines[k], "ovd_ms=") ? atol(strstr(lines[k], "ovd_ms=") + 7) : -1;

            CHECK(ov >= 19000 && ov <= 21000);
        }
        CHECK(k >= 0 && strstr(lines[k], "deep=0/0"));
    }
    CHECK(count_prefix("ps5: trail deep=") == 0);               /* 20 s: below the 30 s alarm */

    /* 30 s overdue: the self-dump starts, once; it is paced over ticks, capped, tagged, thinned */
    reset_out();
    for (i = 0; i < 12; i++)
        advance_sec();
    CHECK(too_long == 0);
    CHECK(count_prefix("ps5: trail deep=1 begin reason=1 ") == 1);
    CHECK(count_prefix("ps5: trail deep=1 end lines=") == 1);
    CHECK(count_prefix("ps5: trail deep=2 ") == 0);             /* the 60 s limit: ovd persists but no second dump yet */
    {
        int d = 0, samp = 0, wdl = 0, lease = 0, prod = 0;

        for (i = 0; i < nlines; i++) {
            if (strstr(lines[i], "ps5: trail deep=1 ") != lines[i])
                continue;
            d++;
            if (strstr(lines[i], "deep=1 a: seq=") || strstr(lines[i], "deep=1 b: kth="))
                samp++;
            if (strstr(lines[i], "deep=1 wd "))
                wdl++;
            if (strstr(lines[i], "deep=1 lease cpu="))
                lease++;
            if (strstr(lines[i], "deep=1 host ") || strstr(lines[i], "deep=1 proc ") || strstr(lines[i], "deep=1 win ") || strstr(lines[i], "deep=1 kfds ") ||
                strstr(lines[i], "deep=1 gpu ") || strstr(lines[i], "deep=1 bridge ") || strstr(lines[i], "deep=1 kq "))
                prod++;
        }
        CHECK(d <= 120 && d >= 30);
        CHECK(samp == 30);                                       /* 15 thinned samples, a and b */
        CHECK(wdl == 2 && lease == 1 && prod == 7);
        CHECK(vq_calls == 1);
        CHECK(count_prefix("ps5: trail deep=1 net ") == 0);      /* the net line keeps a delta state: only the periodic carrier calls it */
    }
    CHECK((lkl_trail_deep_req >> 32) == 1 && (lkl_trail_deep_req & 0xff) == LKL_TRAIL_R_OVD);
    /* thinning: the samples of the dump are 4 s apart, oldest first */
    {
        int first = -1, second = -1;

        for (i = 0; i < nlines; i++)
            if (strstr(lines[i], "ps5: trail deep=1 a: seq=")) {
                int s = atoi(strstr(lines[i], "seq=") + 4);

                if (first < 0)
                    first = s;
                else if (second < 0)
                    second = s;
            }
        CHECK(first > 0 && second == first + 4);
    }

    /* after 60 s the persisting alarm dumps again (class limit 3), then no more */
    for (int round = 0; round < 6; round++) {
        reset_out();
        for (i = 0; i < 61; i++)
            advance_sec();
        CHECK(too_long == 0);
        if (round < 2)
            CHECK(count_prefix("ps5: trail deep=") > 0 && count_prefix("ps5: trail deep=") <= 120);
        else
            CHECK(count_prefix("ps5: trail deep=") == 0);
    }
    CHECK(T.deep_id == 3);

    /* other alarms: a watchdog loss finding, a lease held 30 s, a 30 s sleeper, an external request each fire their own class */
    lkl_trail_reset();
    due = 0;
    now += 1000000000ull;
    advance_sec();
    wd.sem_owed = 1;                                            /* a new finding */
    reset_out();
    for (i = 0; i < 3; i++)
        advance_sec();
    for (i = 0; i < 3; i++)
        advance_sec();
    CHECK(count_prefix("ps5: trail deep=1 begin reason=2 ") == 1);
    now += 61000000000ull;
    lease_held = 31000;
    reset_out();
    for (i = 0; i < 4; i++)
        advance_sec();
    CHECK(count_prefix("ps5: trail deep=2 begin reason=4 ") == 1);
    lease_held = 0;
    now += 61000000000ull;
    wd.oldest_age_ns = 31000000000ull;
    reset_out();
    for (i = 0; i < 4; i++)
        advance_sec();
    CHECK(count_prefix("ps5: trail deep=3 begin reason=8 ") == 1);
    wd.oldest_age_ns = 0;
    now += 61000000000ull;
    lkl_trail_deep_request();
    reset_out();
    for (i = 0; i < 4; i++)
        advance_sec();
    CHECK(count_prefix("ps5: trail deep=4 begin reason=10 ") == 1);

    /* not RUNNING: no lease line, no kernel peek */
    lkl_trail_reset();
    lkl_keep.state = 0;
    reset_out();
    now += 5000000000ull;
    advance_sec();
    CHECK(count_prefix("ps5: trail a: ") >= 1 && count_prefix("ps5: trail c: ") == 0);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
