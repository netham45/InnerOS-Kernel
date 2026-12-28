/*
 * pipe_ask.c - questions over pipes, as every Windows program under Wine asks wineserver: a pipe for requests and one for answers each, 64 bytes a message, the answer read into the
 * buffer the request was written from; the server takes them with epoll, one at a time.  Among them is Wine's report of a file read (request add_fd_completion), whose answer it does
 * not look at.
 *
 *   pipe_ask pairs            every answer goes to its question, from four threads; a server that is gone is seen
 *   pipe_ask order ROUNDS     a thread reports a file read, has its answer and tells another thread so without asking the server; what that one then asks is answered with the report in
 *                             mind.  Prints how often it was not
 *   pipe_ask time ROUNDS BUSY how long one question takes beside BUSY computing threads, and how much of the CPUs these still get
 * Prints one JSON line; exit status 0: as it must be.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define PIECE 65536
#define REPORT 273
#define OTHER 30
#define REPORTS 31              /* how many reports came from the first client? */
#define THREADS 4
#define MIXED 4000
#define MOST_BUSY 64

struct request { uint32_t req, request_size, reply_size, handle; uint64_t cvalue, information; uint32_t status, async, rest[6]; };
struct reply { uint32_t error, reply_size, number, rest[13]; };
union message { struct request q; struct reply a; };
struct overlapped { uint64_t status, information, offset, event; };
struct client { int request_wr, answer_rd, request_rd, answer_wr, data; pthread_t thread; char *buffer; unsigned int seed; };

static struct client c[THREADS];
static int failures;
static char file_name[] = "/tmp/pipe_ask.XXXXXX";

static uint64_t now_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

#define CHECK(c, ...) do { if (!(c) && __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED) < 20) { fprintf(stderr, "FAIL line %d (%s): ", __LINE__, #c); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void client_open(struct client *k)
{
    int q[2], a[2];

    if (pipe2(q, O_CLOEXEC) || pipe2(a, O_CLOEXEC))
        exit(2);
    k->request_rd = q[0];
    k->request_wr = q[1];
    k->answer_rd = a[0];
    k->answer_wr = a[1];
    k->data = open(file_name, O_RDONLY);
    k->buffer = malloc(PIECE);
}

static void *server(void *arg)
{
    struct epoll_event e[THREADS + 1];
    uint32_t reports = 0;
    int ep = *(int *)arg;

    for (;;) {
        int n = epoll_wait(ep, e, THREADS + 1, -1);

        for (int i = 0; i < n; i++) {
            struct client *k = e[i].data.ptr;
            struct request q;
            struct reply a = { 0 };

            if (read(k->request_rd, &q, sizeof(q)) != sizeof(q)) {
                epoll_ctl(ep, EPOLL_CTL_DEL, k->request_rd, NULL);
                close(k->answer_wr);
                continue;
            }
            if (q.req == REPORT) {
                a.error = 0xc0000008;
                reports += k == &c[0];
            }
            a.number = q.req == REPORTS ? reports : q.handle;
            CHECK(write(k->answer_wr, &a, sizeof(a)) == sizeof(a), "answer: %s", strerror(errno));
        }
    }
    return NULL;
}

static void file_read(struct client *k, struct overlapped *o, uint64_t offset)
{
    ssize_t n = pread(k->data, k->buffer, PIECE, offset);

    CHECK(n == PIECE, "pread %zd", n);
    memset(o, 0, sizeof(*o));
    o->information = n;
    o->offset = offset;
}

/* Sends it and waits for the answer, with read() or, as Proton does, readv() with one buffer. */
static uint32_t ask(struct client *k, union message *m, int vectored)
{
    struct iovec v = { m, sizeof(*m) };
    ssize_t n;

    CHECK(write(k->request_wr, m, sizeof(*m)) == sizeof(*m), "request: %s", strerror(errno));
    n = vectored ? readv(k->answer_rd, &v, 1) : read(k->answer_rd, m, sizeof(*m));
    CHECK(n == sizeof(*m), "answer: %zd %s", n, strerror(errno));
    return m->a.number;
}

static uint32_t report(struct client *k, uint64_t offset, uint32_t number)
{
    struct overlapped o;
    union message m = { .q = { .req = REPORT, .handle = number, .cvalue = (uintptr_t)&o, .information = PIECE, .async = 1 } };

    file_read(k, &o, offset);
    return ask(k, &m, number & 1);
}

static uint32_t other(struct client *k, uint32_t req, uint32_t number)
{
    union message m = { .q = { .req = req, .handle = number } };

    return ask(k, &m, number & 1);
}

static void *mixed(void *arg)
{
    struct client *k = arg;

    for (uint32_t i = 1; i <= MIXED; i++) {
        uint32_t got = rand_r(&k->seed) % 4 ? report(k, (uint64_t)(rand_r(&k->seed) % 16) * PIECE, i) : other(k, OTHER, i);

        CHECK(got == i, "the answer to %u came to %u", got, i);
    }
    return NULL;
}

