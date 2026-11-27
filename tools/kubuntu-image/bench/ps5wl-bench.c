#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile long sink;
static atomic_int turn;

enum { GETPID_OPS = 100000, PIPE_OPS = 10000, MMAP_OPS = 1000,
       EXEC_OPS = 200, FUTEX_OPS = 100000 };

static void fail(const char *operation)
{
    fprintf(stderr, "ps5wl-bench: %s: %s\n", operation, strerror(errno));
    exit(1);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        fail("clock_gettime");
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void result(const char *phase, const char *task, unsigned ops,
                   uint64_t elapsed, size_t bytes)
{
    if (bytes)
        printf("phase=%s task=%s bytes=%zu ops=%u elapsed_ns=%" PRIu64
               " ns_per_op=%.1f\n", phase, task, bytes, ops, elapsed,
               (double)elapsed / ops);
    else
        printf("phase=%s task=%s ops=%u elapsed_ns=%" PRIu64
               " ns_per_op=%.1f\n", phase, task, ops, elapsed,
               (double)elapsed / ops);
}

static void bench_getpid(const char *phase)
{
    uint64_t start = now_ns();
    for (unsigned i = 0; i < GETPID_OPS; i++) {
        long pid = syscall(SYS_getpid);
        if (pid < 0)
            fail("getpid");
        sink = pid;
    }
    result(phase, "getpid", GETPID_OPS, now_ns() - start, 0);
}

static void bench_pipe(const char *phase)
{
    int fd[2];
    uint64_t value = 0x706535776c62656eULL, received;
    if (pipe(fd))
        fail("pipe");
    uint64_t start = now_ns();
    for (unsigned i = 0; i < PIPE_OPS; i++) {
        if (write(fd[1], &value, sizeof(value)) != sizeof(value))
            fail("pipe write");
        if (read(fd[0], &received, sizeof(received)) != sizeof(received))
            fail("pipe read");
        sink = (long)received;
    }
    result(phase, "pipe_write_read_pair", PIPE_OPS, now_ns() - start, 0);
    close(fd[0]);
    close(fd[1]);
}

static void bench_mmap(const char *phase)
{
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        fail("sysconf pagesize");
    for (size_t bytes = 16 * 1024; bytes <= 4 * 1024 * 1024; bytes *= 2) {
        uint64_t start = now_ns();
        for (unsigned i = 0; i < MMAP_OPS; i++) {
            volatile unsigned char *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED)
                fail("mmap");
            for (size_t j = 0; j < bytes; j += (size_t)page)
                p[j] = (unsigned char)i;
            sink = p[bytes - (size_t)page];
            if (munmap((void *)p, bytes))
                fail("munmap");
        }
        result(phase, "mmap_touch_munmap", MMAP_OPS, now_ns() - start, bytes);
    }
}

static void bench_exec(const char *phase)
{
    uint64_t start = now_ns();
    for (unsigned i = 0; i < EXEC_OPS; i++) {
        pid_t child = fork();
        if (child < 0)
            fail("fork");
        if (!child) {
            execl("/bin/true", "true", (char *)NULL);
            _exit(127);
        }
        int status;
        while (waitpid(child, &status, 0) < 0) {
            if (errno != EINTR)
                fail("waitpid");
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "ps5wl-bench: /bin/true failed: status=%d\n", status);
            exit(1);
        }
    }
    result(phase, "fork_exec_true", EXEC_OPS, now_ns() - start, 0);
}

static void wait_turn(int expected)
{
    while (atomic_load_explicit(&turn, memory_order_acquire) != expected) {
        int previous = 1 - expected;
        if (syscall(SYS_futex, &turn, FUTEX_WAIT_PRIVATE, previous,
                    NULL, NULL, 0) < 0 && errno != EAGAIN && errno != EINTR)
            fail("futex wait");
    }
}

static void set_turn(int next)
{
    atomic_store_explicit(&turn, next, memory_order_release);
    if (syscall(SYS_futex, &turn, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) < 0)
        fail("futex wake");
}

static void *futex_peer(void *unused)
{
    (void)unused;
    for (unsigned i = 0; i < FUTEX_OPS; i++) {
        wait_turn(1);
        set_turn(0);
    }
    return NULL;
}

static void bench_futex(const char *phase)
{
    pthread_t peer;
    atomic_init(&turn, 0);
    if (pthread_create(&peer, NULL, futex_peer, NULL)) {
        fprintf(stderr, "ps5wl-bench: pthread_create failed\n");
        exit(1);
    }
    uint64_t start = now_ns();
    for (unsigned i = 0; i < FUTEX_OPS; i++) {
        wait_turn(0);
        set_turn(1);
        wait_turn(0);
    }
    result(phase, "futex_roundtrip_2threads", FUTEX_OPS, now_ns() - start, 0);
    if (pthread_join(peer, NULL)) {
        fprintf(stderr, "ps5wl-bench: pthread_join failed\n");
        exit(1);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "5min") && strcmp(argv[1], "60min") &&
                      strcmp(argv[1], "manual"))) {
        fprintf(stderr, "usage: ps5wl-bench {5min|60min|manual}\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("phase=%s begin_unix_s=%lld\n", argv[1], (long long)time(NULL));
    bench_getpid(argv[1]);
    bench_pipe(argv[1]);
    bench_mmap(argv[1]);
    bench_exec(argv[1]);
    bench_futex(argv[1]);
    printf("phase=%s end_unix_s=%lld\n", argv[1], (long long)time(NULL));
    return 0;
}
