/*
 * wine_post.c - which requests to wineserver are not waited for, and that no answer goes to the wrong request (kernel/arch/lkl/include/asm/wine_post.h).
 *
 * Threads that talk to one server as Wine's do: a pipe for requests and one for answers each, 64 bytes a message, the answer read into the buffer the
 * request was written from; the server takes them with epoll, one at a time.  It answers a report of a file read with an error, which no client may ever
 * see where the wait is left out, and anything else with that request's number.
 *
 *   wine_post 1|0    1: the kernel leaves the wait out (lkl_wine_patch, the default), 0: it does not
 * Prints one JSON line; exit status 0 = as asked.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define DELAY_US 20000
#define PIECE 65536
#define REPORT 273
#define OTHER 30
#define THREADS 4
#define MIXED 4000

struct request { uint32_t req, request_size, reply_size, handle; uint64_t cvalue, information; uint32_t status, async, rest[6]; };
struct reply { uint32_t error, reply_size, number, rest[13]; };
union message { struct request q; struct reply a; };
struct overlapped { uint64_t status, information, offset, event; };
struct client { int request_wr, answer_rd, request_rd, answer_wr, data; pthread_t thread; char *buffer; unsigned int seed; };

static int delay_us, failures, posted_expected;
static char file_name[] = "/tmp/wine_post.XXXXXX";

static long now_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}

#define CHECK(c, ...) do { if (!(c) && __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED) < 20) { fprintf(stderr, "FAIL line %d (%s): ", __LINE__, #c); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void client_open(struct client *c)
{
    int q[2], a[2];

    if (pipe2(q, O_CLOEXEC) || pipe2(a, O_CLOEXEC))
        exit(2);
    c->request_rd = q[0];
    c->request_wr = q[1];
    c->answer_rd = a[0];
    c->answer_wr = a[1];
    c->data = open(file_name, O_RDONLY);
    c->buffer = malloc(PIECE);
}

static void *server(void *arg)
{
    struct epoll_event e[THREADS + 1];
    int ep = *(int *)arg;

    for (;;) {
        int n = epoll_wait(ep, e, THREADS + 1, -1);

        for (int i = 0; i < n; i++) {
            struct client *c = e[i].data.ptr;
            struct request q;
            struct reply a = { 0 };
            int us = __atomic_load_n(&delay_us, __ATOMIC_RELAXED);

            if (read(c->request_rd, &q, sizeof(q)) != sizeof(q)) {
                epoll_ctl(ep, EPOLL_CTL_DEL, c->request_rd, NULL);
                close(c->answer_wr);
                continue;
            }
            if (us)
                usleep(us);
            if (q.req == REPORT)
                a.error = 0xc0000008;
            a.number = q.handle;
            CHECK(write(c->answer_wr, &a, sizeof(a)) == sizeof(a), "answer: %s", strerror(errno));
        }
    }
    return NULL;
}

static void file_read(struct client *c, struct overlapped *o, uint64_t offset)
{
    ssize_t n = pread(c->data, c->buffer, PIECE, offset);

    CHECK(n == PIECE, "pread %zd", n);
    memset(o, 0, sizeof(*o));
    o->information = n;
    o->offset = offset;
}

static void report(union message *m, const struct overlapped *o, uint32_t number)
{
    memset(m, 0, sizeof(*m));
    m->q.req = REPORT;
    m->q.handle = number;
    m->q.cvalue = (uintptr_t)o;
    m->q.information = PIECE;
    m->q.async = 1;
}

static void send(struct client *c, const union message *m)
{
    CHECK(write(c->request_wr, m, sizeof(*m)) == sizeof(*m), "request: %s", strerror(errno));
}

/* The answer, with read() or, as Proton does, readv() with one buffer; whether it is the server's. */
static int answered(struct client *c, union message *m, uint32_t number, int vectored)
{
    struct iovec v = { m, sizeof(*m) };
    ssize_t n = vectored ? readv(c->answer_rd, &v, 1) : read(c->answer_rd, m, sizeof(*m));
    static const union message empty;

    CHECK(n == sizeof(*m), "answer to %u: %zd %s", number, n, strerror(errno));
    if (!memcmp(m, &empty, sizeof(*m)))
        return 0;
    CHECK(m->a.number == number, "the answer to %u came to %u", m->a.number, number);
    return 1;
}

static void other(struct client *c, uint32_t number)
{
    union message m;

    memset(&m, 0, sizeof(m));
    m.q.req = OTHER;
    m.q.handle = number;
    send(c, &m);
    CHECK(answered(c, &m, number, number & 1), "%u got the empty answer", number);
}

