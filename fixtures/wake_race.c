/*
 * wake_race.c - lost / late wakeups between threads and processes on several CPUs (native Linux must be clean).
 *
 *   usage: wake_race [mode ...] [-n ITER] [-t SECONDS_PER_MODE]     modes (default = all):
 *     futex      two threads ping-pong through FUTEX_WAIT/FUTEX_WAKE on two words (waker and waiter on different CPUs)
 *     futex_pi   FUTEX_LOCK_PI / UNLOCK_PI handoff between two threads (contended)
 *     futex_rq   FUTEX_CMP_REQUEUE: N waiters on A moved to B, woken from B
 *     pipe       two PROCESSES ping-pong one byte over two pipes
 *     eventfd    two processes over two eventfds
 *     sockpair   two processes over an AF_UNIX socketpair
 *     tcp        two processes over a loopback TCP pair (TCP_NODELAY)
 *     epoll_lt   epoll level-triggered; the consumer toggles EPOLL_CTL_MOD between 0 and EPOLLIN while a producer PROCESS writes from another CPU
 *     epoll_ctl  consumer ADD/DEL/ADD the fd while the producer writes (registration vs wakeup race)
 *     poll       poll()/select() on the same pipes, producer process on another CPU
 *   Every wait has a deadline (DEADLINE_MS): a wakeup that did not arrive while the peer's event had already happened (data pending, flag set) is a LOST WAKEUP and is
 *   counted and reported with the iteration number; max/p99 latency of the handoff is printed.  Exit 0 = no lost wakeup in any mode.
 *   gcc -O2 -pthread -o wake_race wake_race.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEADLINE_MS 3000
#pragma GCC diagnostic ignored "-Wunused-result"
static long iters = 20000;
static double secs = 0;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static long futex(uint32_t *a, int op, uint32_t v, const struct timespec *to, uint32_t *b, uint32_t v3)
{
    return syscall(SYS_futex, a, op, v, to, b, v3);
}
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

struct stat_ { double *lat; long n, cap, lost; };
static void st_init(struct stat_ *s, long cap) { s->lat = malloc(sizeof(double) * cap); s->n = 0; s->cap = cap; s->lost = 0; }
static void st_add(struct stat_ *s, double l) { if (s->n < s->cap) s->lat[s->n++] = l; }
static int report(const char *mode, struct stat_ *s, long done)
{
    double mx = 0, p99 = 0, p50 = 0;
    long slow = 0, i;
    for (i = 0; i < s->n; i++) if (s->lat[i] > 0.020) slow++;      /* a handoff that took > 20 ms: a late wakeup even when nothing was lost */
    if (s->n) {
        qsort(s->lat, s->n, sizeof(double), cmpd);
        p50 = s->lat[s->n / 2]; p99 = s->lat[(long)(s->n * 0.99)]; mx = s->lat[s->n - 1];
    }
    printf("%-10s %-4s  %ld round trips, lost wakeups %ld, handoff p50 %.0f us p99 %.0f us max %.0f us, >20ms %ld\n", mode, s->lost ? "FAIL" : "ok", done, s->lost, p50 * 1e6, p99 * 1e6, mx * 1e6, slow);
    fflush(stdout);
    return s->lost != 0;
}

/* ---------------- futex ---------------- */
static uint32_t fx[2], fx_stop;
static long fx_lost;
static struct stat_ fx_st;
static void ms_to_ts(struct timespec *ts, int ms) { ts->tv_sec = ms / 1000; ts->tv_nsec = (ms % 1000) * 1000000L; }

static void *fx_peer(void *arg)
{
    (void)arg;
    for (;;) {
        /* wait for fx[0] == 1, then answer with fx[1] = 1 */
        while (__atomic_load_n(&fx[0], __ATOMIC_ACQUIRE) == 0) {
            struct timespec to; ms_to_ts(&to, DEADLINE_MS);
            long r = futex(&fx[0], FUTEX_WAIT, 0, &to, NULL, 0);
            if (r == -1 && errno == ETIMEDOUT && __atomic_load_n(&fx[0], __ATOMIC_ACQUIRE) != 0) { __atomic_add_fetch(&fx_lost, 1, __ATOMIC_RELAXED); }
            if (__atomic_load_n(&fx_stop, __ATOMIC_ACQUIRE)) return NULL;
            if (r == -1 && errno == ETIMEDOUT) { if (__atomic_load_n(&fx_stop, __ATOMIC_ACQUIRE)) return NULL; }
        }
        __atomic_store_n(&fx[0], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&fx[1], 1, __ATOMIC_RELEASE);
        futex(&fx[1], FUTEX_WAKE, 1, NULL, NULL, 0);
    }
}

