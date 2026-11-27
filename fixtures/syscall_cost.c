/*
 * syscall_cost.c - median/p90 cost (ns, TSC bracketed) of the syscalls a graphics workload makes at a high rate, so LKL can be compared with a native Linux kernel on the same image:
 *   getpid            the null syscall
 *   setitimer_far     setitimer(ITIMER_REAL) arming a timer 50 ms ahead (later than the next tick: no clock-event reprogramming)
 *   setitimer_near    setitimer arming 400 us ahead (earlier than the next tick: the clock event must be reprogrammed)
 *   setitimer_off     setitimer disarm
 *   socket_wake       write 1 byte to a socketpair whose peer thread is blocked in read (the wake of a sleeping peer inside the syscall), then the peer's read returns
 *   recv_ready        recvmsg of a byte that is already queued
 *   futex_wake_nowait FUTEX_WAKE with no waiter
 * usage: syscall_cost [iterations=20000]   gcc -O2 -static -pthread; prints one JSON line (ns).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>
#include <linux/futex.h>

static inline uint64_t tsc(void) { unsigned lo, hi; __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi) :: "ecx"); return ((uint64_t)hi << 32) | lo; }
static double ticks_per_ns;
static int cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static void report(const char *name, uint64_t *v, int n, int last)
{
    qsort(v, n, sizeof(*v), cmp);
    printf("\"%s\":{\"p50\":%.0f,\"p90\":%.0f,\"min\":%.0f}%s", name, v[n / 2] / ticks_per_ns, v[n * 9 / 10] / ticks_per_ns, v[0] / ticks_per_ns, last ? "" : ",");
}
static void onalrm(int s) { (void)s; }
static int sv[2];
static void *peer(void *arg)
{
    char c; int n = *(int *)arg;
    for (int i = 0; i < n; i++) { if (read(sv[1], &c, 1) != 1) break; if (write(sv[1], &c, 1) != 1) break; }
    return NULL;
}

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 20000;
    uint64_t *v = malloc(sizeof(*v) * n);
    struct timespec a, b; uint64_t t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &a); t0 = tsc(); usleep(200000); t1 = tsc(); clock_gettime(CLOCK_MONOTONIC, &b);
    ticks_per_ns = (double)(t1 - t0) / ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec));
    signal(SIGALRM, onalrm);
    printf("{\"probe\":\"syscall_cost\",\"n\":%d,\"tsc_ghz\":%.3f,", n, ticks_per_ns);
    for (int i = 0; i < n; i++) { t0 = tsc(); syscall(SYS_getpid); t1 = tsc(); v[i] = t1 - t0; }
    report("getpid", v, n, 0);
    struct itimerval far = { {0, 0}, {0, 50000} }, near = { {0, 0}, {0, 400} }, off = { {0, 0}, {0, 0} };
    for (int i = 0; i < n; i++) { t0 = tsc(); setitimer(ITIMER_REAL, &far, NULL); t1 = tsc(); v[i] = t1 - t0; }
    report("setitimer_far", v, n, 0);
    setitimer(ITIMER_REAL, &off, NULL);
    for (int i = 0; i < n; i++) { t0 = tsc(); setitimer(ITIMER_REAL, &near, NULL); t1 = tsc(); v[i] = t1 - t0; }
    report("setitimer_near", v, n, 0);
    for (int i = 0; i < n; i++) { setitimer(ITIMER_REAL, &far, NULL); t0 = tsc(); setitimer(ITIMER_REAL, &off, NULL); t1 = tsc(); v[i] = t1 - t0; }
    report("setitimer_off", v, n, 0);
    int rounds = n / 4; char c = 'x';
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pthread_t th; pthread_create(&th, NULL, peer, &rounds);
    for (int i = 0; i < rounds; i++) {
        usleep(50);                                     /* let the peer block in read() */
        t0 = tsc(); if (write(sv[0], &c, 1) != 1) return 1; t1 = tsc(); v[i] = t1 - t0;
        if (read(sv[0], &c, 1) != 1) return 1;
    }
    pthread_join(th, NULL);
    report("socket_wake_write", v, rounds, 0);
    int sp[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sp);
    for (int i = 0; i < n; i++) {
        if (write(sp[0], &c, 1) != 1) return 1;
        t0 = tsc(); if (read(sp[1], &c, 1) != 1) return 1; t1 = tsc(); v[i] = t1 - t0;
    }
    report("read_ready", v, n, 0);
    uint32_t fx = 0;
    for (int i = 0; i < n; i++) { t0 = tsc(); syscall(SYS_futex, &fx, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); t1 = tsc(); v[i] = t1 - t0; }
    report("futex_wake_nowait", v, n, 1);
    printf("}\n");
    return 0;
}
