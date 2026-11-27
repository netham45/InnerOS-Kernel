/* utime charging probe: spin in user mode for ~1 s (pure rdtsc, no syscalls), then ask Linux how much user time it charged. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

static inline uint64_t tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
int main(int argc, char **argv)
{
    struct tms a, b;
    uint64_t t0 = mono_ns(), c0 = tsc(), t1, c1, goal, w0, w1;
    while (mono_ns() - t0 < 50000000ull) { }
    t1 = mono_ns(); c1 = tsc();
    goal = (uint64_t)((double)(c1 - c0) / (double)(t1 - t0) * 1e9);      /* cycles per second */
    times(&a);
    w0 = mono_ns();
    for (c0 = tsc(); tsc() - c0 < goal;) { }                            /* ~1 s of user time, no syscalls */
    times(&b);
    w1 = mono_ns();
    FILE *out = argc > 1 ? fopen(argv[1], "w") : stdout;     /* a path: spawn without a console */
    if (!out) return 2;
    fprintf(out, "{\"wall_ms\":%llu,\"clk_tck\":%ld,\"utime_before\":%ld,\"utime_after\":%ld,\"stime_before\":%ld,\"stime_after\":%ld}\n",
           (unsigned long long)((w1 - w0) / 1000000), sysconf(_SC_CLK_TCK), (long)a.tms_utime, (long)b.tms_utime,
           (long)a.tms_stime, (long)b.tms_stime);
    fclose(out);
    return 0;
}