static int run_futex(void)
{
    pthread_t t;
    long i;
    double t0 = now();
    st_init(&fx_st, iters);
    fx[0] = fx[1] = 0; fx_stop = 0; fx_lost = 0;
    pthread_create(&t, NULL, fx_peer, NULL);
    for (i = 0; i < iters && (!secs || now() - t0 < secs); i++) {
        double a = now();
        __atomic_store_n(&fx[0], 1, __ATOMIC_RELEASE);
        futex(&fx[0], FUTEX_WAKE, 1, NULL, NULL, 0);
        while (__atomic_load_n(&fx[1], __ATOMIC_ACQUIRE) == 0) {
            struct timespec to; ms_to_ts(&to, DEADLINE_MS);
            long r = futex(&fx[1], FUTEX_WAIT, 0, &to, NULL, 0);
            if (r == -1 && errno == ETIMEDOUT) {
                if (__atomic_load_n(&fx[1], __ATOMIC_ACQUIRE) != 0) fx_st.lost++;      /* the flag IS set: the wake was lost */
                else { fx_st.lost++; printf("futex      stuck: no answer at iteration %ld\n", i); goto out; }
            }
        }
        __atomic_store_n(&fx[1], 0, __ATOMIC_RELEASE);
        st_add(&fx_st, now() - a);
    }
out:
    __atomic_store_n(&fx_stop, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&fx[0], 1, __ATOMIC_RELEASE); futex(&fx[0], FUTEX_WAKE, 1, NULL, NULL, 0);
    pthread_join(t, NULL);
    fx_st.lost += fx_lost;
    return report("futex", &fx_st, i);
}

