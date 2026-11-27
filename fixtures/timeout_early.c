/* timeout_early.c: a timed wait must never return (with a timeout result) BEFORE its timeout elapsed.  Measures elapsed on CLOCK_MONOTONIC_RAW around
 * futex WAIT/WAIT_BITSET (relative + absolute on MONOTONIC and REALTIME), nanosleep, clock_nanosleep (REL/ABS, MONOTONIC/REALTIME), poll, ppoll, select, epoll_wait,
 * pthread_cond_timedwait.  Early = elapsed < requested - tol (tol 20 us for rounding).  usage: timeout_early [samples=100] [busy_threads=0] ; exit 1 if any early. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
static uint64_t ns(clockid_t c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static volatile int stop;
static void *busy(void *a) { (void)a; volatile unsigned long x = 0; while (!stop) x++; return 0; }
static struct timespec ts_of(uint64_t n) { struct timespec t = { n / 1000000000ull, n % 1000000000ull }; return t; }
int main(int argc, char **argv)
{
    int samples = argc > 1 ? atoi(argv[1]) : 100, nb = argc > 2 ? atoi(argv[2]) : 0, i, k, early_total = 0;
    pthread_t th[32]; for (i = 0; i < nb; i++) pthread_create(&th[i], 0, busy, 0);
    static const uint64_t durs[] = { 100000, 1000000, 5000000, 50000000 };
    static const char *names[] = { "futex_wait rel", "futex_wait_bitset abs MONO", "futex_wait_bitset abs REAL", "nanosleep", "clock_nanosleep rel", "clock_nanosleep abs MONO", "clock_nanosleep abs REAL", "poll", "ppoll", "select", "epoll_wait(ms)", "cond_timedwait REAL", "cond_timedwait MONO" };
    enum { NN = 13 };
    int pfd[2]; if (pipe(pfd)) return 2; int ep = epoll_create1(0); struct epoll_event ev = { .events = EPOLLIN }; epoll_ctl(ep, EPOLL_CTL_ADD, pfd[0], &ev);
    uint32_t fx = 0; pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; pthread_cond_t cr = PTHREAD_COND_INITIALIZER, cm;
    pthread_condattr_t ca; pthread_condattr_init(&ca); pthread_condattr_setclock(&ca, CLOCK_MONOTONIC); pthread_cond_init(&cm, &ca);
    for (int n = 0; n < NN; n++) for (k = 0; k < 4; k++) {
        uint64_t d = durs[k], minr = ~0ull; int early = 0, done = 0;
        if ((n == 10) && d < 1000000) continue;
        for (i = 0; i < samples; i++) {
            uint64_t t0 = ns(CLOCK_MONOTONIC_RAW); struct timespec t = ts_of(d); int r = 0; long res = 0;
            switch (n) {
            case 0: res = syscall(SYS_futex, &fx, FUTEX_WAIT_PRIVATE, 0, &t, 0, 0); break;
            case 1: { struct timespec a = ts_of(ns(CLOCK_MONOTONIC) + d); res = syscall(SYS_futex, &fx, FUTEX_WAIT_BITSET_PRIVATE, 0, &a, 0, FUTEX_BITSET_MATCH_ANY); break; }
            case 2: { struct timespec a = ts_of(ns(CLOCK_REALTIME) + d); res = syscall(SYS_futex, &fx, FUTEX_WAIT_BITSET_PRIVATE | FUTEX_CLOCK_REALTIME, 0, &a, 0, FUTEX_BITSET_MATCH_ANY); break; }
            case 3: nanosleep(&t, 0); break;
            case 4: clock_nanosleep(CLOCK_MONOTONIC, 0, &t, 0); break;
            case 5: { struct timespec a = ts_of(ns(CLOCK_MONOTONIC) + d); clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &a, 0); break; }
            case 6: { struct timespec a = ts_of(ns(CLOCK_REALTIME) + d); clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &a, 0); break; }
            case 7: { struct pollfd p = { pfd[0], POLLIN, 0 }; poll(&p, 1, (int)((d + 999999) / 1000000)); if (d < 1000000) { /* ms granularity: requested rounds up to 1 ms */ } break; }
            case 8: { struct pollfd p = { pfd[0], POLLIN, 0 }; ppoll(&p, 1, &t, 0); break; }
            case 9: { fd_set s; FD_ZERO(&s); FD_SET(pfd[0], &s); struct timeval tv = { d / 1000000000ull, (d % 1000000000ull) / 1000 }; select(pfd[0] + 1, &s, 0, 0, &tv); break; }
            case 10: { struct epoll_event e; epoll_wait(ep, &e, 1, (int)(d / 1000000)); break; }
            case 11: { struct timespec a = ts_of(ns(CLOCK_REALTIME) + d); pthread_mutex_lock(&mu); r = pthread_cond_timedwait(&cr, &mu, &a); pthread_mutex_unlock(&mu); break; }
            case 12: { struct timespec a = ts_of(ns(CLOCK_MONOTONIC) + d); pthread_mutex_lock(&mu); r = pthread_cond_timedwait(&cm, &mu, &a); pthread_mutex_unlock(&mu); break; }
            }
            (void)r; (void)res;
            uint64_t el = ns(CLOCK_MONOTONIC_RAW) - t0, req = d;
            if (n == 7) req = ((d + 999999) / 1000000) * 1000000;
            if (n == 10) req = (d / 1000000) * 1000000;
            if (el + 20000 < req) { early++; if (el < minr) minr = el; }
            done++;
        }
        if (early) { printf("EARLY %-28s req %9llu ns: %d/%d returned early, min elapsed %llu ns\n", names[n], (unsigned long long)d, early, done, (unsigned long long)minr); early_total += early; }
    }
    stop = 1; for (i = 0; i < nb; i++) pthread_join(th[i], 0);
    printf("timeout_early %s (%d early)\n", early_total ? "FAIL" : "ok", early_total);
    return early_total ? 1 : 0;
}