/* One request that is a report but for one thing: the server's own answer must come. */
static void lookalikes(struct client *c)
{
    enum { SHORT, STATUS, SYNC, REPLY_SIZE, REST, OFFSET, OV_SIZE, OV_STATUS, OV_BAD, NO_READ, TWICE, BUFFER, LOCK, KINDS };
    static const char *const names[] = { "other size", "a status", "not pending", "an answer with data", "another field", "other offset", "OVERLAPPED of another size",
                                         "OVERLAPPED with a status", "no OVERLAPPED", "no read before", "reported twice", "answer to another buffer", "lock_file" };
    struct overlapped o;
    union message m, away;

    for (int k = 0; k < KINDS; k++) {
        union message *to = &m;

        file_read(c, &o, 5 * PIECE);
        report(&m, &o, 100 + k);
        switch (k) {
        case SHORT: m.q.information--; break;
        case STATUS: m.q.status = 0x80000005; break;
        case SYNC: m.q.async = 0; break;
        case REPLY_SIZE: m.q.reply_size = 8; break;
        case REST: m.q.rest[5] = 1; break;
        case OFFSET: o.offset += PIECE; break;
        case OV_SIZE: o.information--; break;
        case OV_STATUS: o.status = 0x103; break;
        case OV_BAD: m.q.cvalue = 16; break;
        case NO_READ: CHECK(pread(c->data, c->buffer, 1, 1ull << 40) == 0, "pread past the end"); break;
        case TWICE:
            send(c, &m);
            answered(c, &m, 100 + k, 0);
            report(&m, &o, 100 + k);
            break;
        case BUFFER: to = &away; break;
        case LOCK: m.q.cvalue = 7 * PIECE; break;               /* lock_file: the same fields, offset instead of pointer */
        }
        send(c, &m);
        CHECK(answered(c, to, 100 + k, k & 1), "%s: the empty answer", names[k]);
    }
}

static void *mixed(void *arg)
{
    struct client *c = arg;
    int empty = 0;

    for (uint32_t i = 1; i <= MIXED; i++) {
        struct overlapped o;
        union message m;

        if (rand_r(&c->seed) % 4) {
            file_read(c, &o, (uint64_t)(rand_r(&c->seed) % 16) * PIECE);
            report(&m, &o, i);
            send(c, &m);
            empty += !answered(c, &m, i, i & 1);
        } else {
            other(c, i);
        }
    }
    CHECK(posted_expected ? empty > MIXED / 4 : !empty, "%d empty answers", empty);
    return NULL;
}

int main(int argc, char **argv)
{
    static struct client c[THREADS];
    struct overlapped o;
    union message m;
    pthread_t thread;
    long t, one, many;
    int fd, ep = epoll_create1(EPOLL_CLOEXEC);

    if (argc != 2 || (fd = mkstemp(file_name)) < 0 || ftruncate(fd, 16 * PIECE))
        return 2;
    posted_expected = atoi(argv[1]);
    for (int i = 0; i < THREADS; i++) {
        struct epoll_event e = { .events = EPOLLIN, .data.ptr = &c[i] };

        client_open(&c[i]);
        c[i].seed = i + 1;
        epoll_ctl(ep, EPOLL_CTL_ADD, c[i].request_rd, &e);
    }
    unlink(file_name);
    pthread_create(&thread, NULL, server, &ep);

    /* one read reported: the wait is left out, and the next answer is the next request's */
    __atomic_store_n(&delay_us, DELAY_US, __ATOMIC_RELAXED);
    file_read(&c[0], &o, 3 * PIECE);
    report(&m, &o, 1);
    t = now_us();
    send(&c[0], &m);
    CHECK(answered(&c[0], &m, 1, 1) == !posted_expected, "one report");
    one = now_us() - t;
    CHECK(posted_expected ? one < DELAY_US / 2 : one >= DELAY_US, "one report took %ld us", one);
    other(&c[0], 2);
    /* a hundred reported while the server is slow */
    __atomic_store_n(&delay_us, 1000, __ATOMIC_RELAXED);
    t = now_us();
    for (int i = 0; i < 100; i++) {
        file_read(&c[0], &o, (uint64_t)(i % 16) * PIECE);
        report(&m, &o, 3);
        send(&c[0], &m);
        answered(&c[0], &m, 3, i & 1);
    }
    many = now_us() - t;
    CHECK(posted_expected ? many < 60000 : many >= 100000, "a hundred reports took %ld us", many);
    other(&c[0], 4);
    lookalikes(&c[0]);
    /* four threads, reports and other requests in any order */
    __atomic_store_n(&delay_us, 0, __ATOMIC_RELAXED);
    for (int i = 0; i < THREADS; i++)
        pthread_create(&c[i].thread, NULL, mixed, &c[i]);
    for (int i = 0; i < THREADS; i++)
        pthread_join(c[i].thread, NULL);
    /* nothing is left over, and a server that is gone is seen */
    for (int i = 0; i < THREADS; i++) {
        struct pollfd p = { .fd = c[i].answer_rd, .events = POLLIN };

        other(&c[i], 5);
        CHECK(poll(&p, 1, 20) == 0, "an answer is left over");
        file_read(&c[i], &o, 0);
        report(&m, &o, 6);
        send(&c[i], &m);
        answered(&c[i], &m, 6, 0);
        close(c[i].request_wr);
        CHECK(read(c[i].answer_rd, &m, sizeof(m)) == 0, "the server is gone");
    }
    printf("{\"fixture\":\"wine_post\",\"ok\":%s,\"not_waited_for\":%d,\"one_us\":%ld,\"hundred_us\":%ld,\"failures\":%d}\n", failures ? "false" : "true", posted_expected,
           one, many, failures);
    return failures != 0;
}