/* ---------------- PI futex: contended lock handoff ---------------- */
static uint32_t pi_lock; static long pi_count, pi_stop;
static void *pi_thread(void *arg)
{
    (void)arg;
    uint32_t tid = (uint32_t)syscall(SYS_gettid);
    while (!__atomic_load_n(&pi_stop, __ATOMIC_ACQUIRE)) {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&pi_lock, &expected, tid, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            struct timespec to; ms_to_ts(&to, DEADLINE_MS);
            struct timespec abs; clock_gettime(CLOCK_REALTIME, &abs); abs.tv_sec += to.tv_sec;
            long r = futex(&pi_lock, FUTEX_LOCK_PI, 0, &abs, NULL, 0);
            if (r == -1 && errno == ETIMEDOUT) {
                /* 3 s without the lock: lost only if the lock is FREE now (a woken waiter would have taken it); a still-held lock is starvation, not a lost wake */
                if ((__atomic_load_n(&pi_lock, __ATOMIC_ACQUIRE) & 0x3fffffffu) == 0) { __atomic_add_fetch(&pi_stop, 2, __ATOMIC_RELAXED); return (void *)1; }
                continue;
            }
        }
        pi_count++;
        for (volatile int k = 0; k < 200; k++) ;
        expected = tid;
        if (!__atomic_compare_exchange_n(&pi_lock, &expected, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            futex(&pi_lock, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
    }
    return NULL;
}
static int run_futex_pi(void)
{
    pthread_t t[4]; void *rv[4] = { 0 };
    int i, bad = 0;
    double t0 = now();
    pi_lock = 0; pi_count = 0; pi_stop = 0;
    for (i = 0; i < 4; i++) pthread_create(&t[i], NULL, pi_thread, NULL);
    while (now() - t0 < (secs ? secs : 3) && !__atomic_load_n(&pi_stop, __ATOMIC_ACQUIRE)) usleep(50000);
    __atomic_add_fetch(&pi_stop, 1, __ATOMIC_RELEASE);
    for (i = 0; i < 4; i++) { pthread_join(t[i], &rv[i]); if (rv[i]) bad++; }
    printf("%-10s %-4s  %ld critical sections by 4 threads, %d threads left waiting in LOCK_PI on a FREE lock for %d ms (lost wake)\n", "futex_pi", bad ? "FAIL" : "ok", pi_count, bad, DEADLINE_MS);
    fflush(stdout);
    return bad != 0;
}

/* ---------------- requeue ---------------- */
static uint32_t rq_a, rq_b; static int rq_woken[8];
static void *rq_waiter(void *arg)
{
    long id = (long)arg;
    struct timespec to; ms_to_ts(&to, DEADLINE_MS);
    long r = futex(&rq_a, FUTEX_WAIT, 0, &to, NULL, 0);
    rq_woken[id] = (r == 0 || errno == EAGAIN) ? 1 : (errno == ETIMEDOUT ? -1 : 0);
    return NULL;
}
static int run_futex_rq(void)
{
    int rounds = (int)(iters / 400 + 5), r, i, lost = 0;
    for (r = 0; r < rounds; r++) {
        pthread_t t[8];
        rq_a = 0; rq_b = 0; memset(rq_woken, 0, sizeof rq_woken);
        for (i = 0; i < 8; i++) pthread_create(&t[i], NULL, rq_waiter, (void *)(long)i);
        usleep(20000);
        /* wake 1 on A, requeue the other 7 to B, then wake them all from B */
        long n = futex(&rq_a, FUTEX_CMP_REQUEUE, 1, (const struct timespec *)(long)7, &rq_b, 0);
        (void)n;
        futex(&rq_b, FUTEX_WAKE, 7, NULL, NULL, 0);
        for (i = 0; i < 8; i++) pthread_join(t[i], NULL);
        for (i = 0; i < 8; i++) if (rq_woken[i] != 1) { lost++; printf("futex_rq   round %d waiter %d state %d (not woken)\n", r, i, rq_woken[i]); }
    }
    printf("%-10s %-4s  %d rounds x 8 waiters, %d not woken\n", "futex_rq", lost ? "FAIL" : "ok", rounds, lost);
    fflush(stdout);
    return lost != 0;
}

/* ---------------- process ping-pong over an fd pair ---------------- */
enum kind { K_PIPE, K_EVENTFD, K_SOCKPAIR, K_TCP };

static int wait_readable(int fd, int ms) { struct pollfd p = { fd, POLLIN, 0 }; return poll(&p, 1, ms); }

static int run_pingpong(const char *name, enum kind k)
{
    int ab[2], ba[2];    /* parent writes ab[1], child reads ab[0]; child writes ba[1], parent reads ba[0] */
    pid_t c;
    struct stat_ st;
    long i;
    double t0 = now();
    uint64_t one = 1;
    st_init(&st, iters);
    switch (k) {
    case K_PIPE: pipe(ab); pipe(ba); break;
    case K_EVENTFD: ab[0] = ab[1] = eventfd(0, 0); ba[0] = ba[1] = eventfd(0, 0); break;
    case K_SOCKPAIR: { int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv); ab[0] = ba[1] = sv[1]; ab[1] = ba[0] = sv[0]; } break;
    case K_TCP: {
        int l = socket(AF_INET, SOCK_STREAM, 0), a, b, y = 1;
        struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        socklen_t sl = sizeof sa;
        bind(l, (struct sockaddr *)&sa, sizeof sa); listen(l, 1); getsockname(l, (struct sockaddr *)&sa, &sl);
        a = socket(AF_INET, SOCK_STREAM, 0); connect(a, (struct sockaddr *)&sa, sizeof sa); b = accept(l, NULL, NULL);
        setsockopt(a, IPPROTO_TCP, TCP_NODELAY, &y, sizeof y); setsockopt(b, IPPROTO_TCP, TCP_NODELAY, &y, sizeof y);
        ab[1] = a; ab[0] = b; ba[1] = b; ba[0] = a; close(l);
    } break;
    }
    c = fork();
    if (c == 0) {
        char b;
        for (;;) {
            int r = wait_readable(ab[0], DEADLINE_MS);
            if (r == 0) _exit(3);                                     /* peer silent for the whole deadline */
            if (k == K_EVENTFD) { uint64_t v; if (read(ab[0], &v, 8) != 8) _exit(0); }
            else if (read(ab[0], &b, 1) != 1) _exit(0);
            if (k == K_EVENTFD) write(ba[1], &one, 8); else write(ba[1], "y", 1);
        }
    }
    for (i = 0; i < iters && (!secs || now() - t0 < secs); i++) {
        double a = now();
        if (k == K_EVENTFD) write(ab[1], &one, 8); else write(ab[1], "x", 1);
        int r = wait_readable(ba[0], DEADLINE_MS);
        if (r == 0) { st.lost++; printf("%-10s no answer within %d ms at iteration %ld (child alive, request written)\n", name, DEADLINE_MS, i); break; }
        if (k == K_EVENTFD) { uint64_t v; read(ba[0], &v, 8); } else { char b; read(ba[0], &b, 1); }
        st_add(&st, now() - a);
    }
    if (k != K_EVENTFD) { close(ab[1]); } else { close(ab[1]); }
    kill(c, SIGKILL); waitpid(c, NULL, 0);
    return report(name, &st, i);
}

/* ---------------- epoll level-triggered with MOD toggles ---------------- */
static int run_epoll(const char *name, int ctl_mode)
{
    int p[2], q[2], ep;
    pid_t c;
    struct stat_ st;
    long n;
    double t0 = now();
    st_init(&st, iters);
    if (pipe(p) || pipe(q)) return 1;
    ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = p[0] };
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
    c = fork();
    if (c == 0) {   /* producer: wait for a token on q, then write one byte to p */
        char b;
        for (;;) {
            if (wait_readable(q[0], DEADLINE_MS) <= 0) _exit(3);
            if (read(q[0], &b, 1) != 1) _exit(0);
            write(p[1], "d", 1);
        }
    }
    for (n = 0; n < iters && (!secs || now() - t0 < secs); n++) {
        double a = now();
        struct epoll_event out[2];
        int r, got = 0;
        if (ctl_mode == 0) {                      /* level-triggered, MOD toggling 0 <-> IN around the request */
            ev.events = 0; epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev);
            write(q[1], "t", 1);                  /* producer wakes on the other CPU and writes */
            usleep(n % 7);                        /* jitter: the write may land before or after the re-arm */
            ev.events = EPOLLIN; epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev);
        } else {                                  /* DEL/ADD racing the write */
            write(q[1], "t", 1);
            usleep(n % 7);
            epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL);
            ev.events = EPOLLIN; epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
        }
        r = epoll_wait(ep, out, 2, DEADLINE_MS);
        if (r > 0) got = 1;
        if (!got) {
            /* the byte may simply not have been written yet: look once more directly */
            struct pollfd pf = { p[0], POLLIN, 0 };
            int pr = poll(&pf, 1, 0);
            st.lost++;
            printf("%-10s epoll_wait timeout at iteration %ld; direct poll(): %s\n", name, n, pr > 0 ? "READABLE (epoll lost the readiness: LOST WAKEUP)" : "not readable (producer never wrote)");
            break;
        }
        { char b; read(p[0], &b, 1); }
        st_add(&st, now() - a);
    }
    kill(c, SIGKILL); waitpid(c, NULL, 0);
    return report(name, &st, n);
}

