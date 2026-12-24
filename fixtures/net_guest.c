/* Guest-visible socket behaviour on the hosted sockets, over loopback: each check runs in its own process with a deadline, so a call that hangs is a
 * FAIL and not a stuck run.  Prints one line per check and exits with the number of failures.  Run as `net_guest [check...]`. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define EXPECT(x) do { if (!(x)) { printf("  line %d: %s (errno %d)\n", __LINE__, #x, errno); fflush(stdout); _exit(1); } } while (0)

static struct sockaddr_in loopback(int port)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };

    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

static void tcp_pair(int port, int *client, int *server)
{
    struct sockaddr_in a = loopback(port);
    int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;

    EXPECT(l >= 0 && setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    EXPECT(bind(l, (void *)&a, sizeof(a)) == 0 && listen(l, 4) == 0);
    *client = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT(*client >= 0 && connect(*client, (void *)&a, sizeof(a)) == 0);
    *server = accept(l, NULL, NULL);
    EXPECT(*server >= 0);
    close(l);
}

static void udp_datagrams(void)
{
    static unsigned char out[40000], in[40000];
    struct sockaddr_in a = loopback(42001);
    int rx = socket(AF_INET, SOCK_DGRAM, 0), tx = socket(AF_INET, SOCK_DGRAM, 0), v = 0;
    socklen_t n = sizeof(v);
    struct pollfd p;

    EXPECT(rx >= 0 && tx >= 0 && bind(rx, (void *)&a, sizeof(a)) == 0);
    EXPECT(getsockopt(tx, SOL_SOCKET, SO_SNDBUF, &v, &n) == 0 && v >= 212992);
    for (size_t i = 0; i < sizeof(out); i++)
        out[i] = (unsigned char)(i * 11 + (i >> 8));
    EXPECT(sendto(tx, out, sizeof(out), 0, (void *)&a, sizeof(a)) == (ssize_t)sizeof(out));
    p = (struct pollfd){ rx, POLLIN, 0 };
    EXPECT(poll(&p, 1, 2000) == 1);
    EXPECT(recv(rx, in, 100, MSG_PEEK | MSG_TRUNC) == (ssize_t)sizeof(out));
    EXPECT(recv(rx, in, sizeof(in), 0) == (ssize_t)sizeof(out) && !memcmp(in, out, sizeof(out)));
    EXPECT(recv(rx, in, sizeof(in), MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

static void shutdown_after_reset(void)
{
    int c, s;
    struct linger lg = { 1, 0 };
    struct pollfd p;
    char b;

    tcp_pair(42002, &c, &s);
    EXPECT(setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) == 0 && close(s) == 0);
    p = (struct pollfd){ c, POLLIN, 0 };
    EXPECT(poll(&p, 1, 2000) == 1);
    EXPECT(recv(c, &b, 1, 0) == -1 && errno == ECONNRESET);
    EXPECT(shutdown(c, SHUT_RDWR) == -1 && errno == ENOTCONN);
}

/* A peer that closes while the reader still has unread data: an edge-triggered waiter must still learn of it. */
static void hangup_behind_unread_data(void)
{
    int c, s, ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLRDHUP | EPOLLET }, got;

    tcp_pair(42003, &c, &s);
    EXPECT(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev) == 0);
    EXPECT(send(s, "unread", 6, 0) == 6);
    EXPECT(epoll_wait(ep, &got, 1, 2000) == 1 && (got.events & EPOLLIN));
    usleep(100000);
    while (epoll_wait(ep, &got, 1, 0) == 1)
        ;
    EXPECT(close(s) == 0);
    for (;;) {
        EXPECT(epoll_wait(ep, &got, 1, 2000) == 1);
        if (got.events & EPOLLRDHUP)
            break;
    }
}

struct sender { int fd, more, use_sendfile; volatile ssize_t done; volatile int finished; long long total; };

