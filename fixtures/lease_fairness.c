/*
 * lease_fairness.c - is every always-runnable guest thread served?  T threads call a trivial syscall in a loop (each call takes and releases the one Linux
 * CPU lease); each records how many calls it made and the longest time between two consecutive calls.  A fair scheduler on a busy single CPU gives every thread
 * a turn within a few ms; a thread that is starved for hundreds of ms while the others run is a lease/handoff unfairness (the stalls behind the Wine milestone's
 * intermittent hang: wake_stress.c shows seconds).  Expected: "lease_fairness: ok" (max gap < 500 ms).  Native Linux: gaps of a few ms.
 *
 *   gcc -O2 -pthread -o lease_fairness lease_fairness.c && ./lease_fairness [threads] [seconds] [limit-ms]
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static long limit_ms = 500;        /* argv[3]: a thread not served for longer than this is starved */
#define LIMIT_MS limit_ms
static volatile int stop;
struct tstat { long calls, max_gap_ms; };
static struct tstat *st;
static long ms_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }

static void *worker(void *arg)
{
    struct tstat *s = arg;
    long last = ms_now();
    while (!stop) {
        long now;
        (void)syscall(SYS_getppid);
        s->calls++;
        now = ms_now();
        if (now - last > s->max_gap_ms) s->max_gap_ms = now - last;
        last = now;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 16, secs = argc > 2 ? atoi(argv[2]) : 20, i, bad = 0;
    if (argc > 3) limit_ms = atol(argv[3]);
    pthread_t *th = calloc((size_t)n, sizeof(*th));
    long total = 0, worst = 0, min_calls = -1;

    st = calloc((size_t)n, sizeof(*st));
    for (i = 0; i < n; i++) pthread_create(&th[i], NULL, worker, &st[i]);
    sleep((unsigned)secs);
    stop = 1;
    for (i = 0; i < n; i++) pthread_join(th[i], NULL);
    for (i = 0; i < n; i++) {
        total += st[i].calls;
        if (st[i].max_gap_ms > worst) worst = st[i].max_gap_ms;
        if (min_calls < 0 || st[i].calls < min_calls) min_calls = st[i].calls;
        if (st[i].max_gap_ms > LIMIT_MS) bad++;
        printf("thread %2d calls %10ld max_gap %5ld ms%s\n", i, st[i].calls, st[i].max_gap_ms, st[i].max_gap_ms > LIMIT_MS ? "  <-- STARVED" : "");
    }
    printf("total %ld calls, fairest/least calls ratio %.2f, worst gap %ld ms\n", total, (double)min_calls * n / (double)(total ? total : 1), worst);
    if (bad) { printf("lease_fairness: FAIL %d threads starved > %ld ms\n", bad, LIMIT_MS); return 1; }
    puts("lease_fairness: ok");
    return 0;
}
