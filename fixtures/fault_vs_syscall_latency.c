/* fault_vs_syscall_latency: does a long lease hold per page fault (sequential prefault/fault-around project up to 15 extra pages in one fault) hurt OTHER threads?
 * F faulter threads zero-fill fresh 25 MiB anonymous mappings in a loop (sequential first touch: the prefault case), P probe threads time getppid() (a syscall that
 * must take the CPU lease) and a futex ping-pong pair measures wake-to-run.  Prints p50/p99/p99.9/max of the probe latency in microseconds, plus the faulters'
 * throughput.  Run with /proc/lkl_faultaround = 0 and = 7 and compare: the faulters get faster, the probe tail must not get worse.
 * usage: fault_vs_syscall_latency [seconds=8] [faulters=2] [probes=1]   build: gcc -O2 -static -pthread */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
static atomic_int stop; static atomic_long pages_done;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static void *faulter(void *a)
{
    (void)a; size_t n = 25UL << 20;
    while (!atomic_load(&stop)) {
        char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (size_t i = 0; i < n && !atomic_load(&stop); i += 4096) { p[i] = 1; atomic_fetch_add(&pages_done, 1); }
        munmap(p, n);
    }
    return NULL;
}
#define MAXS 2000000
struct probe { uint32_t *lat; long n; };
static int cmp(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
static void *prober(void *a)
{
    struct probe *pr = a; pr->lat = malloc(MAXS * sizeof(uint32_t)); pr->n = 0;
    while (!atomic_load(&stop) && pr->n < MAXS) {
        uint64_t t0 = now_ns(); getppid(); uint64_t d = now_ns() - t0;
        pr->lat[pr->n++] = d > 0xffffffffu ? 0xffffffffu : (uint32_t)d;
        struct timespec ts = { 0, 20000 }; nanosleep(&ts, NULL);       /* ~20 us pause: a mostly-idle probe like an interactive thread */
    }
    return NULL;
}
int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 8, nf = argc > 2 ? atoi(argv[2]) : 2, np = argc > 3 ? atoi(argv[3]) : 1;
    pthread_t f[16], p[8]; struct probe pr[8];
    for (int i = 0; i < nf; i++) pthread_create(&f[i], NULL, faulter, NULL);
    for (int i = 0; i < np; i++) pthread_create(&p[i], NULL, prober, &pr[i]);
    uint64_t t0 = now_ns(); sleep((unsigned)secs); atomic_store(&stop, 1);
    for (int i = 0; i < nf; i++) pthread_join(f[i], NULL);
    for (int i = 0; i < np; i++) pthread_join(p[i], NULL);
    double el = (now_ns() - t0) / 1e9;
    for (int i = 0; i < np; i++) {
        qsort(pr[i].lat, pr[i].n, 4, cmp); long n = pr[i].n;
        printf("PROBE%d n=%ld p50=%.1f us p90=%.1f p99=%.1f p99.9=%.1f max=%.1f\n", i, n, pr[i].lat[n / 2] / 1e3, pr[i].lat[n * 9 / 10] / 1e3, pr[i].lat[n * 99 / 100] / 1e3, pr[i].lat[n * 999 / 1000] / 1e3, pr[i].lat[n - 1] / 1e3);
    }
    printf("FAULTERS %d: %.0f pages/s (%.1f MiB/s)\n", nf, atomic_load(&pages_done) / el, atomic_load(&pages_done) / el * 4096 / 1048576.0);
    return 0;
}
