/* memfd_futex: cross-process and in-process futex wake coverage for the xshmfence / Mesa util-futex patterns (docs/PS5_SYSCALL_TIMING.md section 10, vkcube investigation).
 * Build: gcc -O2 -static -pthread -o memfd_futex fixtures/memfd_futex.c.  Run: ./memfd_futex [rounds]   (default 300 rounds per variant; every wait is bounded to 2 s, nothing blocks forever).
 * Output (TSV): variant  rounds  ok  lost  max_wait_ms   -- `lost` = the wait timed out although the word had already been written and the wake issued (a LOST WAKE); exit status 1 if any lost.
 * Variants:  shared_memfd_procs   two processes, MAP_SHARED memfd, FUTEX_WAIT/FUTEX_WAKE (shared ops: the xshmfence pattern)
 *            shared_anon_procs    same on MAP_SHARED|MAP_ANONYMOUS memory across fork
 *            private_threads      two threads, FUTEX_WAIT_PRIVATE/FUTEX_WAKE_PRIVATE (the Mesa util/futex.h pattern; the core's private-wake table is exercised)
 *            memfd_pingpong_procs 2 processes alternate on one memfd word `rounds*4` times (waiter always racing the waker) */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static long fx(uint32_t *a, int op, uint32_t v, const struct timespec *to) { return syscall(SYS_futex, a, op, v, to, NULL, 0); }

/* wait until *a != 0 (bounded to 2 s); returns 0 ok / 1 lost (timeout with *a != 0 observed afterwards) / 2 timeout and the word is still 0 (the peer never wrote) */
static int wait_set(volatile uint32_t *a, int priv, double *ms)
{
    struct timespec to = { 2, 0 };
    double t0 = now_ms();
    int op = priv ? FUTEX_WAIT_PRIVATE : FUTEX_WAIT;

    while (*a == 0) {
        long r = fx((uint32_t *)a, op, 0, &to);
        if (r < 0 && errno == ETIMEDOUT) {
            *ms = now_ms() - t0;
            return *a != 0 ? 1 : 2;
        }
    }
    *ms = now_ms() - t0;
    return 0;
}

struct res { int ok, lost, never; double maxms; };
static void note(struct res *r, int rc, double ms) { if (rc == 0) r->ok++; else if (rc == 1) r->lost++; else r->never++; if (ms > r->maxms) r->maxms = ms; }
static void print(const char *name, int rounds, const struct res *r) { printf("%s\t%d\t%d\t%d\t%.1f\n", name, rounds, r->ok, r->lost + r->never, r->maxms); fflush(stdout); }

static int procs_variant(const char *name, int rounds, int memfd)
{
    struct res r = { 0, 0, 0, 0 };
    uint32_t *w;
    int fd = -1, k;

    if (memfd) {
        fd = syscall(SYS_memfd_create, "futexword", 0);
        if (fd < 0 || ftruncate(fd, 4096)) { printf("%s\tmemfd_create/ftruncate failed errno=%d\n", name, errno); return 1; }
        w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    } else {
        w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    }
    if (w == MAP_FAILED) { printf("%s\tmmap failed errno=%d\n", name, errno); return 1; }
    for (k = 0; k < rounds; k++) {
        pid_t p;
        int st = 0;

        *w = 0;
        p = fork();
        if (p == 0) {                                   /* waiter */
            double ms; int rc = wait_set(w, 0, &ms);
            _exit(rc == 0 ? 0 : rc == 1 ? 10 : 11);
        }
        usleep(1000 + (k % 7) * 1500);                  /* the waiter is in FUTEX_WAIT in most rounds, racing it in some */
        *w = 1;
        (void)fx(w, FUTEX_WAKE, 1, NULL);
        waitpid(p, &st, 0);
        if (WIFEXITED(st)) note(&r, WEXITSTATUS(st) == 0 ? 0 : WEXITSTATUS(st) == 10 ? 1 : 2, 0);
    }
    print(name, rounds, &r);
    return r.lost + r.never != 0;
}

static uint32_t tw;
static void *thr_waiter(void *a) { double ms; (void)a; int rc = wait_set(&tw, 1, &ms); return (void *)(long)(rc ? rc : 0); }
static int threads_variant(int rounds)
{
    struct res r = { 0, 0, 0, 0 };
    for (int k = 0; k < rounds; k++) {
        pthread_t th; void *rv; double t0;
        tw = 0;
        pthread_create(&th, NULL, thr_waiter, NULL);
        usleep((k % 5) * 700);
        t0 = now_ms();
        __atomic_store_n(&tw, 1, __ATOMIC_SEQ_CST);
        (void)fx(&tw, FUTEX_WAKE_PRIVATE, 1, NULL);
        pthread_join(th, &rv);
        note(&r, (int)(long)rv, now_ms() - t0);
    }
    print("private_threads", rounds, &r);
    return r.lost + r.never != 0;
}

static int pingpong_variant(int rounds)
{
    struct res r = { 0, 0, 0, 0 };
    int fd = syscall(SYS_memfd_create, "pp", 0);
    volatile uint32_t *w;
    pid_t p;
    int n = rounds * 4, k;

    if (fd < 0 || ftruncate(fd, 4096)) return 1;
    w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    w[0] = 0; w[1] = 0;                                   /* w[0]: parent -> child token, w[1]: child -> parent token */
    p = fork();
    if (p == 0) {
        for (k = 0; k < n; k++) {
            double ms; int rc = wait_set(&w[0], 0, &ms);
            if (rc) _exit(rc == 1 ? 10 : 11);
            w[0] = 0; w[1] = 1; (void)fx((uint32_t *)&w[1], FUTEX_WAKE, 1, NULL);
        }
        _exit(0);
    }
    for (k = 0; k < n; k++) {
        double ms; int rc;
        w[0] = 1; (void)fx((uint32_t *)&w[0], FUTEX_WAKE, 1, NULL);
        rc = wait_set(&w[1], 0, &ms);
        note(&r, rc, ms);
        if (rc) break;
        w[1] = 0;
    }
    { int st = 0; if (r.lost + r.never) kill(p, 9); waitpid(p, &st, 0); }
    print("memfd_pingpong_procs", n, &r);
    return r.lost + r.never != 0;
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 300, bad = 0;

    printf("variant\trounds\tok\tlost\tmax_wait_ms\n");
    bad |= procs_variant("shared_memfd_procs", rounds, 1);
    bad |= procs_variant("shared_anon_procs", rounds, 0);
    bad |= threads_variant(rounds);
    bad |= pingpong_variant(rounds);
    return bad;
}
