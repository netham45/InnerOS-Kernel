/* wineserver_accept_stress: models how Wine 9's single-threaded wineserver serves a loopback WebSocket handshake (server/sock.c: AcceptEx path):
 *   one level-triggered epoll set; listener readable -> accept4(SOCK_NONBLOCK) -> immediate recv() (fill_accept_output) -> EAGAIN => epoll_ctl ADD/MOD the
 *   accepted fd and wait for EPOLLIN -> recv the request -> send the reply -> shutdown(SHUT_WR) later.
 * N client threads (other CPU) connect, send the request after a random 0..200 us delay (sometimes BEFORE the server accepts, sometimes after) and wait up to
 * 3 s for the reply. A missed readiness (listener not reported readable, accepted fd with queued data not reported EPOLLIN, EPOLLIN lost on MOD) = STALL.
 * Native Linux must report 0 stalls.   usage: wineserver_accept_stress [secs=20] [clients=4] [spinners=0]
 * Default build/run only on a guest; exit 0 = PASS, 1 = STALL(s) seen. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAXC 16
static atomic_int stop, srv_stop; static long t_start;
static struct sockaddr_in laddr[MAXC];
static atomic_long rounds[MAXC], stalls[MAXC], late[MAXC], eagain_first[MAXC], resets[MAXC];
static atomic_long srv_accepts, acc_recv_err, acc_peer_err, acc_name_err, acc_soerr;

static long now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000L + t.tv_nsec / 1000; }
static unsigned rnd(unsigned *s) { *s = *s * 1103515245u + 12345u; return (*s >> 8) & 0xffff; }

struct conn { int fd; int cid; int state; /* 0 wait request, 1 replied */ long t_acc; struct conn *next, *prev; };
static struct conn *conns;
static atomic_int stall_flag, stall_cid, stall_diag_n; static atomic_uint stall_port;
static void conn_link(struct conn *c) { c->prev = NULL; c->next = conns; if (conns) conns->prev = c; conns = c; }
static void conn_unlink(struct conn *c) { if (c->prev) c->prev->next = c->next; else conns = c->next; if (c->next) c->next->prev = c->prev; }

static void *spinner(void *a) { (void)a; volatile unsigned long x = 0; while (!atomic_load(&stop)) x++; return NULL; }

static int ep;

