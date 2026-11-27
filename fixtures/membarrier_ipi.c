/*
 * membarrier_ipi.c - does MEMBARRIER_CMD_PRIVATE_EXPEDITED really reach the process's other running threads?
 *
 * A process-wide barrier is an IPI (or equivalent) to every CPU running one of the process's threads.  On a kernel that believes it has one CPU
 * (num_online_cpus() == 1) sys_membarrier() returns 0 without doing anything, while the process's native threads run on other host CPUs:
 * the runtimes that trust it (CoreCLR FlushProcessWriteBuffers, JIT write-barrier patching) race.  A silent no-op cannot be told from the real thing by
 * a memory-order litmus (a syscall takes microseconds, long enough for any store buffer to drain), so this observes the interrupt itself: a spinner thread
 * timestamps a tight rdtsc loop and logs every gap >= GAP_NS (start, end); the main thread logs the [before, after] TSC of each call.  A call "was seen" when a
 * gap of the spinner overlaps its window (an IPI that interrupts the spinner's CPU during the call).  Overlap by coincidence is measured on the control phase.
 *
 *   query      MEMBARRIER_CMD_QUERY lists PRIVATE_EXPEDITED and REGISTER_PRIVATE_EXPEDITED, or the kernel does not claim them (then the test is SKIPPED: nothing is promised)
 *   register   REGISTER_PRIVATE_EXPEDITED succeeds
 *   ipi        N membarrier() calls with the spinner running: >= 85 % of the call windows overlap a spinner gap
 *   control    N getppid() calls (same pacing, same syscall traffic, no barrier): fewer than 40 % of the windows overlap a gap (coincidence / host noise); a kernel
 *              whose membarrier is a no-op looks like the control
 * Needs >= 2 CPUs (sched_getaffinity, or MEMBARRIER_MULTI_CPU=1 for a guest that reports one); SKIP with 1.  Exit 0 = ok or skip, 1 = fail.
 *
 * gcc -O2 -static -pthread -o membarrier_ipi membarrier_ipi.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <x86intrin.h>

#ifndef SYS_membarrier
#define SYS_membarrier 324
#endif
#define MB_QUERY 0
#define MB_PRIVATE_EXPEDITED 8
#define MB_REGISTER_PRIVATE_EXPEDITED 16
#define N_CALLS 400
#define GAP_NS 1000

#define MAX_GAPS 4000000
static volatile int spin_run, spin_ready;
static volatile uint64_t ngaps;
static uint64_t *gap_start, *gap_end;
static double tsc_per_ns;

static double mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void *spinner(void *arg)
{
    uint64_t gap_tsc = (uint64_t)(GAP_NS * tsc_per_ns), last, now, n = 0;

    (void)arg;
    spin_ready = 1;
    last = __rdtsc();
    while (spin_run) {
        now = __rdtsc();
        if (now - last >= gap_tsc && n < MAX_GAPS) {
            gap_start[n] = last;
            gap_end[n] = now;
            n++;
            ngaps = n;
        }
        last = now;
    }
    return NULL;
}

/* fraction of the call windows that overlap a recorded spinner gap */
static double seen_fraction(const uint64_t *w0, const uint64_t *w1, int n, uint64_t from, uint64_t to)
{
    int i, seen = 0;
    uint64_t g;

    for (i = 0; i < n; i++) {
        for (g = from; g < to; g++) {
            if (gap_end[g] >= w0[i] && gap_start[g] <= w1[i]) { seen++; break; }
        }
    }
    return (double)seen / n;
}

static double run_phase(int use_membarrier, uint64_t *g_from, uint64_t *g_to)
{
    uint64_t w0[N_CALLS], w1[N_CALLS];
    struct timespec ts = { 0, 30000 };
    int i;

    *g_from = ngaps;
    for (i = 0; i < N_CALLS; i++) {
        w0[i] = __rdtsc();
        if (use_membarrier)
            syscall(SYS_membarrier, MB_PRIVATE_EXPEDITED, 0, 0);
        else
            syscall(SYS_getppid);
        w1[i] = __rdtsc();
        nanosleep(&ts, NULL);                 /* the spinner's gap record settles between calls */
    }
    *g_to = ngaps;
    return seen_fraction(w0, w1, N_CALLS, *g_from, *g_to);
}