static void *fill_until_stuck(void *arg)
{
    struct sender *s = arg;
    static char chunk[65536];
    int file = -1;

    if (s->use_sendfile) {
        file = memfd_create("payload", 0);
        EXPECT(file >= 0 && ftruncate(file, 64 << 20) == 0);
    }
    for (;;) {
        off_t off = 0;
        ssize_t n = s->use_sendfile ? sendfile(s->fd, file, &off, 64 << 20)
                                    : send(s->fd, chunk, sizeof(chunk), MSG_NOSIGNAL | (s->more ? MSG_MORE : 0));

        if (n <= 0)
            break;
        s->total += n;
    }
    s->finished = 1;
    return NULL;
}

/* A send stuck on a peer that reads nothing: the other direction, options and names still work, and shutdown(SHUT_WR) releases the sender. */
static void stuck_send(int port, int more, int use_sendfile)
{
    static struct sender snd;
    int c, s, v = 1, q;
    struct sockaddr_in a;
    socklen_t al = sizeof(a), vl = sizeof(v);
    struct timespec until;
    pthread_t t;
    char b[8];
    long long before = -1;

    signal(SIGPIPE, SIG_IGN);
    tcp_pair(port, &c, &s);
    snd = (struct sender){ .fd = c, .more = more, .use_sendfile = use_sendfile };
    EXPECT(pthread_create(&t, NULL, fill_until_stuck, &snd) == 0);
    for (q = 0; q < 200 && (snd.total != before || !snd.total); q++) {
        before = snd.total;
        usleep(50000);
    }
    EXPECT(!snd.finished);
    EXPECT(send(s, "back", 4, 0) == 4);
    EXPECT(recv(c, b, sizeof(b), 0) == 4 && !memcmp(b, "back", 4));
    EXPECT(getsockname(c, (void *)&a, &al) == 0 && getpeername(c, (void *)&a, &al) == 0);
    EXPECT(setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &v, sizeof(v)) == 0 && getsockopt(c, SOL_SOCKET, SO_ERROR, &v, &vl) == 0 && v == 0);
    EXPECT(shutdown(c, SHUT_WR) == 0);
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 3;
    EXPECT(pthread_timedjoin_np(t, NULL, &until) == 0);
}

static void stuck_plain_send(void) { stuck_send(42004, 0, 0); }
static void stuck_corked_send(void) { stuck_send(42005, 1, 0); }
static void stuck_sendfile(void) { stuck_send(42006, 0, 1); }

/* Every byte of a stream arrives in order while both ends send and receive at once. */
struct pump { int fd; unsigned seed; long long bytes; };

static void *pump_out(void *arg)
{
    struct pump *p = arg;
    unsigned char b[7777];
    long long off = 0;

    while (off < p->bytes) {
        size_t n = sizeof(b) < (size_t)(p->bytes - off) ? sizeof(b) : (size_t)(p->bytes - off);

        for (size_t i = 0; i < n; i++)
            b[i] = (unsigned char)((off + i) * p->seed);
        ssize_t w = send(p->fd, b, n, MSG_NOSIGNAL);
        EXPECT(w > 0);
        off += w;
    }
    EXPECT(shutdown(p->fd, SHUT_WR) == 0);
    return NULL;
}

static void *pump_in(void *arg)
{
    struct pump *p = arg;
    unsigned char b[5000];
    long long off = 0;
    ssize_t n;

    while ((n = recv(p->fd, b, sizeof(b), 0)) > 0) {
        for (ssize_t i = 0; i < n; i++)
            EXPECT(b[i] == (unsigned char)((off + i) * p->seed));
        off += n;
    }
    EXPECT(n == 0 && off == p->bytes);
    return NULL;
}

static void full_duplex(void)
{
    int c, s;
    pthread_t t[4];

    tcp_pair(42007, &c, &s);
    struct pump a = { c, 7, 24 << 20 }, b = { s, 13, 24 << 20 };
    struct pump ar = { s, 7, 24 << 20 }, br = { c, 13, 24 << 20 };
    EXPECT(!pthread_create(&t[0], NULL, pump_out, &a) && !pthread_create(&t[1], NULL, pump_in, &ar) &&
           !pthread_create(&t[2], NULL, pump_out, &b) && !pthread_create(&t[3], NULL, pump_in, &br));
    for (int i = 0; i < 4; i++)
        pthread_join(t[i], NULL);
}

