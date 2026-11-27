/*
 * wake_stress.c - a lost-wakeup detector for the guest's blocking primitives: many threads ping-pong tokens through pipes, eventfds, socketpairs
 * (poll/epoll), futexes, timerfds and condition variables.  Every wait has a deadline (3 s); a token that is not answered in time is a lost wake
 * (the partner was signalled but the waiter never ran) and is counted and reported with the primitive and the thread.  Expected: "wake_stress: ok" and exit 0.
 * Written for the Wine milestone's intermittent Firefox shutdown hang (an extension-startup promise never resolved): the question is whether the core/kernel
 * ever loses a wake that a native kernel would deliver.
 *
 *   gcc -O2 -pthread -o wake_stress wake_stress.c && ./wake_stress [seconds] [pairs] [kind-mask] [stall-limit-ms]   (FreeBSD control: cc -O2 -pthread ... ; ./wake_stress 60 2 0x55)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/epoll.h>
#else   /* FreeBSD control run: primitive 1 (eventfd+epoll) is not run; stubs keep the file compiling */
struct epoll_event { unsigned events; union { int fd; } data; };
#define EPOLLIN 1
#define EPOLL_CTL_ADD 1
static int epoll_create1(int f) { (void)f; return -1; }
static int epoll_ctl(int e, int o, int fd, struct epoll_event *ev) { (void)e; (void)o; (void)fd; (void)ev; return -1; }
static int epoll_wait(int e, struct epoll_event *ev, int n, int ms) { (void)e; (void)ev; (void)n; (void)ms; return -1; }
#endif
#include <sys/eventfd.h>
#include <sys/socket.h>
#ifdef __linux__
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <linux/futex.h>
#define HAVE_FUTEX 1
#else
#include <sys/syscall.h>
#include <sys/param.h>
#include <sys/thr.h>
#include <sys/timerfd.h>
#endif

static long deadline_ms = 3000;     /* an answer later than this is a STALL (reported, with the worst latency); argv[4] */
#define DEADLINE_MS deadline_ms
#define HARD_MS 20000           /* no answer at all by this time is a LOST wakeup */
static volatile int stop;
static volatile long lost[8], late[8], rounds[8], worst_ms[8];
static const char *names[8] = { "pipe+poll", "eventfd+epoll", "socketpair+poll", "futex", "condvar", "timerfd+poll", "pipe+blocking-read", "nanosleep+futex" };

static long ms_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
/* Every wait is made in 100 ms slices that end early when the run is over (`stop`): a ping whose partner exited at the end of the run is not a lost wakeup. */
#define SLICE_MS 100
static int ep_wait_(int ep, struct epoll_event *ev, int ms)
{
    long end = ms_now() + ms;
    for (;;) {
        long left = end - ms_now();
        int r;
        if (left <= 0) return 0;
        r = epoll_wait(ep, ev, 1, left < 100 ? (int)left : 100);
        if (r != 0) return r;
        if (stop) return -2;
    }
}
static int wait_fd(int fd, int ms)
{
    struct pollfd p = { fd, POLLIN, 0 };
    long end = ms_now() + ms;
    for (;;) {
        long left = end - ms_now();
        int r;
        if (left <= 0) return 0;
        r = poll(&p, 1, left < SLICE_MS ? (int)left : SLICE_MS);
        if (r != 0) return r;
        if (stop) return -2;
    }
}

struct pair { volatile long since; volatile int flagged, ping_tid, pong_tid; int idx; uint32_t ack_seen, req_seen; int kind; int a[2], b[2]; int efd[2]; volatile uint32_t fut[2]; pthread_mutex_t mu; pthread_cond_t cv[2]; volatile int flag[2]; };

#ifdef HAVE_FUTEX
static long futex(volatile uint32_t *u, int op, uint32_t v, const struct timespec *ts) { return syscall(SYS_futex, u, op, v, ts, NULL, 0); }
static long gettid_(void) { return syscall(SYS_gettid); }
#else   /* FreeBSD control run: the futex kinds (3, 7) are skipped; same code otherwise */
static long futex(volatile uint32_t *u, int op, uint32_t v, const struct timespec *ts) { (void)u; (void)op; (void)v; (void)ts; return -1; }
static long gettid_(void) { long t; thr_self(&t); return t; }
#define FUTEX_WAIT_PRIVATE 0
#define FUTEX_WAKE_PRIVATE 1
#endif

static int fut_wait(volatile uint32_t *u, uint32_t old, int ms)   /* returns 1 when *u != old before the deadline */
{
    long end = ms_now() + ms;
    while (*u == old) {
        long left = end - ms_now();
        struct timespec ts;
        if (left <= 0) return 0;
        if (stop) return -1;
        if (left > 100) left = 100;
        ts.tv_sec = left / 1000; ts.tv_nsec = (left % 1000) * 1000000L;
        futex(u, FUTEX_WAIT_PRIVATE, old, &ts);
    }
    return 1;
}