/* ---------------- poll / select on pipes ---------------- */
static int run_poll(void)
{
    int p[2], q[2];
    pid_t c;
    struct stat_ st;
    long n;
    double t0 = now();
    st_init(&st, iters);
    pipe(p); pipe(q);
    c = fork();
    if (c == 0) {
        char b;
        for (;;) {
            if (wait_readable(q[0], DEADLINE_MS) <= 0) _exit(3);
            if (read(q[0], &b, 1) != 1) _exit(0);
            write(p[1], "d", 1);
        }
    }
    for (n = 0; n < iters && (!secs || now() - t0 < secs); n++) {
        double a = now();
        char b;
        int r;
        write(q[1], "t", 1);
        if (n & 1) {
            struct pollfd pf = { p[0], POLLIN, 0 };
            r = poll(&pf, 1, DEADLINE_MS);
        } else {
            fd_set rs; struct timeval tv = { DEADLINE_MS / 1000, 0 };
            FD_ZERO(&rs); FD_SET(p[0], &rs);
            r = select(p[0] + 1, &rs, NULL, NULL, &tv);
        }
        if (r <= 0) {
            struct pollfd pf = { p[0], POLLIN, 0 };
            st.lost++;
            printf("%-10s %s timeout at iteration %ld; direct poll(): %s\n", "poll", (n & 1) ? "poll" : "select", n, poll(&pf, 1, 0) > 0 ? "READABLE (LOST WAKEUP)" : "not readable");
            break;
        }
        read(p[0], &b, 1);
        st_add(&st, now() - a);
    }
    kill(c, SIGKILL); waitpid(c, NULL, 0);
    return report("poll", &st, n);
}

