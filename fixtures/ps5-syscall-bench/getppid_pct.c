/* getppid latency percentiles: per-call TSC deltas, raw samples summarised as one JSON line.
 * Static, no libc services beyond write(); TSC frequency is calibrated against CLOCK_MONOTONIC. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

#define N 200000
static uint64_t samples[N];

static inline uint64_t tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static int cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
int main(int argc, char **argv)
{
    unsigned i, warm = 2000;
    uint64_t t0, c0, t1, c1, sum = 0;
    double ns_per_tick;
    const char *label = argc > 1 ? argv[1] : "getppid";

    for (i = 0; i < warm; i++) (void)syscall(SYS_getppid);
    c0 = tsc(); t0 = mono_ns();
    while (mono_ns() - t0 < 300000000ull) (void)syscall(SYS_getppid);   /* 300 ms calibration under load */
    c1 = tsc(); t1 = mono_ns();
    ns_per_tick = (double)(t1 - t0) / (double)(c1 - c0);
    for (i = 0; i < N; i++) {
        uint64_t a = tsc();
        (void)syscall(SYS_getppid);
        uint64_t b = tsc();
        samples[i] = b - a;
        sum += b - a;
    }
    qsort(samples, N, sizeof(samples[0]), cmp);
    FILE *out = argc > 2 ? fopen(argv[2], "w") : stdout;        /* optional output path (spawn without a console) */
    if (!out) return 2;
    fprintf(out, "{\"label\":\"%s\",\"n\":%u,\"tsc_ns_per_tick\":%.6f,\"min_ns\":%.1f,\"p50_ns\":%.1f,\"p90_ns\":%.1f,"
           "\"p99_ns\":%.1f,\"p999_ns\":%.1f,\"max_ns\":%.1f,\"mean_ns\":%.1f}\n",
           label, N, ns_per_tick, samples[0] * ns_per_tick, samples[N / 2] * ns_per_tick, samples[N * 9 / 10] * ns_per_tick,
           samples[N * 99 / 100] * ns_per_tick, samples[N * 999 / 1000] * ns_per_tick, samples[N - 1] * ns_per_tick,
           (double)sum / N * ns_per_tick);
    fclose(out);
    return 0;
}
