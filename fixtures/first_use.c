/* SPDX-License-Identifier: GPL-2.0 */
/*
 * first_use.c - how long does a game take to load something it uses for the first time, while it goes on playing (scripts/core-first-use.py)?
 *
 * Shaped after Borderlands 4's file reader (docs/PS5_GUEST_PRIORITY.md): one thread reads 256 KiB pieces of a disk nobody has read yet, one at a time, and asks a server process one question after each piece, as
 * Wine's threads ask wineserver.  A second thread unpacks each group of pieces on four helpers before it asks for the next group, as a package names the ones it needs.  Beside it: threads that compute without a
 * pause (shaders are built), a frame's threads that work half of the time, and threads that ask the server something now and then.
 *
 *   first_use load DISK PIECES FIRST HOGS HALF ASKERS   reads PIECES pieces from piece FIRST on; one JSON line: seconds, the reader's waits, the server's answers and the time from a wake to running
 *   first_use starve SECONDS HOGS THREADS RUN_US SLEEP_US   HOGS threads that compute beside THREADS that run and sleep: each computing thread's share of a CPU and its longest pause
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PIECE (256u << 10)
#define GROUP 12u
#define HELPERS 4u
#define SERVICE_US 40                           /* wineserver's own time for a request */
#define CLIENTS 64u
#define SAMPLES (1u << 20)

struct question { uint64_t client, sent; uint64_t pad[6]; };
struct answer { uint64_t sent, pad[7]; };
struct samples { uint32_t n; float us[SAMPLES]; };

static int ask_fd[2], reply_fd[CLIENTS][2];
static unsigned nclients;
static struct samples *to_server, *to_client, *round_trip, *read_miss;      /* shared with the server */
static volatile int stop;

static uint64_t now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static void busy(uint64_t ns)
{
    const uint64_t end = now() + ns;

    while (now() < end)
        for (volatile int i = 0; i < 40; i++)
            ;
}
static void sample(struct samples *s, uint64_t ns)
{
    const uint32_t i = __atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);

    if (i < SAMPLES)
        s->us[i] = (float)ns / 1000;
}
static void need(int ok, const char *what)
{
    if (ok)
        return;
    printf("{\"fixture\":\"first_use\",\"ok\":false,\"error\":\"%s\",\"errno\":%d}\n", what, errno);
    exit(1);
}
static void *shared(size_t n)
{
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);

    need(p != MAP_FAILED, "mmap");
    return p;
}

/* The node of a disk: PID 1's /dev has none. */
static const char *node(const char *dev)
{
    static const char made[] = "/mnt/first-use-disk";
    char path[64];
    unsigned major, minor;
    FILE *f;

    snprintf(path, sizeof(path), "/sys/block/%s/dev", strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev);
    f = access(dev, R_OK) == 0 ? NULL : fopen(path, "r");
    if (!f)
        return dev;
    unlink(made);
    need(fscanf(f, "%u:%u", &major, &minor) == 2 && mknod(made, S_IFBLK | 0600, makedev(major, minor)) == 0, "mknod");
    fclose(f);
    return made;
}

static void server(void)
{
    struct epoll_event ev = { .events = EPOLLIN };
    int ep = epoll_create1(0);

    epoll_ctl(ep, EPOLL_CTL_ADD, ask_fd[0], &ev);
    for (;;) {
        struct question q;
        struct answer a = { 0 };
        struct iovec v = { &q, sizeof(q) };

        if (epoll_wait(ep, &ev, 1, -1) != 1)
            continue;
        if (readv(ask_fd[0], &v, 1) != sizeof(q) || q.client >= CLIENTS)
            _exit(0);
        sample(to_server, now() - q.sent);
        busy(SERVICE_US * 1000);
        a.sent = now();
        if (write(reply_fd[q.client][1], &a, sizeof(a)) != sizeof(a))
            _exit(1);
    }
}
static void ask(unsigned client)
{
    struct question q = { .client = client, .sent = now() };
    struct answer a;
    struct iovec v = { &a, sizeof(a) };
    uint64_t t;

    need(write(ask_fd[1], &q, sizeof(q)) == sizeof(q) && readv(reply_fd[client][0], &v, 1) == sizeof(a), "ask");
    t = now();
    sample(to_client, t - a.sent);
    sample(round_trip, t - q.sent);
}

/* A counter threads wait on. */
struct count { uint32_t v; };
static void count_add(struct count *c, uint32_t n)
{
    __atomic_fetch_add(&c->v, n, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, &c->v, FUTEX_WAKE_PRIVATE, 64, NULL, NULL, 0);
}
static void count_wait(struct count *c, uint32_t at_least)
{
    uint32_t v;

    while ((int32_t)((v = __atomic_load_n(&c->v, __ATOMIC_SEQ_CST)) - at_least) < 0)
        syscall(SYS_futex, &c->v, FUTEX_WAIT_PRIVATE, v, NULL, NULL, 0);
}