int main(void)
{
    cpu_set_t set;
    pthread_t t;
    double t0, t1;
    uint64_t c0, c1;
    long q;
    int fails = 0;

    CPU_ZERO(&set);
    /* A guest that reports one CPU while its threads run on several (LKL) must still be tested: MEMBARRIER_MULTI_CPU=1 says the machine has >= 2 CPUs. */
    if (!getenv("MEMBARRIER_MULTI_CPU") && sched_getaffinity(0, sizeof set, &set) == 0 && CPU_COUNT(&set) < 2) {
        puts("membarrier_ipi: SKIP (1 CPU visible; MEMBARRIER_MULTI_CPU=1 overrides for a guest that under-reports)");
        return 0;
    }
    q = syscall(SYS_membarrier, MB_QUERY, 0, 0);
    if (q < 0 || !(q & MB_PRIVATE_EXPEDITED) || !(q & MB_REGISTER_PRIVATE_EXPEDITED)) {
        printf("query         ok    PRIVATE_EXPEDITED not claimed (QUERY = %#lx): nothing promised, SKIP\n", q);
        puts("membarrier_ipi: SKIP");
        return 0;
    }
    printf("query         ok    QUERY = %#lx claims PRIVATE_EXPEDITED\n", q);
    if (syscall(SYS_membarrier, MB_REGISTER_PRIVATE_EXPEDITED, 0, 0) != 0) {
        printf("register      FAIL  REGISTER_PRIVATE_EXPEDITED: %s\n", strerror(errno));
        return 1;
    }
    puts("register      ok");

    t0 = mono(); c0 = __rdtsc(); usleep(200000); t1 = mono(); c1 = __rdtsc();
    tsc_per_ns = (double)(c1 - c0) / ((t1 - t0) * 1e9);

    gap_start = malloc(sizeof(uint64_t) * MAX_GAPS);
    gap_end = malloc(sizeof(uint64_t) * MAX_GAPS);
    if (!gap_start || !gap_end) { puts("membarrier_ipi: FAIL (out of memory)"); return 1; }
    spin_run = 1;
    pthread_create(&t, NULL, spinner, NULL);
    while (!spin_ready) ;
    usleep(100000);
    {
        uint64_t f0, t0g, f1, t1g;
        double mb_seen = run_phase(1, &f0, &t0g);
        double ctl_seen = run_phase(0, &f1, &t1g);
        char d[200];

        spin_run = 0;
        pthread_join(t, NULL);
        snprintf(d, sizeof d, "%d membarrier() calls: %.0f %% of the call windows overlapped a spinner gap (>= %d ns; %llu gaps logged)", N_CALLS, mb_seen * 100, GAP_NS, (unsigned long long)(t0g - f0));
        if (mb_seen >= 0.85) printf("ipi           ok    %s\n", d);
        else { printf("ipi           FAIL  %s (want >= 85 %%: no IPI reached the other thread's CPU)\n", d); fails++; }
        snprintf(d, sizeof d, "%d getppid() calls instead of membarrier: %.0f %% overlapped a gap (%llu gaps logged)", N_CALLS, ctl_seen * 100, (unsigned long long)(t1g - f1));
        if (ctl_seen < 0.40) printf("control       ok    %s\n", d);
        else { printf("control       FAIL  %s (want < 40 %%: gaps coincide with ordinary syscalls, the spinner's CPU is too noisy to attribute them)\n", d); fails++; }
    }
    puts(fails ? "membarrier_ipi: FAIL" : "membarrier_ipi: ok");
    return fails ? 1 : 0;
}
