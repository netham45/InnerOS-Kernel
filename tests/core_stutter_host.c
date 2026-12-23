/* core/entry/stutter.c driven with synthetic waits, samples and late frames (tests/core_stutter_host.py).  "bench" prints what the two hot inputs cost. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "stutter.h"

int
host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

static struct lkl_st st;
static char out_text[1 << 16];

static void
line(void *ctx, const char *text)
{
    (void)ctx;
    if (strlen(text) >= 199)
        printf("LONG %s\n", text);
    strcat(out_text, text);
    strcat(out_text, "\n");
}

static int
module(void *ctx, lkl_u32 tid, lkl_u64 rip, char *name, unsigned len, lkl_u64 *offset)
{
    (void)ctx;
    (void)tid;
    snprintf(name, len, "game.exe");
    *offset = rip - 0x400000;
    return 0;
}

static const struct lkl_st_out out = { line, module, 0 };

#define MS 1000000ull
#define ATTRS(nr) ((lkl_u64)(nr) << 49)

static void
wait_note(lkl_u64 now, lkl_u32 tid, const char *comm, lkl_u32 waker, const char *wcomm, unsigned nr, lkl_u64 obj, lkl_u64 block, lkl_u64 run)
{
    struct lkl_stutter_note n;

    memset(&n, 0, sizeof(n));
    n.tid = tid;
    n.waker = waker;
    snprintf(n.comm, sizeof(n.comm), "%s", comm);
    snprintf(n.wcomm, sizeof(n.wcomm), "%s", wcomm);
    n.attrs = ATTRS(nr);
    n.object = obj;
    n.block_ns = block;
    n.run_ns = run;
    lkl_st_note_wait(&st, now, &n);
}

static void
sample(lkl_u64 t, lkl_u32 tid, lkl_u32 tgid, unsigned state, unsigned cls, lkl_u64 obj, lkl_u64 rip)
{
    struct lkl_st_sample s;

    memset(&s, 0, sizeof(s));
    s.t_ns = t;
    s.tid = tid;
    s.tgid = tgid;
    s.state = (lkl_u8)state;
    s.cls = (lkl_u8)cls;
    s.obj = obj;
    s.rip = rip;
    lkl_st_note_sample(&st, &s);
}

#define HAS(s) do { if (!strstr(out_text, s)) { printf("missing: %s\n--\n%s", s, out_text); return 1; } } while (0)

static int
run(void)
{
    lkl_u64 base = 1000 * MS, t;
    unsigned i;

    lkl_st_reset(&st);
    lkl_st_note_name(&st, 10, "render");
    lkl_st_note_name(&st, 11, "main");
    lkl_st_note_name(&st, 12, "job 1");
    lkl_st_tick(&st, base, &out);
    /* A frame of 60 ms that ends at base+100ms.  render (10) waits 40 ms on futex 0x1000 for job (12), and then 5 ms more to get a CPU; main (11) spins in user mode while job is queued. */
    wait_note(base + 90 * MS, 10, "render", 12, "job 1", 202, (0x80ull << 48) | 0x1000, 40 * MS, 5 * MS);
    for (i = 0; i < 100; i++)                              /* short edge, outside every frame */
        wait_note(base + 20 * MS, 11, "main", 10, "render", 16, 0x7, MS / 5, 0);
    for (t = base + 45 * MS; t <= base + 100 * MS; t += 5 * MS) {
        sample(t, 12, 5, LKL_ST_QUEUED, LKL_ST_SYS, 0, 0x401111);
        sample(t, 11, 5, LKL_ST_USER, LKL_ST_SYS, 0, 0x402222);
        sample(t, 10, 5, LKL_ST_BLOCKED, LKL_ST_FUTEX, 0x1000, 0);
    }
    lkl_st_note_late(&st, base + 100 * MS, 60 * MS);
    lkl_st_tick(&st, base + 101 * MS, &out);
    if (out_text[0])
        return printf("printed before the window ended\n"), 1;
    lkl_st_tick(&st, base + LKL_ST_WINDOW_NS, &out);
    HAS("stutter win");
    HAS("late-by");
    HAS("futex=1000<-job_1:12");
    HAS("stutter late-th render:10");
    HAS("stutter worst render:10");
    HAS("stutter late-th main:11 user_ms=60 user_sib_queued_ms=60");
    HAS("stutter pc main:11 rip=402222 game.exe+2222 ms=60 queued_ms=0 sib_queued_ms=60");
    HAS("stutter edge render:10");

    /* The ring holds LKL_ST_WAITS; older unread records are counted as lost, and the next window starts empty. */
    out_text[0] = 0;
    base += LKL_ST_WINDOW_NS;
    for (i = 0; i < LKL_ST_WAITS + 100; i++)
        wait_note(base + 1, 10, "render", 0, "", 202, 0x2000, MS, 0);
    lkl_st_tick(&st, base + 2, &out);
    lkl_st_tick(&st, base + LKL_ST_WINDOW_NS, &out);
    HAS("lost=100");
    HAS("<-irq:0");
    if (strstr(out_text, "late-th") || strstr(out_text, "job_1"))
        return printf("the last window's rows were printed again\n%s", out_text), 1;
    puts("ok");
    return 0;
}

static double
now_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + t.tv_nsec;
}

static void
drop(void *ctx, const char *text)
{
    (void)ctx;
    (void)text;
}

static int
bench(void)
{
    static const struct lkl_st_out quiet = { drop, 0, 0 };
    const unsigned n = 2000000;
    double a, b, c, d;
    unsigned i;
    lkl_u64 t = 1;

    lkl_st_reset(&st);
    a = now_ns();
    for (i = 0; i < n; i++)
        wait_note(t += 1000, 10 + i % 64, "render", 12, "job", 202, 0x1000 + i % 100 * 8, MS, 1000);
    b = now_ns();
    for (i = 0; i < n; i++)
        sample(i / 64 * 5 * MS, 10 + i % 64, 5, i % 3, LKL_ST_FUTEX, 0x1000, 0x400000 + i % 1000);
    c = now_ns();
    printf("note_wait %.1f ns, note_sample %.1f ns\n", (b - a) / n, (c - b) / n);
    /* A full late frame: 100 ms of 64 threads' samples and a full drain of waits. */
    lkl_st_tick(&st, t, &quiet);
    d = 0;
    for (i = 0; i < 200; i++) {
        unsigned k;

        for (k = 0; k < 500; k++)                          /* 10000 waits/s over a 50 ms tick */
            wait_note(t += 1000, 10 + k % 64, "render", 12, "job", 202, 0x1000 + k % 100 * 8, MS, 1000);
        lkl_st_note_late(&st, i / 64 * 5 * MS, 100 * MS);
        a = now_ns();
        lkl_st_tick(&st, t, &quiet);
        d += now_ns() - a;
    }
    printf("tick with 500 waits and a late frame over %u samples: %.0f us\n", LKL_ST_SAMPLES, d / 200 / 1000);
    printf("static bytes %zu\n", sizeof(st));
    return 0;
}

int
main(int argc, char **argv)
{
    return argc > 1 && !strcmp(argv[1], "bench") ? bench() : run();
}
