#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { ITERATIONS = 100000, MAP_BYTES = 16 * 1024 };
static uint64_t samples[ITERATIONS];
static int futex_word;

static void fail(const char *operation)
{
    fprintf(stderr, "syslat operation=%s errno=%d message=%s\n",
            operation, errno, strerror(errno));
    exit(1);
}

static inline uint64_t tick_start(void)
{
    unsigned lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t tick_end(void)
{
    unsigned lo, hi;
    __asm__ volatile("rdtscp; lfence" : "=a"(lo), "=d"(hi) :: "rcx", "memory");
    return ((uint64_t)hi << 32) | lo;
}

static int compare_ticks(const void *left, const void *right)
{
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return (a > b) - (a < b);
}

static void print_samples(const char *phase, const char *operation)
{
    uint64_t sum = 0;
    for (unsigned i = 0; i < ITERATIONS; i++)
        sum += samples[i];
    qsort(samples, ITERATIONS, sizeof(samples[0]), compare_ticks);
    printf("syslat unix_s=%lld phase=%s op=%s n=%d p50_cycles=%" PRIu64
           " p99_cycles=%" PRIu64 " mean_cycles=%.2f\n",
           (long long)time(NULL), phase, operation, ITERATIONS,
           samples[ITERATIONS / 2 - 1],
           samples[ITERATIONS * 99 / 100 - 1], (double)sum / ITERATIONS);
    fflush(stdout);
}

static void measure_getpid(const char *phase)
{
    for (unsigned i = 0; i < ITERATIONS; i++) {
        uint64_t start = tick_start();
        long pid = syscall(SYS_getpid);
        samples[i] = tick_end() - start;
        if (pid <= 0)
            fail("getpid");
    }
    print_samples(phase, "getpid");
}

static void measure_pipe(const char *phase)
{
    int fds[2];
    char sent = 'p', received;
    if (pipe(fds) != 0)
        fail("pipe");
    for (unsigned i = 0; i < ITERATIONS; i++) {
        uint64_t start = tick_start();
        long written = syscall(SYS_write, fds[1], &sent, 1);
        if (written != 1)
            fail("pipe-write");
        long read_bytes = syscall(SYS_read, fds[0], &received, 1);
        samples[i] = tick_end() - start;
        if (read_bytes != 1 || received != sent) {
            errno = EIO;
            fail("pipe-read");
        }
    }
    if (close(fds[0]) != 0 || close(fds[1]) != 0)
        fail("pipe-close");
    print_samples(phase, "pipe_write_read_1b");
}

static void measure_futex(const char *phase)
{
    for (unsigned i = 0; i < ITERATIONS; i++) {
        uint64_t start = tick_start();
        long woken = syscall(SYS_futex, &futex_word, FUTEX_WAKE_PRIVATE,
                             1, NULL, NULL, 0);
        samples[i] = tick_end() - start;
        if (woken != 0)
            fail("futex-wake-no-waiter");
    }
    print_samples(phase, "futex_wake_no_waiter");
}

static void measure_clock(const char *phase)
{
    for (unsigned i = 0; i < ITERATIONS; i++) {
        struct timespec now;
        uint64_t start = tick_start();
        long rc = syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &now);
        samples[i] = tick_end() - start;
        if (rc != 0 || now.tv_nsec < 0 || now.tv_nsec >= 1000000000L)
            fail("clock_gettime-syscall");
    }
    print_samples(phase, "clock_gettime_syscall");
}

static void measure_mmap(const char *phase)
{
    for (unsigned i = 0; i < ITERATIONS; i++) {
        uint64_t start = tick_start();
        void *address = (void *)syscall(SYS_mmap, NULL, MAP_BYTES,
                                       PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        long rc = address == MAP_FAILED ? -1 : syscall(SYS_munmap, address, MAP_BYTES);
        samples[i] = tick_end() - start;
        if (rc != 0)
            fail("mmap-munmap-16k");
    }
    print_samples(phase, "mmap_munmap_16k");
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "idle") && strcmp(argv[1], "load"))) {
        fprintf(stderr, "usage: ps5wl-syslat idle|load\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    measure_getpid(argv[1]);
    measure_pipe(argv[1]);
    measure_futex(argv[1]);
    measure_clock(argv[1]);
    measure_mmap(argv[1]);
    return 0;
}