/* side 0 sends token n and waits for the answer; side 1 answers.  `who` selects the role. */
static void *role(void *arg)
{
    struct pair *p = ((void **)arg)[0];
    int who = (int)(intptr_t)((void **)arg)[1];
    uint8_t b = 0;
    uint64_t one = 1, v;
    int k = p->kind;
    long n = 0;
    struct epoll_event ev;
    int ep = -1, tfd = -1;

    if (who == 0) p->ping_tid = (int)gettid_(); else p->pong_tid = (int)gettid_();

    if (k == 1) { ep = epoll_create1(0); ev.events = EPOLLIN; ev.data.fd = p->efd[who]; epoll_ctl(ep, EPOLL_CTL_ADD, p->efd[who], &ev); }
    if (k == 5) { tfd = timerfd_create(CLOCK_MONOTONIC, 0); }
    while (!stop) {
        int ok = 1;
        long t_start = ms_now();
        if (who == 0) {                                   /* ping */
            p->since = t_start;
            switch (k) {
            case 0: if (write(p->a[1], &b, 1) != 1) return NULL; ok = wait_fd(p->b[0], HARD_MS) > 0 && read(p->b[0], &b, 1) == 1; break;
            case 1: if (write(p->efd[1], &one, 8) != 8) return NULL; ok = ep_wait_(ep, &ev, HARD_MS) > 0 && read(p->efd[0], &v, 8) == 8; break;
            case 2: if (send(p->a[0], &b, 1, 0) != 1) return NULL; ok = wait_fd(p->a[0], HARD_MS) > 0 && recv(p->a[0], &b, 1, 0) == 1; break;
            case 3: p->fut[1]++; futex(&p->fut[1], FUTEX_WAKE_PRIVATE, 1, NULL); ok = fut_wait(&p->fut[0], p->ack_seen, HARD_MS); if (ok > 0) p->ack_seen = p->fut[0]; break;
            case 4: pthread_mutex_lock(&p->mu); p->flag[1] = 1; pthread_cond_signal(&p->cv[1]);
                    { long cend = ms_now() + HARD_MS;
                      while (!p->flag[0] && ok && !stop) {
                          struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 100000000L; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                          pthread_cond_timedwait(&p->cv[0], &p->mu, &ts);
                          if (!p->flag[0] && ms_now() > cend) ok = 0;
                      }
                      if (!p->flag[0] && stop) ok = -1;
                      p->flag[0] = 0; }
                    pthread_mutex_unlock(&p->mu); break;
            case 5: { struct itimerspec its = { { 0, 0 }, { 0, 500000 } }; timerfd_settime(tfd, 0, &its, NULL); ok = wait_fd(tfd, HARD_MS) > 0 && read(tfd, &v, 8) == 8; } break;
            case 6: if (write(p->a[1], &b, 1) != 1) return NULL; { long t0 = ms_now(); if (read(p->b[0], &b, 1) != 1) return NULL; ok = 1; (void)t0; } break;
            case 7: { struct timespec ts = { 0, 200000 }; nanosleep(&ts, NULL); p->fut[1]++; futex(&p->fut[1], FUTEX_WAKE_PRIVATE, 1, NULL); ok = fut_wait(&p->fut[0], p->ack_seen, HARD_MS); if (ok > 0) p->ack_seen = p->fut[0]; } break;
            }
            p->since = 0;
            { long dt = ms_now() - t_start;
              if (dt > worst_ms[k]) worst_ms[k] = dt;
              if (ok == 0 && !stop) { lost[k]++; if (lost[k] > 3) { stop = 1; return NULL; } }
              else if (ok > 0 && !stop && dt > DEADLINE_MS) late[k]++; }
            if (ok > 0) { rounds[k]++; n++; }
        } else {                                          /* pong */
            switch (k) {
            case 0: if (wait_fd(p->a[0], 500) > 0 && read(p->a[0], &b, 1) == 1 && write(p->b[1], &b, 1) != 1) return NULL; break;
            case 1: if (epoll_wait(ep, &ev, 1, 500) > 0 && read(p->efd[1], &v, 8) == 8 && write(p->efd[0], &one, 8) != 8) return NULL; break;
            case 2: if (wait_fd(p->a[1], 500) > 0 && recv(p->a[1], &b, 1, 0) == 1 && send(p->a[1], &b, 1, 0) != 1) return NULL; break;
            case 3: case 7: if (fut_wait(&p->fut[1], p->req_seen, 500) > 0) { p->req_seen = p->fut[1]; p->fut[0]++; futex(&p->fut[0], FUTEX_WAKE_PRIVATE, 1, NULL); } break;
            case 4: pthread_mutex_lock(&p->mu);
                    { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 500000000L; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                      while (!p->flag[1] && !stop) if (pthread_cond_timedwait(&p->cv[1], &p->mu, &ts) != 0) break; }
                    if (p->flag[1]) { p->flag[1] = 0; p->flag[0] = 1; pthread_cond_signal(&p->cv[0]); }
                    pthread_mutex_unlock(&p->mu); break;
            case 5: usleep(1000); break;
            case 6: if (wait_fd(p->a[0], 500) > 0 && read(p->a[0], &b, 1) == 1 && write(p->b[1], &b, 1) != 1) return NULL; break;
            }
            if (k == 5 && stop) break;
        }
    }
    (void)n;
    return NULL;
}