/* ---------------- epoll flavours: ET, ONESHOT (re-armed with MOD), EXCLUSIVE ---------------- */
static int run_epoll_flavour(const char *name, unsigned flags)
{
    int p[2], q[2], ep;
    pid_t c;
    struct stat_ st;
    long n;
    double t0 = now();
    st_init(&st, iters);
    if (pipe(p) || pipe(q)) return 1;
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLIN | flags, .data.fd = p[0] };
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
    c = fork();
    if (c == 0) {
        char b;
        for (;;) {
            if (wait_readable(q[0], DEADLINE_MS) <= 0) _exit(3);
            if (read(q[0], &b, 1) != 1) _exit(0);
            if (write(p[1], "d", 1) != 1) _exit(1);
        }
    }
    for (n = 0; n < iters && (!secs || now() - t0 < secs); n++) {
        double a = now();
        struct epoll_event out[2];
        char b;
        int r;
        if (write(q[1], "t", 1) != 1) break;
        r = epoll_wait(ep, out, 2, DEADLINE_MS);
        if (r <= 0) {
            struct pollfd pf = { p[0], POLLIN, 0 };
            st.lost++;
            printf("%-10s epoll_wait timeout at iteration %ld; direct poll(): %s\n", name, n, poll(&pf, 1, 0) > 0 ? "READABLE (LOST WAKEUP)" : "not readable (producer never wrote)");
            break;
        }
        while (read(p[0], &b, 1) == 1) ;
        if (flags & EPOLLONESHOT) { ev.events = EPOLLIN | flags; epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev); }
        st_add(&st, now() - a);
    }
    kill(c, SIGKILL); waitpid(c, NULL, 0);
    return report(name, &st, n);
}

/* ---------------- timerfd / signalfd / inotify: an event from the kernel side wakes a poller ---------------- */
static int run_fdkind(const char *name, int kind)
{
    struct stat_ st;
    long n;
    double t0 = now();
    int fd = -1, ino_dir = -1;
    char dir[] = "/tmp/wr-XXXXXX";
    sigset_t m;
    st_init(&st, iters);
    sigemptyset(&m);
    if (kind == 0) { fd = timerfd_create(CLOCK_MONOTONIC, 0); }
    else if (kind == 1) { sigaddset(&m, SIGUSR2); sigprocmask(SIG_BLOCK, &m, NULL); fd = signalfd(-1, &m, 0); }
    else { if (!mkdtemp(dir)) return 1; fd = inotify_init1(0); ino_dir = inotify_add_watch(fd, dir, IN_CREATE); }
    if (fd < 0) { printf("%-10s FAIL  cannot create the fd: %s\n", name, strerror(errno)); return 1; }
    for (n = 0; n < (iters > 5000 ? 5000 : iters) && (!secs || now() - t0 < secs); n++) {
        double a = now();
        struct pollfd pf = { fd, POLLIN, 0 };
        char buf[512];
        int r;
        if (kind == 0) { struct itimerspec it = { { 0, 0 }, { 0, 200000 } }; timerfd_settime(fd, 0, &it, NULL); }      /* 200 us, fires from the timer interrupt */
        else if (kind == 1) kill(getpid(), SIGUSR2);
        else { char path[64]; int f; snprintf(path, sizeof path, "%s/f%ld", dir, n); f = open(path, O_CREAT | O_WRONLY, 0600); close(f); unlink(path); }
        r = poll(&pf, 1, DEADLINE_MS);
        if (r <= 0) { st.lost++; printf("%-10s poll timeout at iteration %ld\n", name, n); break; }
        if (read(fd, buf, sizeof buf) < 0) break;
        st_add(&st, now() - a - (kind == 0 ? 0.0002 : 0));
    }
    (void)ino_dir;
    close(fd);
    if (kind == 2) rmdir(dir);
    return report(name, &st, n);
}

