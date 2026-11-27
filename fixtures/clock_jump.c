/* clock_jump.c: hammer clock_gettime (MONOTONIC, REALTIME, BOOTTIME, MONOTONIC_RAW) from N threads and report any value that goes BACKWARDS per
 * thread or JUMPS forward by more than 100 ms between two consecutive reads (a cross-CPU TSC skew without a negative-delta clamp shows up as +2^41 ns
 * = ~36 min, once).  usage: clock_jump [seconds] [threads] ; exit 0 = clean, 1 = a jump/backwards step was seen. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static volatile int stop;
static volatile int bad;
static const int clocks[] = { CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW };
static const char *const names[] = { "MONOTONIC", "REALTIME", "BOOTTIME", "MONOTONIC_RAW" };

static uint64_t ns(const struct timespec *t) { return (uint64_t)t->tv_sec * 1000000000ull + (uint64_t)t->tv_nsec; }

static void *worker(void *arg)
{
    long id = (long)arg;
    uint64_t last[4] = {0, 0, 0, 0};
    unsigned long n = 0;

    while (!stop) {
        for (int c = 0; c < 4; c++) {
            struct timespec t;
            uint64_t v;

            clock_gettime(clocks[c], &t);
            v = ns(&t);
            if (last[c]) {
                if (v < last[c]) {
                    if (last[c] - v > 1000)          /* >1 us back */
                        fprintf(stderr, "BACKWARDS thread %ld %s by %llu ns after %lu reads\n", id, names[c], (unsigned long long)(last[c] - v), n);
                    if (last[c] - v > 1000000) bad = 1;
                } else if (v - last[c] > 100000000ull) {
                    fprintf(stderr, "JUMP thread %ld %s +%llu ns after %lu reads\n", id, names[c], (unsigned long long)(v - last[c]), n);
                    bad = 1;
                }
            }
            last[c] = v;
        }
        n++;
        if ((n & 0xffff) == 0)
            sched_yield();
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 20, nt = argc > 2 ? atoi(argv[2]) : 4;
    pthread_t th[32];

    if (nt > 32) nt = 32;
    for (long i = 0; i < nt; i++) pthread_create(&th[i], 0, worker, (void *)i);
    sleep(secs);
    stop = 1;
    for (int i = 0; i < nt; i++) pthread_join(th[i], 0);
    printf("clock_jump %s\n", bad ? "FAIL" : "ok");
    return bad;
}