static void *server(void *arg)
{
    int nl = (int)(long)arg;
    struct epoll_event evs[64];
    int lfd[MAXC];
    for (int i = 0; i < nl; i++) {
        lfd[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        int one = 1; setsockopt(lfd[i], SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(lfd[i], (void *)&a, sizeof a); listen(lfd[i], 64);
        socklen_t l = sizeof a; getsockname(lfd[i], (void *)&a, &l); laddr[i] = a;
        struct epoll_event e = { .events = EPOLLIN, .data.u64 = ((unsigned long)1 << 63) | (unsigned)i };
        epoll_ctl(ep, EPOLL_CTL_ADD, lfd[i], &e);
    }
    __sync_synchronize();
    while (!atomic_load(&srv_stop)) {
        long tw0 = now_us();
        int n = epoll_wait(ep, evs, 64, 5);
        { long dt = now_us() - tw0; static long maxgap; if (dt > 200000 && dt > maxgap / 2) { maxgap = dt > maxgap ? dt : maxgap; fprintf(stderr, "SERVER epoll_wait(timeout 5 ms) returned after %ld us with n=%d\n", dt, n); } }
        for (int k = 0; k < n; k++) {
            unsigned long d = evs[k].data.u64;
            if (d >> 63) {
                int i = (int)(d & 0xffff);
                for (;;) {
                    int fd = accept4(lfd[i], NULL, NULL, SOCK_NONBLOCK);
                    if (fd < 0) break;
                    atomic_fetch_add(&srv_accepts, 1);
                    struct conn *c = calloc(1, sizeof *c); c->fd = fd; c->cid = i; c->t_acc = now_us();
                    char buf[256];
                    ssize_t r = recv(fd, buf, sizeof buf, 0);          /* fill_accept_output's immediate recv */
                    if (r < 0 && errno != EAGAIN) { atomic_fetch_add(&acc_recv_err, 1); if (acc_recv_err <= 5) fprintf(stderr, "ACCEPT-RECV unexpected errno=%d (%s)\n", errno, strerror(errno)); }
                    { struct sockaddr_in pa; socklen_t pl = sizeof pa;      /* ... then getsockname/getpeername, as fill_accept_output does; any failure terminates the Wine accept with an error */
                      if (getpeername(fd, (void *)&pa, &pl) < 0) { atomic_fetch_add(&acc_peer_err, 1); if (acc_peer_err <= 5) fprintf(stderr, "ACCEPT-GETPEERNAME failed errno=%d (%s)\n", errno, strerror(errno)); }
                      pl = sizeof pa; if (getsockname(fd, (void *)&pa, &pl) < 0) { atomic_fetch_add(&acc_name_err, 1); if (acc_name_err <= 5) fprintf(stderr, "ACCEPT-GETSOCKNAME failed errno=%d (%s)\n", errno, strerror(errno)); }
                      int soe = 0; socklen_t sl = sizeof soe; getsockopt(fd, SOL_SOCKET, SO_ERROR, &soe, &sl); if (soe) { atomic_fetch_add(&acc_soerr, 1); if (acc_soerr <= 5) fprintf(stderr, "ACCEPT-SO_ERROR=%d (%s)\n", soe, strerror(soe)); } }
                    if (r > 0) { send(fd, "HTTP/1.1 101 OK\r\n\r\n", 19, MSG_NOSIGNAL); c->state = 1; }
                    else if (r < 0 && errno == EAGAIN) atomic_fetch_add(&eagain_first[i], 1);
                    struct epoll_event e = { .events = EPOLLIN | EPOLLRDHUP, .data.ptr = c };
                    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e); conn_link(c);
                    if (r == 0) { /* peer already closed */ }
                }
            } else {
                struct conn *c = evs[k].data.ptr;
                char buf[256];
                ssize_t r = recv(c->fd, buf, sizeof buf, 0);
                if (r > 0 && c->state == 0) {
                    send(c->fd, "HTTP/1.1 101 OK\r\n\r\n", 19, MSG_NOSIGNAL); c->state = 1;
                    if (now_us() - c->t_acc > 1000000) atomic_fetch_add(&late[c->cid], 1);
                } else if (r == 0 || (r < 0 && errno != EAGAIN)) {
                    epoll_ctl(ep, EPOLL_CTL_DEL, c->fd, NULL); conn_unlink(c); close(c->fd); free(c);
                }
            }
        }
        if (atomic_load(&stall_flag) == 1) {
            /* a client has waited 3 s: classify from the server's point of view.  All checks are non-destructive except the final accept4 drain. */
            unsigned port = atomic_load(&stall_port);
            fprintf(stderr, "---- STALL DIAG client-local-port=%u cid=%d ----\n", port, (int)atomic_load(&stall_cid));
            for (int i = 0; i < nl; i++) {
                struct pollfd pf = { .fd = lfd[i], .events = POLLIN };
                int pr = poll(&pf, 1, 0);
                struct epoll_event ev2[64]; int ne = epoll_wait(ep, ev2, 64, 0), inep = 0;
                for (int q = 0; q < ne; q++) if ((ev2[q].data.u64 >> 63) && (int)(ev2[q].data.u64 & 0xffff) == i) inep = 1;
                fprintf(stderr, "  listener %d: poll(POLLIN)=%d revents=0x%x epoll_wait(0) reports it=%d\n", i, pr, pf.revents, inep);
            }
            int found = 0;
            for (struct conn *c = conns; c; c = c->next) {
                struct sockaddr_in pa; socklen_t pl = sizeof pa;
                if (getpeername(c->fd, (void *)&pa, &pl) == 0 && ntohs(pa.sin_port) == port) {
                    found = 1; char b[8]; ssize_t r = recv(c->fd, b, sizeof b, MSG_PEEK | MSG_DONTWAIT); int er = errno;
                    struct pollfd pf = { .fd = c->fd, .events = POLLIN }; int pr = poll(&pf, 1, 0);
                    struct epoll_event ev2[64]; int ne = epoll_wait(ep, ev2, 64, 0), inep = 0;
                    for (int q = 0; q < ne; q++) if (!(ev2[q].data.u64 >> 63) && ev2[q].data.ptr == c) inep = 1;
                    fprintf(stderr, "  ACCEPTED conn fd=%d state=%d age=%ld us: recv(PEEK)=%zd errno=%d poll=%d revents=0x%x epoll_wait(0) reports it=%d\n", c->fd, c->state, now_us() - c->t_acc, r, r < 0 ? er : 0, pr, pf.revents, inep);
                }
            }
            if (!found) {
                int got = 0;
                for (int i = 0; i < nl; i++) { int fd = accept4(lfd[i], NULL, NULL, SOCK_NONBLOCK); if (fd >= 0) { got++; fprintf(stderr, "  NOT ACCEPTED: accept4(listener %d) now returns a connection (lost listener readiness)\n", i); close(fd); } }
                if (!got) fprintf(stderr, "  NOT ACCEPTED and accept4 on every listener = EAGAIN: the connection never reached the server's accept queue (or was lost)\n");
            }
            if (atomic_load(&stall_diag_n) < 6) { char cmd[128]; snprintf(cmd, sizeof cmd, "ss -tanie | grep -E ':%u |:%u$' >&2", port, port); atomic_fetch_add(&stall_diag_n, 1); (void)!system(cmd); }
            atomic_store(&stall_flag, 2);
        }
    }
    return NULL;
}

struct cl { int id; unsigned seed; };
static void *client(void *arg)
{
    struct cl *cl = arg; int id = cl->id; unsigned s = cl->seed;
    while (!atomic_load(&stop)) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(fd, (void *)&laddr[id], sizeof laddr[id]) < 0) { close(fd); continue; }
        unsigned d = rnd(&s) % 200;
        if (d > 20) { struct timespec ts = { 0, d * 1000L }; nanosleep(&ts, NULL); }
        if (send(fd, "GET / HTTP/1.1\r\nUpgrade: websocket\r\n\r\n", 40, MSG_NOSIGNAL) < 0) { atomic_fetch_add(&resets[id], 1); close(fd); continue; }
        /* poll() timeout instead of SO_RCVTIMEO: LKL's blocking recv() ignores SO_RCVTIMEO (see rcvtimeo_probe.c) */
        char buf[64]; long t0 = now_us(); struct pollfd pf = { .fd = fd, .events = POLLIN };
        ssize_t r = poll(&pf, 1, 3000) > 0 ? recv(fd, buf, sizeof buf, 0) : -1;
        if (r <= 0) {
            atomic_fetch_add(&stalls[id], 1);
            struct sockaddr_in la; socklen_t ll = sizeof la; getsockname(fd, (void *)&la, &ll);
            int exp = 0;
            while (!atomic_compare_exchange_strong(&stall_flag, &exp, 3)) { exp = 0; if (atomic_load(&stop)) break; usleep(1000); }
            if (!atomic_load(&stop)) { atomic_store(&stall_port, ntohs(la.sin_port)); atomic_store(&stall_cid, id); atomic_store(&stall_flag, 1); for (int w = 0; w < 3000 && atomic_load(&stall_flag) != 2; w++) usleep(1000); atomic_store(&stall_flag, 0); }
            if (atomic_load(&stalls[id]) <= 3) fprintf(stderr, "STALL client=%d r=%zd errno=%d after %ld us (delay %u us) at t=%.1fs stop=%d\n", id, r, errno, now_us() - t0, d, (now_us() - t_start) / 1e6 - 3.0, atomic_load(&stop));
        } else atomic_fetch_add(&rounds[id], 1);
        close(fd);
        if ((rnd(&s) & 7) == 0) { struct timespec ts = { 0, 500000 }; nanosleep(&ts, NULL); }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 20, nc = argc > 2 ? atoi(argv[2]) : 4, ns = argc > 3 ? atoi(argv[3]) : 0;
    if (nc > MAXC) nc = MAXC;
    t_start = now_us();
    ep = epoll_create1(0);
    pthread_t st, ct[MAXC], sp[16]; struct cl c[MAXC];
    pthread_create(&st, NULL, server, (void *)(long)nc);
    while (!laddr[nc - 1].sin_port) usleep(1000);
    usleep(10000);
    for (int i = 0; i < nc; i++) { c[i].id = i; c[i].seed = 77 + i; pthread_create(&ct[i], NULL, client, &c[i]); }
    for (int i = 0; i < ns && i < 16; i++) pthread_create(&sp[i], NULL, spinner, NULL);
    sleep((unsigned)secs); atomic_store(&stop, 1);
    for (int i = 0; i < nc; i++) pthread_join(ct[i], NULL);
    atomic_store(&srv_stop, 1);   /* server keeps serving until every client finished: in-flight rounds at shutdown must not count as stalls */
    pthread_join(st, NULL);
    long tr = 0, ts = 0, tl = 0, te = 0;
    for (int i = 0; i < nc; i++) { tr += rounds[i]; ts += stalls[i]; tl += late[i]; te += eagain_first[i]; }
    printf("rounds=%ld stalls=%ld late(>1s)=%ld first_recv_EAGAIN=%ld accepts=%ld clients=%d spinners=%d\n", tr, ts, tl, te, (long)srv_accepts, nc, ns);
    printf("accept-path errors: recv=%ld getpeername=%ld getsockname=%ld SO_ERROR=%ld\n", (long)acc_recv_err, (long)acc_peer_err, (long)acc_name_err, (long)acc_soerr);
    int bad = ts || acc_recv_err || acc_peer_err || acc_name_err || acc_soerr;
    printf("WSACCEPT_RESULT %s\n", bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}