/* ---------------- Wine-style thread suspend: SIGUSR1 to a spinning thread, the handler answers on a pipe ---------------- */
static int susp_pipe[2]; static volatile int susp_run;
static void susp_handler(int sig) { (void)sig; if (write(susp_pipe[1], "s", 1) != 1) susp_run = 0; }
static void *susp_target(void *a) { (void)a; volatile unsigned long x = 0; while (susp_run) x++; return NULL; }
static int run_suspend(void)
{
    pthread_t t;
    struct stat_ st;
    long n;
    struct sigaction sa;
    double t0 = now();
    st_init(&st, iters);
    if (pipe(susp_pipe)) return 1;
    memset(&sa, 0, sizeof sa); sa.sa_handler = susp_handler; sigaction(SIGUSR1, &sa, NULL);
    susp_run = 1;
    pthread_create(&t, NULL, susp_target, NULL);
    usleep(20000);
    for (n = 0; n < (iters > 5000 ? 5000 : iters) && (!secs || now() - t0 < secs); n++) {
        double a = now();
        char b;
        pthread_kill(t, SIGUSR1);                 /* the target spins in user code on (probably) the other CPU */
        if (wait_readable(susp_pipe[0], DEADLINE_MS) <= 0) { st.lost++; printf("%-10s no signal-handler reply within %d ms at iteration %ld (signal to a spinning thread lost / late)\n", "suspend", DEADLINE_MS, n); break; }
        if (read(susp_pipe[0], &b, 1) != 1) break;
        st_add(&st, now() - a);
    }
    susp_run = 0;
    pthread_join(t, NULL);
    return report("suspend", &st, n);
}

/* ---------------- pthread cond/mutex storm ---------------- */
static pthread_mutex_t cm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t c_go = PTHREAD_COND_INITIALIZER, c_done = PTHREAD_COND_INITIALIZER;
static long cv_turn, cv_stop, cv_lost;
static void *cv_peer(void *a)
{
    (void)a;
    pthread_mutex_lock(&cm);
    while (!cv_stop) {
        struct timespec to; clock_gettime(CLOCK_REALTIME, &to); to.tv_sec += DEADLINE_MS / 1000;
        while (cv_turn != 1 && !cv_stop) {
            if (pthread_cond_timedwait(&c_go, &cm, &to) == ETIMEDOUT) { if (cv_turn == 1) cv_lost++; if (!cv_stop) { cv_lost++; cv_stop = 1; } break; }
        }
        if (cv_stop) break;
        cv_turn = 0;
        pthread_cond_signal(&c_done);
    }
    pthread_mutex_unlock(&cm);
    return NULL;
}
static int run_cond(void)
{
    pthread_t t;
    struct stat_ st;
    long n;
    double t0 = now();
    st_init(&st, iters);
    cv_turn = cv_stop = cv_lost = 0;
    pthread_create(&t, NULL, cv_peer, NULL);
    for (n = 0; n < iters && (!secs || now() - t0 < secs); n++) {
        double a = now();
        struct timespec to; clock_gettime(CLOCK_REALTIME, &to); to.tv_sec += DEADLINE_MS / 1000;
        pthread_mutex_lock(&cm);
        cv_turn = 1;
        pthread_cond_signal(&c_go);
        while (cv_turn != 0 && !cv_stop) {
            if (pthread_cond_timedwait(&c_done, &cm, &to) == ETIMEDOUT) { st.lost++; cv_stop = 1; break; }
        }
        pthread_mutex_unlock(&cm);
        if (cv_stop) break;
        st_add(&st, now() - a);
    }
    pthread_mutex_lock(&cm); cv_stop = 1; pthread_cond_broadcast(&c_go); pthread_mutex_unlock(&cm);
    pthread_join(t, NULL);
    st.lost += cv_lost;
    return report("cond", &st, n);
}