static void pairs(void)
{
    for (int i = 0; i < THREADS; i++)
        pthread_create(&c[i].thread, NULL, mixed, &c[i]);
    for (int i = 0; i < THREADS; i++)
        pthread_join(c[i].thread, NULL);
    for (int i = 0; i < THREADS; i++) {
        struct pollfd p = { .fd = c[i].answer_rd, .events = POLLIN };
        char byte;

        CHECK(poll(&p, 1, 20) == 0, "an answer is left over");
        close(c[i].request_wr);
        CHECK(read(c[i].answer_rd, &byte, 1) == 0, "the server is gone");
    }
    printf("{\"fixture\":\"pipe_ask\",\"event\":\"pairs\",\"ok\":%s", failures ? "false" : "true");
}

static uint32_t told, looked;
static unsigned rounds, missed;
static void *looks(void *arg)
{
    for (uint32_t i = 1; i <= rounds; i++) {
        while (__atomic_load_n(&told, __ATOMIC_ACQUIRE) < i)
            __builtin_ia32_pause();
        missed += other(&c[1], REPORTS, 0) < i;
        __atomic_store_n(&looked, i, __ATOMIC_RELEASE);
    }
    return arg;
}
static void order(void)
{
    pthread_t t;

    pthread_create(&t, NULL, looks, NULL);
    for (uint32_t i = 1; i <= rounds; i++) {
        report(&c[0], (uint64_t)(i % 16) * PIECE, 1);
        __atomic_store_n(&told, i, __ATOMIC_RELEASE);
        while (__atomic_load_n(&looked, __ATOMIC_ACQUIRE) < i)
            __builtin_ia32_pause();
    }
    pthread_join(t, NULL);
    failures += missed != 0;
    printf("{\"fixture\":\"pipe_ask\",\"event\":\"order\",\"ok\":%s,\"rounds\":%u,\"missed\":%u", failures ? "false" : "true", rounds, missed);
}

static volatile int stop;
static uint64_t longest[MOST_BUSY];             /* that a computing thread was without a CPU */
static void *computes(void *arg)
{
    uint64_t last = now_ns(), *worst = arg;

    while (!stop) {
        const uint64_t t = now_ns();

        if (t - last > *worst)
            *worst = t - last;
        last = t;
    }
    return NULL;
}
static int cmp(const void *a, const void *b) { const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
static void timed(unsigned busy)
{
    uint32_t *ns = calloc(rounds, sizeof(*ns));
    pthread_t t[MOST_BUSY];
    struct rusage before, after;
    uint64_t sum = 0, pause = 0;

    for (unsigned i = 0; i < busy; i++)
        pthread_create(&t[i], NULL, computes, &longest[i]);
    usleep(300000);
    for (unsigned i = 0; i < 200; i++)                  /* until it is known to be quick */
        other(&c[0], OTHER, i), usleep(1000);
    getrusage(RUSAGE_THREAD, &before);
    for (unsigned i = 0; i < rounds; i++) {
        uint64_t from;

        usleep(300);
        from = now_ns();
        CHECK(other(&c[0], OTHER, i) == i, "wrong answer");
        ns[i] = (uint32_t)(now_ns() - from);
        sum += ns[i];
    }
    getrusage(RUSAGE_THREAD, &after);
    stop = 1;
    for (unsigned i = 0; i < busy; i++) {
        pthread_join(t[i], NULL);
        pause = longest[i] > pause ? longest[i] : pause;
    }
    qsort(ns, rounds, sizeof(*ns), cmp);
    printf("{\"fixture\":\"pipe_ask\",\"event\":\"time\",\"ok\":%s,\"busy\":%u,\"mean_us\":%.1f,\"p50\":%.1f,\"p90\":%.1f,\"p99\":%.1f,\"max\":%.1f,\"sleeps_each\":%.2f,\"longest_pause_ms\":%.1f",
           failures ? "false" : "true", busy, (double)sum / rounds / 1e3, ns[rounds / 2] / 1e3, ns[rounds * 9ull / 10] / 1e3, ns[rounds * 99ull / 100] / 1e3, ns[rounds - 1] / 1e3,
           (double)(after.ru_nvcsw - before.ru_nvcsw) / rounds - 1, (double)pause / 1e6);
}

int main(int argc, char **argv)
{
    pthread_t thread;
    int fd, ep = epoll_create1(EPOLL_CLOEXEC);

    if (argc < 2 || (fd = mkstemp(file_name)) < 0 || ftruncate(fd, 16 * PIECE))
        return 2;
    rounds = argc > 2 ? (unsigned)atoi(argv[2]) : 0;
    for (int i = 0; i < THREADS; i++) {
        struct epoll_event e = { .events = EPOLLIN, .data.ptr = &c[i] };

        client_open(&c[i]);
        c[i].seed = i + 1;
        epoll_ctl(ep, EPOLL_CTL_ADD, c[i].request_rd, &e);
    }
    unlink(file_name);
    pthread_create(&thread, NULL, server, &ep);
    if (!strcmp(argv[1], "pairs"))
        pairs();
    else if (!strcmp(argv[1], "order") && rounds)
        order();
    else if (!strcmp(argv[1], "time") && rounds && argc == 4 && atoi(argv[3]) <= MOST_BUSY)
        timed((unsigned)atoi(argv[3]));
    else
        return 2;
    printf(",\"failures\":%d}\n", failures);
    return failures != 0;
}