static struct count wanted, have, unpacked;
static unsigned pieces, first, *order;
static unsigned char *ring;                     /* GROUP pieces */
static int disk;
static uint64_t asked_ns, read_ns;

static void *reader(void *arg)
{
    const unsigned client = nclients;

    (void)arg;
    for (unsigned i = 0; i < pieces; i++) {
        uint64_t t, u;

        count_wait(&wanted, i + 1);
        t = now();
        need(pread(disk, ring + (size_t)(i % GROUP) * PIECE, PIECE, (off_t)(first + order[i]) * PIECE) == PIECE, "pread");
        u = now();
        ask(client);
        read_ns += u - t;
        sample(read_miss, u - t);
        asked_ns += now() - u;
        count_add(&have, 1);
    }
    return NULL;
}
static void *helper(void *arg)
{
    volatile uint64_t sum = 0;

    for (unsigned i = (unsigned)(uintptr_t)arg; i < pieces; i += HELPERS) {
        count_wait(&have, i + 1);
        for (unsigned n = 0; n < PIECE; n += 64)
            sum += *(uint64_t *)(ring + (size_t)(i % GROUP) * PIECE + n);
        busy(150000);                           /* unpacks it */
        count_add(&unpacked, 1);
    }
    return NULL;
}

struct hog { uint64_t work, longest; };
static void *hog(void *arg)                     /* computes; a pause of its clock is time without a CPU */
{
    struct hog *h = arg;
    uint64_t t = now(), u;

    while (!stop) {
        busy(20000);
        u = now();
        if (u - t > h->longest)
            h->longest = u - t;
        h->work += u - t < 100000 ? u - t : 20000;
        t = u;
    }
    return NULL;
}
struct part { unsigned run_us, sleep_us; int client; uint64_t turns; };
static void *part_time(void *arg)
{
    struct part *p = arg;
    unsigned seed = (unsigned)(uintptr_t)arg;

    while (!stop) {
        struct timespec t = { 0, (long)(p->sleep_us / 2 + (unsigned)rand_r(&seed) % (p->sleep_us + 1)) * 1000 };

        nanosleep(&t, NULL);
        busy((uint64_t)(p->run_us / 2 + (unsigned)rand_r(&seed) % (p->run_us + 1)) * 1000);
        if (p->client >= 0)
            ask((unsigned)p->client);
        p->turns++;
    }
    return NULL;
}