#define SOFT_MS 2000            /* a pair waiting longer than this raises the flag file (see below) */
static struct pair *g_ps; static int g_np;
/* Stall flag: when a ping has waited SOFT_MS the watchdog writes /tmp/stall-flag (kind, pair, tids, futex addresses/values, pid) and prints it, so an
 * external watcher can capture the core/guest state WHILE the pair is still stuck (the wait itself keeps going up to HARD_MS). */
static void *watchdog(void *arg)
{
    (void)arg;
    while (!stop) {
        int i;
        for (i = 0; i < g_np; i++) {
            struct pair *p = &g_ps[i];
            long since = p->since;
            if (since && !p->flagged && ms_now() - since > SOFT_MS) {
                char b[512];
                int n;
                FILE *f;
                time_t wall_s; long wall_ms;
                p->flagged = 1;
                { struct timespec w; clock_gettime(CLOCK_REALTIME, &w); wall_s = w.tv_sec; wall_ms = w.tv_nsec / 1000000; }
                n = snprintf(b, sizeof(b), "wall=%ld.%03ld pid=%d kind=%s pair=%d ping_tid=%d pong_tid=%d waited_ms=%ld fut0=%p(=%u) fut1=%p(=%u) ack_seen=%u req_seen=%u\n",
                    (long)wall_s, (long)wall_ms, (int)getpid(), names[p->kind], p->idx, p->ping_tid, p->pong_tid, ms_now() - since, (void *)&p->fut[0], p->fut[0], (void *)&p->fut[1], p->fut[1], p->ack_seen, p->req_seen);
                (void)!write(2, b, (size_t)n);
                f = fopen("/tmp/stall-flag.tmp", "w"); if (f) { fputs(b, f); fclose(f); rename("/tmp/stall-flag.tmp", "/tmp/stall-flag"); }
            }
        }
        usleep(50000);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 30, npair = argc > 2 ? atoi(argv[2]) : 2;
    unsigned kinds = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : 0xffu;
    if (argc > 4) deadline_ms = atol(argv[4]);     /* bit k = run primitive k (FreeBSD control run: 0x55) */
    int k, i, total = 0, bad = 0;
    struct pair *ps = calloc(8 * (size_t)npair, sizeof(*ps));
    pthread_t *th = calloc(16 * (size_t)npair, sizeof(*th));
    void *args[16 * npair][2];
    long end;
    int nth = 0;
    pthread_t wd;

    for (k = 0; k < 8; k++)
        for (i = 0; i < npair; i++) {
            struct pair *p = &ps[k * npair + i];
            if (!(kinds & (1u << k))) continue;
            p->kind = k; p->idx = k * npair + i;
            if (pipe(p->a) || pipe(p->b)) { perror("pipe"); return 1; }
            p->efd[0] = eventfd(0, 0); p->efd[1] = eventfd(0, 0);
            pthread_mutex_init(&p->mu, NULL); pthread_cond_init(&p->cv[0], NULL); pthread_cond_init(&p->cv[1], NULL);
            if (k == 2) { int sv[2]; if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { perror("socketpair"); return 1; } p->a[0] = sv[0]; p->a[1] = sv[1]; }
            if (k == 0 || k == 6) { /* pong reads a[0] and answers on b[1]; ping writes a[1], reads b[0] */ }
            for (int who = 0; who < 2; who++) {
                args[nth][0] = p; args[nth][1] = (void *)(intptr_t)who;
                pthread_create(&th[nth], NULL, role, args[nth]); nth++;
            }
        }
    g_ps = ps; g_np = 8 * npair;
    pthread_create(&wd, NULL, watchdog, NULL);
    end = ms_now() + secs * 1000L;
    while (ms_now() < end && !stop) usleep(100000);
    stop = 1;
    for (i = 0; i < 8 * npair; i++)             /* release a blocking-read ping whose partner already left */
        if (ps[i].kind == 6 && (kinds & (1u << 6))) (void)!write(ps[i].b[1], "x", 1);
    for (i = 0; i < nth; i++) pthread_join(th[i], NULL);
    pthread_join(wd, NULL);
    for (k = 0; k < 8; k++) { printf("%-20s rounds %8ld lost %ld stalled(>%ldms) %ld worst %ld ms\n", names[k], rounds[k], lost[k], DEADLINE_MS, late[k], worst_ms[k]); total += lost[k] + late[k]; if (lost[k] || late[k]) bad++; }
    if (total) { printf("wake_stress: FAIL %d lost or stalled (>%ld ms) wakeups in %d primitives\n", total, DEADLINE_MS, bad); return 1; }
    puts("wake_stress: ok");
    return 0;
}
