/*
 * wake_first_sim.c - who waits for a CPU, and how long, when woken threads go ahead of computing ones (core/include/lkl_wake_first.h, the code under test)?
 *
 * The PS5's scheduler as docs/PS5_SCHEDULER_RE.md has it: one queue for 13 CPUs, strict priorities, equals never interrupt each other, an interrupted thread goes to the head of its line, a used-up 4 ms turn to
 * the tail.  Threads wake (at 739 if they are of the kind that may and lkl_wake_first() let them when they went to sleep, else at 740), run 8 us as the holder of a token (680), compute at 740 and sleep again; "hogs" compute for ever.
 *
 * Checked in every mix of threads: no thread waits for a CPU longer than one span and one turn, and a hog keeps a fair part of what it had.  In a game's mix of hogs and light threads the light ones run at
 * once, where the old rule (never) makes them wait.  Rules `never` and `always` are the two mutants: the first must fail the wake check, the second the starvation check.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lkl_wake_first.h"

typedef unsigned long long u64;
#define NCPU 13
#define US 1600ull                              /* TSC cycles */
#define SLICE (4000 * US)
#define SWITCH (2 * US)
#define TOKEN (8 * US)
#define NTHREADS 256
#define NEV 4096
#define NLAT (1u << 20)
enum { NEVER, ALWAYS, RULE };
enum { WAKE, HOLD, GUEST, NPRI };               /* the levels 739, 680, 740 */

struct thread {
    u64 run, sleep;                             /* means; sleep 0: a hog */
    int first;                                  /* it sleeps for the disk or an answer */
    u64 before;                                 /* its CPU time when it last woke first, ~0: it did not */
    u64 token, left, slice, cpu, started, queued, woke, longest;
    unsigned ver;
    int pri, oncpu;
    struct thread *next;
};
struct event { u64 at; unsigned n, ver; struct thread *th; };   /* th on a CPU: its burst or turn ends; asleep: it wakes */

static struct thread th[NTHREADS], *cur[NCPU], *head[NPRI], *tail[NPRI];
static struct event ev[NEV];
static unsigned nth, nev, evn;
static struct lkl_wake_line line[NCPU];
static u64 now, rng, *lat;
static unsigned nlat;
static int rule;

static u64 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static u64 around(u64 mean)                     /* exponential, by the sum of halvings */
{
    u64 v = 0, m = mean;

    while (rnd() & 1 && v < 20 * mean)
        v += m;
    return v * 3 / 4 + rnd() % (mean / 2 + 1);
}

static int before(const struct event *a, const struct event *b) { return a->at < b->at || (a->at == b->at && a->n < b->n); }
static void post(u64 at, struct thread *t)
{
    unsigned i = nev++;
    struct event e = { at, evn++, t->ver, t };

    if (nev > NEV)
        abort();
    for (; i && before(&e, &ev[(i - 1) / 2]); i = (i - 1) / 2)
        ev[i] = ev[(i - 1) / 2];
    ev[i] = e;
}
static struct event take(void)
{
    struct event top = ev[0], e = ev[--nev];
    unsigned i = 0, c;

    while ((c = 2 * i + 1) < nev) {
        if (c + 1 < nev && before(&ev[c + 1], &ev[c]))
            c++;
        if (!before(&ev[c], &e))
            break;
        ev[i] = ev[c];
        i = c;
    }
    ev[i] = e;
    return top;
}

static void queue(struct thread *t, int at_head)
{
    const int p = t->pri;

    t->queued = now;
    t->oncpu = -1;
    if (at_head) {
        t->next = head[p];
        head[p] = t;
        if (!tail[p])
            tail[p] = t;
    } else {
        t->next = NULL;
        if (tail[p])
            tail[p]->next = t;
        else
            head[p] = t;
        tail[p] = t;
    }
}
static void run(struct thread *t, int cpu)
{
    u64 d;

    if (now - t->queued > t->longest)
        t->longest = now - t->queued;
    if (t->woke != ~0ull) {
        if (t->first && nlat < NLAT)
            lat[nlat++] = now - t->woke;
        t->woke = ~0ull;
    }
    t->pri = GUEST;
    t->oncpu = cpu;
    t->started = now + SWITCH;
    t->ver++;
    cur[cpu] = t;
    d = t->token + t->left;
    post(t->started + (d < t->slice ? d : t->slice), t);
}
static void used(struct thread *t)
{
    u64 d = now > t->started ? now - t->started : 0, k = d < t->token ? d : t->token;

    t->cpu += d;
    t->token -= k;
    t->left -= d - k;
    t->slice -= d;
}
static int level(const struct thread *t) { return now < t->started + t->token ? HOLD : GUEST; }

static void wake(struct thread *t)
{
    int c, n = 0, pick = -1;

    t->token = TOKEN;
    t->left = t->sleep ? around(t->run) : ~0ull >> 2;
    t->slice = SLICE;
    t->woke = t->queued = now;
    t->before = t->pri == WAKE ? t->cpu : ~0ull;
    for (c = 0; c < NCPU; c++)
        if (!cur[c]) {
            run(t, c);
            return;
        }
    if (t->pri == WAKE)
        for (c = 0; c < NCPU; c++)
            if (level(cur[c]) == GUEST && rnd() % (unsigned)++n == 0)
                pick = c;
    if (pick < 0) {
        queue(t, 0);
        return;
    }
    used(cur[pick]);
    cur[pick]->ver++;
    queue(cur[pick], 1);
    run(t, pick);
}

static void next(int cpu)
{
    int p;

    cur[cpu] = NULL;
    for (p = 0; p < NPRI; p++)
        if (head[p]) {
            struct thread *t = head[p];

            head[p] = t->next;
            if (!head[p])
                tail[p] = NULL;
            run(t, cpu);
            return;
        }
}