static int cmp(const void *a, const void *b) { const float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static void row(const char *name, struct samples *s)
{
    const uint32_t n = s->n < SAMPLES ? s->n : SAMPLES;
    double sum = 0;

    qsort(s->us, n, sizeof(s->us[0]), cmp);
    for (uint32_t i = 0; i < n; i++)
        sum += s->us[i];
    printf(",\"%s\":{\"n\":%u,\"mean_us\":%.0f,\"p50\":%.0f,\"p90\":%.0f,\"p99\":%.0f}", name, n, n ? sum / n : 0, n ? s->us[n / 2] : 0, n ? s->us[(uint64_t)n * 9 / 10] : 0, n ? s->us[(uint64_t)n * 99 / 100] : 0);
}
static pthread_t spawn(void *(*fn)(void *), void *arg)
{
    pthread_t t;

    need(pthread_create(&t, NULL, fn, arg) == 0, "pthread_create");
    return t;
}

static int load(char **argv)
{
    unsigned hogs = (unsigned)atoi(argv[3]), half = (unsigned)atoi(argv[4]), askers = (unsigned)atoi(argv[5]), n = 0, seed = 7;
    pthread_t bg[128], rd, hp[HELPERS];
    struct hog h[64] = { 0 };
    struct part p[128];
    uint64_t t0, longest = 0;
    pid_t pid;

    pieces = (unsigned)atoi(argv[1]) / GROUP * GROUP;
    first = (unsigned)atoi(argv[2]);
    nclients = askers;
    need(hogs <= 64 && half + askers <= 128 - 64 && askers < CLIENTS && pieces, "arguments");
    disk = open(node(argv[0]), O_RDONLY);
    need(disk >= 0, "open");
    ring = aligned_alloc(4096, (size_t)GROUP * PIECE);
    order = malloc(pieces * sizeof(*order));
    need(ring && order, "malloc");
    /* The game's order: a quarter of the pieces start where the one before ended, the others somewhere else.  So: runs of two, one and one, shuffled. */
    for (unsigned i = 0; i < pieces; i++)
        order[i] = i;
    for (unsigned runs = pieces / 4 * 3, i = runs - 1; i > 0; i--) {
        const unsigned j = (unsigned)rand_r(&seed) % (i + 1), was = order[i];

        order[i] = order[j];
        order[j] = was;
    }
    for (unsigned i = pieces / 4 * 3, at = pieces; i-- > 0;) {      /* run r starts at piece r / 3 * 4 + (r % 3 ? r % 3 + 1 : 0); from the end, so none is overwritten before it is read */
        const unsigned r = order[i], start = r / 3 * 4 + (r % 3 ? r % 3 + 1 : 0);

        if (r % 3 == 0)
            order[--at] = start + 1;
        order[--at] = start;
    }
    to_server = shared(sizeof(*to_server)); to_client = shared(sizeof(*to_client)); round_trip = shared(sizeof(*round_trip)); read_miss = shared(sizeof(*read_miss));
    need(pipe(ask_fd) == 0, "pipe");
    for (unsigned i = 0; i <= askers; i++)
        need(pipe(reply_fd[i]) == 0, "pipe");
    pid = fork();
    need(pid >= 0, "fork");
    if (pid == 0)
        server();
    for (unsigned i = 0; i < hogs; i++)
        bg[n++] = spawn(hog, &h[i]);
    for (unsigned i = 0; i < half + askers; i++) {
        p[i] = i < half ? (struct part){ 500, 500, -1, 0 } : (struct part){ 50, 2000, (int)(i - half), 0 };
        bg[n++] = spawn(part_time, &p[i]);
    }
    usleep(300000);
    to_server->n = to_client->n = round_trip->n = 0;
    t0 = now();
    rd = spawn(reader, NULL);
    for (unsigned i = 0; i < HELPERS; i++)
        hp[i] = spawn(helper, (void *)(uintptr_t)i);
    for (unsigned g = 0; g < pieces; g += GROUP) {
        count_add(&wanted, GROUP);
        count_wait(&unpacked, g + GROUP);
        busy(500000);                           /* finds out what it needs next */
    }
    t0 = now() - t0;
    stop = 1;
    pthread_join(rd, NULL);
    for (unsigned i = 0; i < HELPERS; i++)
        pthread_join(hp[i], NULL);
    while (n--)
        pthread_join(bg[n], NULL);
    {
        const struct question bye = { .client = CLIENTS };

        need(write(ask_fd[1], &bye, sizeof(bye)) == sizeof(bye) && waitpid(pid, NULL, 0) == pid, "server");
    }
    for (unsigned i = 0; i < hogs; i++)
        if (h[i].longest > longest)
            longest = h[i].longest;
    printf("{\"fixture\":\"first_use\",\"event\":\"load\",\"ok\":true,\"mib\":%u,\"seconds\":%.2f,\"mib_per_s\":%.0f,\"read_s\":%.2f,\"asked_s\":%.2f,\"computing_longest_pause_ms\":%.1f", pieces / 4, (double)t0 / 1e9,
           pieces / 4 / ((double)t0 / 1e9), (double)read_ns / 1e9, (double)asked_ns / 1e9, (double)longest / 1e6);
    row("to_server", to_server); row("to_client", to_client); row("question", round_trip); row("piece", read_miss);
    printf("}\n");
    return 0;
}

static int starve(char **argv)
{
    unsigned secs = (unsigned)atoi(argv[0]), hogs = (unsigned)atoi(argv[1]), n = (unsigned)atoi(argv[2]);
    struct hog h[64] = { 0 };
    struct part p[256];
    pthread_t t[320];
    uint64_t t0, turns = 0;
    double least = 1e9, longest = 0;

    need(hogs <= 64 && n <= 256 && secs, "arguments");
    for (unsigned i = 0; i < hogs; i++)
        t[i] = spawn(hog, &h[i]);
    for (unsigned i = 0; i < n; i++) {
        p[i] = (struct part){ (unsigned)atoi(argv[3]), (unsigned)atoi(argv[4]), -1, 0 };
        t[hogs + i] = spawn(part_time, &p[i]);
    }
    usleep(300000);
    for (unsigned i = 0; i < hogs; i++)
        h[i] = (struct hog){ 0 };
    t0 = now();
    sleep(secs);
    t0 = now() - t0;
    stop = 1;
    for (unsigned i = 0; i < hogs; i++) {
        const double share = (double)h[i].work / (double)t0, pause = (double)h[i].longest / 1e6;

        least = share < least ? share : least;
        longest = pause > longest ? pause : longest;
    }
    for (unsigned i = 0; i < hogs + n; i++)
        pthread_join(t[i], NULL);
    for (unsigned i = 0; i < n; i++)
        turns += p[i].turns;
    printf("{\"fixture\":\"first_use\",\"event\":\"starve\",\"ok\":true,\"computing\":%u,\"others\":%u,\"least_share\":%.3f,\"longest_pause_ms\":%.1f,\"turns_per_s\":%.0f}\n", hogs, n, least, longest, (double)turns / ((double)t0 / 1e9));
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 8 && !strcmp(argv[1], "load"))
        return load(argv + 2);
    if (argc == 7 && !strcmp(argv[1], "starve"))
        return starve(argv + 2);
    fprintf(stderr, "usage: see the top of first_use.c\n");
    return 2;
}