/* ---------------- blocking read() woken by a cross-CPU write while the reader is mid-syscall ---------------- */
static int run_blockread(void)
{
    int sv[2], back[2];
    pid_t c;
    struct stat_ st;
    long n;
    double t0 = now();
    st_init(&st, iters);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) || pipe(back)) return 1;
    c = fork();
    if (c == 0) {                      /* writer: after the reader says go, sleep a jittered moment (the reader is then inside read()) and write */
        char b;
        for (n = 0;; n++) {
            if (read(back[0], &b, 1) != 1) _exit(0);
            usleep(50 + (n * 37) % 400);
            if (write(sv[1], "w", 1) != 1) _exit(1);
        }
    }
    for (n = 0; n < iters && (!secs || now() - t0 < secs); n++) {
        double a = now();
        char b;
        struct timeval tv = { DEADLINE_MS / 1000, 0 };
        setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (write(back[1], "g", 1) != 1) break;
        if (read(sv[0], &b, 1) != 1) { st.lost++; printf("%-10s blocking read() returned %s after %d ms at iteration %ld\n", "blockread", errno == EAGAIN ? "EAGAIN(timeout)" : strerror(errno), DEADLINE_MS, n); break; }
        st_add(&st, now() - a);
    }
    kill(c, SIGKILL); waitpid(c, NULL, 0);
    return report("blockread", &st, n);
}

int main(int argc, char **argv)
{
    const char *want[32];
    int nw = 0, i, fails = 0;
    static const char *all[] = { "futex", "futex_pi", "futex_rq", "pipe", "eventfd", "sockpair", "tcp", "epoll_lt", "epoll_ctl", "poll", "epoll_et", "epoll_oneshot", "epoll_excl", "timerfd", "signalfd", "inotify", "suspend", "cond", "blockread" };

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) iters = atol(argv[++i]);
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) secs = atof(argv[++i]);
        else if (nw < 32) want[nw++] = argv[i];
    }
    if (!nw) for (i = 0; i < 19; i++) want[nw++] = all[i];
    for (i = 0; i < nw; i++) {
        const char *m = want[i];
        if (!strcmp(m, "futex")) fails += run_futex();
        else if (!strcmp(m, "futex_pi")) fails += run_futex_pi();
        else if (!strcmp(m, "futex_rq")) fails += run_futex_rq();
        else if (!strcmp(m, "pipe")) fails += run_pingpong("pipe", K_PIPE);
        else if (!strcmp(m, "eventfd")) fails += run_pingpong("eventfd", K_EVENTFD);
        else if (!strcmp(m, "sockpair")) fails += run_pingpong("sockpair", K_SOCKPAIR);
        else if (!strcmp(m, "tcp")) fails += run_pingpong("tcp", K_TCP);
        else if (!strcmp(m, "epoll_lt")) fails += run_epoll("epoll_lt", 0);
        else if (!strcmp(m, "epoll_ctl")) fails += run_epoll("epoll_ctl", 1);
        else if (!strcmp(m, "poll")) fails += run_poll();
        else if (!strcmp(m, "epoll_et")) fails += run_epoll_flavour("epoll_et", EPOLLET);
        else if (!strcmp(m, "epoll_oneshot")) fails += run_epoll_flavour("epoll_oneshot", EPOLLONESHOT);
        else if (!strcmp(m, "epoll_excl")) fails += run_epoll_flavour("epoll_excl", EPOLLEXCLUSIVE);
        else if (!strcmp(m, "timerfd")) fails += run_fdkind("timerfd", 0);
        else if (!strcmp(m, "signalfd")) fails += run_fdkind("signalfd", 1);
        else if (!strcmp(m, "inotify")) fails += run_fdkind("inotify", 2);
        else if (!strcmp(m, "suspend")) fails += run_suspend();
        else if (!strcmp(m, "cond")) fails += run_cond();
        else if (!strcmp(m, "blockread")) fails += run_blockread();
        else { fprintf(stderr, "unknown mode %s\n", m); return 2; }
    }
    puts(fails ? "wake_race: FAIL" : "wake_race: ok");
    return fails != 0;
}