/* An EPOLLOUT waiter on a full buffer wakes once the peer made room, and not before. */
static void writable_after_room(void)
{
    int c, s, ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLOUT }, got;
    static char b[65536];
    ssize_t n;

    tcp_pair(42008, &c, &s);
    EXPECT(fcntl(c, F_SETFL, O_NONBLOCK) == 0);
    while (send(c, b, sizeof(b), 0) > 0)
        ;
    EXPECT(errno == EAGAIN);
    EXPECT(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev) == 0);
    /* Room that late ACKs free is filled again; every reported writability must take bytes, until nothing is reported for 300 ms. */
    for (int i = 0; epoll_wait(ep, &got, 1, 300) != 0; i++) {
        EXPECT(i < 100 && send(c, b, sizeof(b), 0) > 0);
        while (send(c, b, sizeof(b), 0) > 0)
            ;
        EXPECT(errno == EAGAIN);
    }
    EXPECT(fcntl(s, F_SETFL, O_NONBLOCK) == 0);
    for (int i = 0; i < 200; i++) {
        while ((n = recv(s, b, sizeof(b), 0)) > 0)
            ;
        usleep(1000);
    }
    EXPECT(epoll_wait(ep, &got, 1, 2000) == 1 && (got.events & EPOLLOUT) && send(c, b, 1, 0) == 1);
}

/* Linux raises an edge-triggered EPOLLOUT only after a send ran out of room: an acknowledgement is no event. */
static void no_output_event_per_ack(void)
{
    int c, s, ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLOUT | EPOLLET }, got;
    char b[100] = { 0 };

    tcp_pair(42009, &c, &s);
    EXPECT(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev) == 0);
    EXPECT(epoll_wait(ep, &got, 1, 2000) == 1 && (got.events & EPOLLOUT));
    for (int i = 0; i < 5; i++) {
        EXPECT(send(c, b, sizeof(b), 0) == (ssize_t)sizeof(b) && recv(s, b, sizeof(b), MSG_WAITALL) == (ssize_t)sizeof(b));
        EXPECT(epoll_wait(ep, &got, 1, 300) == 0);
    }
}

static const struct { const char *name; void (*run)(void); } checks[] = {
    { "udp_datagrams", udp_datagrams }, { "shutdown_after_reset", shutdown_after_reset }, { "hangup_behind_unread_data", hangup_behind_unread_data },
    { "stuck_plain_send", stuck_plain_send }, { "stuck_corked_send", stuck_corked_send }, { "stuck_sendfile", stuck_sendfile },
    { "full_duplex", full_duplex }, { "writable_after_room", writable_after_room },
    { "no_output_event_per_ack", no_output_event_per_ack },
};

int main(int argc, char **argv)
{
    int failed = 0;

    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        int wanted = argc == 1, st = 0, ms;
        pid_t pid;

        for (int k = 1; k < argc; k++)
            wanted |= !strcmp(argv[k], checks[i].name);
        if (!wanted)
            continue;
        fflush(stdout);
        pid = fork();
        if (pid == 0) {
            checks[i].run();
            fflush(stdout);
            _exit(0);
        }
        for (ms = 0; ms < 20000 && waitpid(pid, &st, WNOHANG) == 0; ms += 50)
            usleep(50000);
        if (ms >= 20000) {
            kill(pid, SIGKILL);                 /* a process stuck in an unkillable call is left behind, not waited for */
            printf("%s FAIL (hung)\n", checks[i].name);
            failed++;
        } else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            printf("%s FAIL\n", checks[i].name);
            failed++;
        } else {
            printf("%s ok\n", checks[i].name);
        }
        fflush(stdout);
    }
    printf("net_guest done: %d failed\n", failed);
    return failed;
}
