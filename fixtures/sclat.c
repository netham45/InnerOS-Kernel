/*
 * sclat.c - per-call latency of single syscalls in TSC cycles, for the "timing breakdown of one guest syscall" study (docs/PS5_SYSCALL_TIMING.md).
 *
 * usage: sclat [-n iters] [-w warmup] [-c list] [-p cpu] [-q]
 *   -c  comma list of: getpid, pipe_read1, pipe_write1, futex_wake, clock_gettime, mmap16k, munmap16k, all (default)
 * Each iteration: lfence; rdtsc; <syscall>; rdtscp; lfence.  The thread is named "sclat" (prctl PR_SET_NAME): the PS5 profiling blob records its per-stage stamps for exactly this comm.
 * Output: one `SCLAT call n= min= p50= p90= p99= p999= max= mean=` line per call in cycles plus `ns` at the measured TSC rate, and the cost of the empty timing pair (subtract it).
 * Calls go through syscall(2) directly (no vDSO, no libc caching).  Static build: gcc -O2 -static -o sclat sclat.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static inline uint64_t tsc_begin(void)
{
    uint32_t lo, hi;

    __asm__ volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t tsc_end(void)
{
    uint32_t lo, hi, aux;

    __asm__ volatile("rdtscp\n\tlfence" : "=a"(lo), "=d"(hi), "=c"(aux) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static int cmp64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

    return x < y ? -1 : x > y;
}

static double tsc_ghz;

static void calibrate(void)
{
    struct timespec a, b, c;
    uint64_t t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &a);
    t0 = tsc_begin();
    do
        clock_gettime(CLOCK_MONOTONIC, &b);
    while ((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec) < 100000000LL);
    t1 = tsc_end();
    c = b;
    tsc_ghz = (double)(t1 - t0) / (double)((c.tv_sec - a.tv_sec) * 1000000000LL + (c.tv_nsec - a.tv_nsec));
}

static void report(const char *name, uint64_t *v, size_t n, uint64_t overhead)
{
    uint64_t sum = 0;
    size_t i;

    qsort(v, n, sizeof(*v), cmp64);
    for (i = 0; i < n; i++)
        sum += v[i];
#define P(q) v[(size_t)((double)(n - 1) * (q))]
    printf("SCLAT %-14s n=%zu min=%llu p50=%llu p90=%llu p99=%llu p999=%llu max=%llu mean=%llu cycles | p50=%.0f p99=%.0f ns (tsc %.3f GHz, timing pair %llu cycles)\n", name, n,
           (unsigned long long)v[0], (unsigned long long)P(0.5), (unsigned long long)P(0.9), (unsigned long long)P(0.99), (unsigned long long)P(0.999), (unsigned long long)v[n - 1],
           (unsigned long long)(sum / n), (double)P(0.5) / tsc_ghz, (double)P(0.99) / tsc_ghz, tsc_ghz, (unsigned long long)overhead);
#undef P
    fflush(stdout);
}

static long sys_getpid(void) { return syscall(SYS_getpid); }
static long sys_clock(void) { static struct timespec ts; return syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts); }
static uint32_t fword;
static long sys_futex_wake(void) { return syscall(SYS_futex, &fword, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }
static int pfd[2];
static char pbyte;

int main(int argc, char **argv)
{
    size_t n = 20000, warm = 2000, k;
    const char *list = "all";
    int cpu = -1, opt;
    uint64_t *v, empty;
    int want[8] = {0}, all;

    while ((opt = getopt(argc, argv, "n:w:c:p:")) != -1) {
        if (opt == 'n') n = strtoul(optarg, NULL, 0);
        else if (opt == 'w') warm = strtoul(optarg, NULL, 0);
        else if (opt == 'c') list = optarg;
        else if (opt == 'p') cpu = atoi(optarg);
        else return 2;
    }
    prctl(PR_SET_NAME, "sclat");
    if (cpu >= 0) {
        cpu_set_t s;

        CPU_ZERO(&s);
        CPU_SET(cpu, &s);
        sched_setaffinity(0, sizeof(s), &s);
    }
    all = strstr(list, "all") != NULL;
    want[0] = all || strstr(list, "getpid");
    want[1] = all || strstr(list, "pipe_read1");
    want[2] = all || strstr(list, "pipe_write1");
    want[3] = all || strstr(list, "futex_wake");
    want[4] = all || strstr(list, "clock_gettime");
    want[5] = all || strstr(list, "mmap16k");
    want[6] = all || strstr(list, "munmap16k");
    v = malloc(n * sizeof(*v));
    if (!v || pipe(pfd)) return 1;
    calibrate();
    for (k = 0; k < n + warm; k++) { uint64_t a = tsc_begin(); uint64_t b = tsc_end(); if (k >= warm) v[k - warm] = b - a; }
    qsort(v, n, sizeof(*v), cmp64);
    empty = v[n / 2];
    report("empty_pair", v, n, empty);
#define RUN(idx, name, call) \
    if (want[idx]) { for (k = 0; k < n + warm; k++) { uint64_t a = tsc_begin(); (void)(call); uint64_t b = tsc_end(); if (k >= warm) v[k - warm] = b - a; } report(name, v, n, empty); }
    RUN(0, "getpid", sys_getpid());
    RUN(4, "clock_gettime", sys_clock());
    RUN(3, "futex_wake", sys_futex_wake());
    if (want[1] || want[2]) {
        uint64_t *w = malloc(n * sizeof(*w));

        for (k = 0; k < n + warm; k++) {
            uint64_t a = tsc_begin(); (void)syscall(SYS_write, pfd[1], &pbyte, 1); uint64_t b = tsc_end();
            uint64_t c = tsc_begin(); (void)syscall(SYS_read, pfd[0], &pbyte, 1); uint64_t d = tsc_end();
            if (k >= warm) { w[k - warm] = b - a; v[k - warm] = d - c; }
        }
        if (want[2]) report("pipe_write1", w, n, empty);
        if (want[1]) report("pipe_read1", v, n, empty);
        free(w);
    }
    if (want[5] || want[6]) {
        uint64_t *w = malloc(n * sizeof(*w));
        for (k = 0; k < n + warm; k++) {
            uint64_t a = tsc_begin(); void *p = (void *)syscall(SYS_mmap, NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); uint64_t b = tsc_end();
            uint64_t c = tsc_begin(); (void)syscall(SYS_munmap, p, 16384); uint64_t d = tsc_end();
            if (k >= warm) { v[k - warm] = b - a; w[k - warm] = d - c; }
        }
        if (want[5]) report("mmap16k", v, n, empty);
        if (want[6]) report("munmap16k", w, n, empty);
        free(w);
    }
    return 0;
}
