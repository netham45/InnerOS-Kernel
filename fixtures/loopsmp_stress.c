/* Concurrent loopback socket stress for host-socket mirrors under real CPU parallelism (threads in ONE process on different CPUs; no GIL):
 * every round creates a loopback TCP pair; thread A (closer) waits a random 0..300 us and then shutdown(SHUT_WR)/shutdown(SHUT_RDWR)/close()/RST-close()s the server end,
 * while thread B (poller) concurrently does epoll_ctl ADD / MOD(0) / MOD(IN|RDHUP) / DEL toggles and poll()/epoll_wait() on the client end, optionally also recv() and
 * getsockopt(TCP_INFO).  Requirement: B must observe the peer's close (POLLIN/RDHUP/HUP, recv()==0 or ECONNRESET, TCP_INFO state CLOSE_WAIT/CLOSE) within STALL seconds
 * of the close, no matter how the toggles interleave.  A third thread per group hammers neighbour pairs to keep both CPUs busy.
 * usage: loopsmp_stress [seconds=20] [groups=4]   build: gcc -O2 -pthread -o loopsmp_stress loopsmp_stress.c   prints LOOPSMP_RESULT PASS|FAIL */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static atomic_ulong rounds, stalls, bad_state, bad_persist;
static volatile int stop;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
struct round { int srv, cli; int mode; unsigned delay_us; _Atomic int closed; double t_close; };
static void mkpair(int *srv, int *cli, int lfd, struct sockaddr_in *a)
{
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0); connect(c, (void *)a, sizeof *a);
    int s = accept(lfd, NULL, NULL); *srv = s; *cli = c;
}
struct group { int lfd; struct sockaddr_in a; unsigned seed; };
static void *closer(void *p)
{
    struct round *r = p; struct timespec ts = {0, r->delay_us * 1000L}; nanosleep(&ts, NULL);
    r->t_close = now();
    switch (r->mode) {
    case 0: shutdown(r->srv, SHUT_WR); break;
    case 1: shutdown(r->srv, SHUT_RDWR); break;
    case 2: close(r->srv); r->srv = -1; break;
    case 3: { struct linger l = {1, 0}; setsockopt(r->srv, SOL_SOCKET, SO_LINGER, &l, sizeof l); close(r->srv); r->srv = -1; } break;
    }
    atomic_store(&r->closed, 1); return NULL;
}
static void *worker(void *p)
{
    struct group *g = p; unsigned seed = g->seed;
    while (!stop) {
        struct round r; memset(&r, 0, sizeof r); mkpair(&r.srv, &r.cli, g->lfd, &g->a);
        r.mode = rand_r(&seed) % 4; r.delay_us = rand_r(&seed) % 300; atomic_store(&r.closed, 0);
        pthread_t tc; pthread_create(&tc, NULL, closer, &r);
        int ep = epoll_create1(0); struct epoll_event ev = {0};
        int variant = rand_r(&seed) % 4, seen = 0; double t_seen = 0;
        ev.events = (variant & 1) ? 0 : (EPOLLIN | EPOLLRDHUP); ev.data.fd = r.cli; epoll_ctl(ep, EPOLL_CTL_ADD, r.cli, &ev);
        double deadline = 0;
        for (;;) {
            if (variant & 2) { ev.events = 0; epoll_ctl(ep, EPOLL_CTL_MOD, r.cli, &ev); }
            ev.events = EPOLLIN | EPOLLRDHUP; epoll_ctl(ep, EPOLL_CTL_MOD, r.cli, &ev);
            struct epoll_event out[2]; int n = epoll_wait(ep, out, 2, 1);
            if (n > 0) { char b[8]; ssize_t k = recv(r.cli, b, sizeof b, MSG_DONTWAIT); if (k == 0 || (k < 0 && errno != EAGAIN)) { seen = 1; t_seen = now(); break; } }
            struct pollfd pf = {r.cli, POLLIN | POLLRDHUP, 0}; if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLIN | POLLHUP | POLLRDHUP | POLLERR))) { char b[8]; ssize_t k = recv(r.cli, b, sizeof b, MSG_DONTWAIT); if (k == 0 || (k < 0 && errno != EAGAIN)) { seen = 1; t_seen = now(); break; } }
            if (atomic_load(&r.closed)) { if (!deadline) deadline = now() + 3.0; else if (now() > deadline) break; }
        }
        pthread_join(tc, NULL);
        if (!seen) { atomic_fetch_add(&stalls, 1); struct tcp_info ti; socklen_t l = sizeof ti; memset(&ti, 0, sizeof ti); getsockopt(r.cli, IPPROTO_TCP, TCP_INFO, &ti, &l);
            fprintf(stderr, "STALL mode=%d delay=%uus variant=%d client TCP_INFO state=%u (want 8/7)\n", r.mode, r.delay_us, variant, ti.tcpi_state); }
        else { struct tcp_info ti; socklen_t l = sizeof ti; memset(&ti, 0, sizeof ti); if (getsockopt(r.cli, IPPROTO_TCP, TCP_INFO, &ti, &l) == 0 && ti.tcpi_state != 8 && ti.tcpi_state != 7 && r.mode != 3) { atomic_fetch_add(&bad_state, 1); struct timespec w = {0, 50 * 1000000L}; nanosleep(&w, NULL); struct tcp_info t2; socklen_t l2 = sizeof t2; memset(&t2, 0, sizeof t2); getsockopt(r.cli, IPPROTO_TCP, TCP_INFO, &t2, &l2);
              if (t2.tcpi_state != 8 && t2.tcpi_state != 7) atomic_fetch_add(&bad_persist, 1);
              fprintf(stderr, "BADSTATE mode=%d state=%u after EOF seen (50 ms later: %u)\n", r.mode, ti.tcpi_state, t2.tcpi_state); } }
        (void)t_seen; epoll_ctl(ep, EPOLL_CTL_DEL, r.cli, &ev); close(ep); close(r.cli); if (r.srv >= 0) close(r.srv); atomic_fetch_add(&rounds, 1);
    }
    return NULL;
}
static void *spinner(void *a) { (void)a; volatile unsigned long x = 0; while (!stop) x++; return NULL; }
int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 20, groups = argc > 2 ? atoi(argv[2]) : 4;
    pthread_t th[64]; struct group g[64];
    /* One listener per group: with a shared listener two groups' accept()s can pair each other's connections, and a mode-3 (RST) closer then resets a
     * client whose own round expects a FIN (the connection is reset on every stack, Linux included). */
    for (int i = 0; i < groups && i < 64; i++) {
        int lfd = socket(AF_INET, SOCK_STREAM, 0); int one = 1; setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); bind(lfd, (void *)&a, sizeof a); listen(lfd, 256);
        socklen_t l = sizeof a; getsockname(lfd, (void *)&a, &l);
        g[i].lfd = lfd; g[i].a = a; g[i].seed = 1234 + i; pthread_create(&th[i], NULL, worker, &g[i]);
    }
    pthread_t sp; pthread_create(&sp, NULL, spinner, NULL);
    sleep((unsigned)secs); stop = 1; for (int i = 0; i < groups && i < 64; i++) pthread_join(th[i], NULL); pthread_join(sp, NULL);
    printf("rounds=%lu stalls=%lu bad_state=%lu (still wrong 50 ms later: %lu) groups=%d\n", rounds, stalls, bad_state, bad_persist, groups);
    int fail = stalls || bad_state; printf("LOOPSMP_RESULT %s\n", fail ? "FAIL" : "PASS"); return fail;
}