static void end(struct thread *t)
{
    const int cpu = t->oncpu;

    used(t);
    t->ver++;
    if (t->token + t->left) {                   /* the turn is over, not the work */
        t->slice = SLICE;
        queue(t, 0);
    } else {
        t->pri = (rule == ALWAYS && t->first) || (rule == RULE && lkl_wake_first(&line[cpu], now, t->before == ~0ull ? 0 : t->cpu - t->before, head[GUEST] != NULL, t->first)) ? WAKE : GUEST;
        t->oncpu = -1;
        post(now + around(t->sleep), t);
    }
    next(cpu);
}

static void add(unsigned n, u64 run_us, u64 sleep_us, int first)
{
    while (n--)
        th[nth++] = (struct thread){ .run = run_us * US, .sleep = sleep_us * US, .pri = GUEST, .oncpu = -1, .woke = ~0ull, .first = first, .before = ~0ull };
}

static int cmp(const void *a, const void *b) { const u64 x = *(const u64 *)a, y = *(const u64 *)b; return x < y ? -1 : x > y; }

struct mix { const char *name; unsigned hogs, n1, run1, sleep1, n2, run2, sleep2; int game; };        /* the n1 may wake first, the n2 not */
struct result { double mean, p90, p99, hog, longest; };

static struct result sim(const struct mix *m, int r, u64 seconds)
{
    const u64 stop = seconds * 1000000 * US;
    struct result res = { 0 };
    unsigned i;
    double least = 1e30;

    memset(cur, 0, sizeof(cur)); memset(head, 0, sizeof(head)); memset(tail, 0, sizeof(tail));
    nth = nev = evn = nlat = 0;
    now = 0;
    memset(line, 0, sizeof(line));
    rng = 0x9e3779b97f4a7c15ull;
    rule = r;
    add(m->hogs, 0, 0, 0);
    add(m->n1, m->run1, m->sleep1, 1);
    add(m->n2, m->run2, m->sleep2, 0);
    for (i = 0; i < nth; i++)
        post(rnd() % (500 * US), &th[i]);
    while (nev && ev[0].at < stop) {
        struct event e = take();

        now = e.at;
        if (e.ver != e.th->ver)
            continue;
        if (e.th->oncpu >= 0)
            end(e.th);
        else
            wake(e.th);
    }
    for (i = 0; i < nth; i++)                   /* who still waits */
        if (head[GUEST] == &th[i] || th[i].next || tail[GUEST] == &th[i] || tail[WAKE] == &th[i])
            if (stop - th[i].queued > th[i].longest)
                th[i].longest = stop - th[i].queued;
    for (i = 0; i < nth; i++) {
        if (i < m->hogs && (double)th[i].cpu / stop < least)
            least = (double)th[i].cpu / stop;
        if ((double)th[i].longest / US > res.longest)
            res.longest = (double)th[i].longest / US;
    }
    qsort(lat, nlat, sizeof(*lat), cmp);
    for (i = 0; i < nlat; i++)
        res.mean += (double)lat[i] / US;
    res.mean /= nlat;
    res.p90 = (double)lat[nlat / 10 * 9] / US;
    res.p99 = (double)lat[nlat / 100 * 99] / US;
    res.hog = least;
    return res;
}

int main(int argc, char **argv)
{
    static const struct mix mixes[] = {
        { "a load: 12 compute, 40 light threads", 12, 40, 100, 900, 0, 0, 0, 1 },
        { "a shader rush: 16 compute, 40 light", 16, 40, 100, 900, 0, 0, 0, 1 },
        { "a frame: 6 compute, 20 light, 12 half busy", 6, 20, 100, 900, 12, 500, 500, 1 },
        { "one reads: 16 compute, 2 light, 40 others", 16, 2, 100, 500, 40, 100, 900, 1 },
        { "too much: 2 compute, 60 of 45 %", 2, 60, 450, 550, 0, 0, 0, 0 },
        { "too much: 2 compute, 100 of 20 %", 2, 100, 200, 800, 0, 0, 0, 0 },
        { "too much: 2 compute, 40 of 80 %", 2, 40, 800, 200, 0, 0, 0, 0 },
        { "too much: 1 computes, 200 of 10 %", 1, 200, 100, 900, 0, 0, 0, 0 },
    };
    const char *names[] = { "never", "always", "rule" };
    const double most = (double)LKL_WAKE_TSC / US + 4000;
    int want = argc > 1 && !strcmp(argv[1], "never") ? NEVER : argc > 1 && !strcmp(argv[1], "always") ? ALWAYS : RULE, bad = 0;
    unsigned i;

    lat = malloc(NLAT * sizeof(*lat));
    for (i = 0; i < sizeof(mixes) / sizeof(mixes[0]); i++) {
        const struct mix *m = &mixes[i];
        const struct result old = sim(m, NEVER, 3), got = sim(m, want, 3);

        printf("%-44s never: wake to run %5.0f us, p90 %5.0f, p99 %5.0f, a computing thread gets %.2f CPU, longest wait %5.1f ms\n", m->name, old.mean, old.p90, old.p99, old.hog, old.longest / 1e3);
        printf("%-44s %5s: wake to run %5.0f us, p90 %5.0f, p99 %5.0f, a computing thread gets %.2f CPU, longest wait %5.1f ms\n", "", names[want], got.mean, got.p90, got.p99, got.hog, got.longest / 1e3);
        if (got.longest > most || got.hog < old.hog / 5) {
            printf("FAIL: a computing thread starves\n");
            bad = 1;
        }
        if (m->game && got.mean * 5 > old.mean) {
            printf("FAIL: woken threads wait\n");
            bad = 1;
        }
    }
    if (!bad)
        printf("wake_first_sim: ok\n");
    return bad;
}
