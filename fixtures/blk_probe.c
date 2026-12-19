/*
 * blk_probe: guest block-device read probe for the LKL virtio-blk path (scripts/core-blkprobe.py), also runnable natively on any Linux for the baseline.
 *
 *   blk_probe fill  <dev> <MiB>                          write a non-zero pattern (reads of a sparse image would be answered without a device read)
 *   blk_probe rand  <dev> <bs> <qd> <secs> <MiB> [dir]   <qd> threads, each pread()s random aligned <bs> blocks of the first <MiB>; dir=1 (default) O_DIRECT, 0 buffered
 *   blk_probe seq   <dev> <bs> <qd> <secs> <MiB> [dir]   <qd> threads, each reads its own slice of the span sequentially in <bs> blocks (wraps)
 *   blk_probe fault <dev> <threads> <secs> <MiB> <random 0|1>  mmap the device read-only; threads touch one byte of random pages: the page-fault (major fault) path
 *   blk_probe buf   <dev> <MiB> [ra_kb]                  buffered sequential read() of the span through the page cache (cache dropped first); optionally sets read_ahead_kb first
 *
 * One JSON object per line on stdout: {"fixture":"blk_probe","event":"result",...} with iops, MB/s and latency (microseconds: mean, p50, p90, p99, p99.9, max).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define BUCKETS 64                      /* log2 microsecond buckets with 4 sub-buckets: 0..2^16 us */
#define SUB 4

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

struct hist {
    uint64_t n, sum_ns, max_ns;
    uint64_t b[BUCKETS * SUB];
};

static unsigned bucket_of(uint64_t ns)
{
    uint64_t us = ns / 1000 + 1;
    unsigned lg = 63 - (unsigned)__builtin_clzll(us);
    unsigned sub = lg >= 2 ? (unsigned)((us >> (lg - 2)) & 3) : 0;
    unsigned i = lg * SUB + sub;

    return i < BUCKETS * SUB ? i : BUCKETS * SUB - 1;
}

static uint64_t bucket_us(unsigned i)       /* upper bound of the bucket, microseconds */
{
    unsigned lg = i / SUB, sub = i % SUB;

    return lg >= 2 ? ((uint64_t)(4 + sub + 1) << (lg - 2)) : ((uint64_t)1 << (lg + 1));
}

static void hist_add(struct hist *h, uint64_t ns)
{
    h->n++;
    h->sum_ns += ns;
    if (ns > h->max_ns)
        h->max_ns = ns;
    h->b[bucket_of(ns)]++;
}

static void hist_merge(struct hist *d, const struct hist *s)
{
    d->n += s->n;
    d->sum_ns += s->sum_ns;
    if (s->max_ns > d->max_ns)
        d->max_ns = s->max_ns;
    for (unsigned i = 0; i < BUCKETS * SUB; i++)
        d->b[i] += s->b[i];
}

static uint64_t hist_pct(const struct hist *h, double p)
{
    uint64_t want = (uint64_t)(h->n * p / 100.0 + 0.999999), acc = 0;

    for (unsigned i = 0; i < BUCKETS * SUB; i++) {
        acc += h->b[i];
        if (acc >= want)
            return bucket_us(i);
    }
    return h->max_ns / 1000;
}

static void report(const char *mode, const char *dev, unsigned long bs, unsigned qd, const struct hist *h, double secs, uint64_t bytes, const char *extra)
{
    printf("{\"fixture\":\"blk_probe\",\"event\":\"result\",\"mode\":\"%s\",\"dev\":\"%s\",\"bs\":%lu,\"qd\":%u,\"secs\":%.3f,\"ops\":%" PRIu64 ",\"iops\":%.0f,\"mbps\":%.2f,"
           "\"mean_us\":%.1f,\"p50_us\":%" PRIu64 ",\"p90_us\":%" PRIu64 ",\"p99_us\":%" PRIu64 ",\"p999_us\":%" PRIu64 ",\"max_us\":%" PRIu64 "%s}\n",
           mode, dev, bs, qd, secs, h->n, h->n / secs, bytes / secs / 1e6, h->n ? h->sum_ns / 1000.0 / h->n : 0.0, hist_pct(h, 50), hist_pct(h, 90), hist_pct(h, 99), hist_pct(h, 99.9),
           h->max_ns / 1000, extra ? extra : "");
    fflush(stdout);
}

static void err(const char *what)
{
    printf("{\"fixture\":\"blk_probe\",\"event\":\"error\",\"what\":\"%s\",\"errno\":%d}\n", what, errno);
    fflush(stdout);
    exit(2);
}

struct job {
    int fd;
    char *map;
    unsigned long bs;
    uint64_t span, slice0, slice;
    int random, fault;
    double secs;
    unsigned id;
    uint64_t t_end, bytes, seed;
    struct hist h;
};

static uint64_t rnd(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static void *worker(void *arg)
{
    struct job *j = arg;
    char *buf = NULL;
    uint64_t pos = 0, nblk = j->span / j->bs;

    if (!j->fault && posix_memalign((void **)&buf, 4096, j->bs))
        return NULL;
    j->seed = 0x9e3779b97f4a7c15ull ^ ((uint64_t)j->id + 1) * 0xbf58476d1ce4e5b9ull;
    while (now_ns() < j->t_end) {
        uint64_t off, t0, t1;
        ssize_t r;

        if (j->random)
            off = (rnd(&j->seed) % nblk) * j->bs;
        else {
            off = j->slice0 + pos;
            pos += j->bs;
            if (pos + j->bs > j->slice)
                pos = 0;
        }
        t0 = now_ns();
        if (j->fault) {
            volatile char c = *(volatile char *)(j->map + off);

            (void)c;
            r = (ssize_t)j->bs;
        } else
            r = pread(j->fd, buf, j->bs, (off_t)off);
        t1 = now_ns();
        if (r != (ssize_t)j->bs)
            break;
        hist_add(&j->h, t1 - t0);
        j->bytes += j->bs;
    }
    free(buf);
    return NULL;
}

static int run(const char *mode, const char *dev, unsigned long bs, unsigned qd, double secs, uint64_t span, int random, int direct, int fault)
{
    int fd = open(dev, O_RDONLY | (direct ? O_DIRECT : 0));
    struct job *jobs;
    pthread_t *th;
    struct hist all;
    uint64_t bytes = 0, t0;
    char *map = NULL;

    if (fd < 0)
        err("open");
    if (fault) {
        map = mmap(NULL, span, PROT_READ, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED)
            err("mmap");
        if (madvise(map, span, random ? MADV_RANDOM : MADV_NORMAL))
            err("madvise");
    }
    jobs = calloc(qd, sizeof(*jobs));
    th = calloc(qd, sizeof(*th));
    memset(&all, 0, sizeof(all));
    t0 = now_ns();
    for (unsigned i = 0; i < qd; i++) {
        jobs[i] = (struct job){ .fd = fd, .map = map, .bs = bs, .span = span, .random = random, .fault = fault, .id = i, .t_end = t0 + (uint64_t)(secs * 1e9) };
        jobs[i].slice = span / qd / bs * bs;
        jobs[i].slice0 = (uint64_t)i * jobs[i].slice;
        if (pthread_create(&th[i], NULL, worker, &jobs[i]))
            err("pthread_create");
    }
    for (unsigned i = 0; i < qd; i++) {
        pthread_join(th[i], NULL);
        hist_merge(&all, &jobs[i].h);
        bytes += jobs[i].bytes;
    }
    report(mode, dev, bs, qd, &all, (now_ns() - t0) / 1e9, bytes, NULL);
    close(fd);
    return 0;
}

static int fill(const char *dev, uint64_t mib)
{
    int fd = open(dev, O_WRONLY | O_DIRECT);
    char *buf;
    uint64_t off, t0 = now_ns();

    if (fd < 0)
        err("open-wr");
    if (posix_memalign((void **)&buf, 4096, 1 << 20))
        err("memalign");
    for (uint64_t i = 0; i < (1 << 20); i += 8)
        *(uint64_t *)(buf + i) = 0x5a5a5a5a00000001ull + i * 0x100000001b3ull;
    for (off = 0; off < mib << 20; off += 1 << 20)
        if (pwrite(fd, buf, 1 << 20, (off_t)off) != (1 << 20))
            err("pwrite");
    fsync(fd);
    printf("{\"fixture\":\"blk_probe\",\"event\":\"filled\",\"dev\":\"%s\",\"mib\":%" PRIu64 ",\"secs\":%.2f}\n", dev, mib, (now_ns() - t0) / 1e9);
    fflush(stdout);
    close(fd);
    return 0;
}

static int set_ra(const char *dev, unsigned kb)
{
    char path[256], val[32];
    const char *name = strrchr(dev, '/');
    int fd;

    name = name ? name + 1 : dev;
    snprintf(path, sizeof(path), "/sys/block/%s/queue/read_ahead_kb", name);
    fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    snprintf(val, sizeof(val), "%u", kb);
    if (write(fd, val, strlen(val)) < 0) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int buf_seq(const char *dev, uint64_t mib, unsigned ra_kb)
{
    int fd;
    char *buf;
    uint64_t off, t0, t1;
    struct hist h;
    char extra[64];

    if (ra_kb && set_ra(dev, ra_kb))
        err("set-ra");
    fd = open(dev, O_RDONLY);
    if (fd < 0)
        err("open");
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    if (posix_memalign((void **)&buf, 4096, 1 << 20))
        err("memalign");
    memset(&h, 0, sizeof(h));
    t0 = now_ns();
    for (off = 0; off < mib << 20; off += 1 << 20) {
        uint64_t a = now_ns();

        if (pread(fd, buf, 1 << 20, (off_t)off) != (1 << 20))
            err("pread");
        hist_add(&h, now_ns() - a);
    }
    t1 = now_ns();
    snprintf(extra, sizeof(extra), ",\"ra_kb\":%u", ra_kb);
    report("buf", dev, 1 << 20, 1, &h, (t1 - t0) / 1e9, mib << 20, extra);
    close(fd);
    return 0;
}

static int devs(void)
{
    DIR *d = opendir("/sys/block");
    struct dirent *e;

    if (!d)
        err("opendir-sys-block");
    while ((e = readdir(d)) != NULL) {
        char path[300], buf[64] = "";
        int fd;
        ssize_t n;

        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "/sys/block/%s/size", e->d_name);
        fd = open(path, O_RDONLY);
        if (fd >= 0) {
            n = read(fd, buf, sizeof(buf) - 1);
            if (n > 0)
                buf[n > 0 ? n - 1 : 0] = 0;
            close(fd);
        }
        printf("{\"fixture\":\"blk_probe\",\"event\":\"dev\",\"name\":\"%s\",\"sectors\":\"%s\",\"devnode\":%d}\n", e->d_name, buf, access(path + 0, F_OK) == 0);
    }
    closedir(d);
    fflush(stdout);
    return 0;
}

/* The guest has no udev: a /dev/<name> that is missing gets a node made from /sys/block/<name>/dev under /mnt (as fixtures/thrash_probe.c does). */
static const char *node(const char *dev, char *out, size_t n)
{
    const char *name = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;
    char path[96], text[32];
    unsigned maj, min;
    FILE *f;

    if (access(dev, F_OK) == 0)
        return dev;
    snprintf(path, sizeof(path), "/sys/block/%s/dev", name);
    f = fopen(path, "r");
    if (f == NULL || fgets(text, sizeof(text), f) == NULL || sscanf(text, "%u:%u", &maj, &min) != 2) {
        if (f != NULL)
            fclose(f);
        return dev;
    }
    fclose(f);
    snprintf(out, n, "/mnt/%s", name);
    unlink(out);
    return mknod(out, S_IFBLK | 0600, makedev(maj, min)) == 0 ? out : dev;
}

int main(int argc, char **argv)
{
    char nb[96];

    if (argc >= 2 && !strcmp(argv[1], "devs"))
        return devs();
    if (argc < 3)
        err("usage");
    argv[2] = (char *)node(argv[2], nb, sizeof(nb));
    if (!strcmp(argv[1], "fill") && argc >= 4)
        return fill(argv[2], strtoull(argv[3], NULL, 0));
    if ((!strcmp(argv[1], "rand") || !strcmp(argv[1], "seq")) && argc >= 7)
        return run(argv[1], argv[2], strtoul(argv[3], NULL, 0), (unsigned)strtoul(argv[4], NULL, 0), atof(argv[5]), strtoull(argv[6], NULL, 0) << 20, !strcmp(argv[1], "rand"),
                   argc > 7 ? atoi(argv[7]) : 1, 0);
    if (!strcmp(argv[1], "fault") && argc >= 7)
        return run("fault", argv[2], 4096, (unsigned)strtoul(argv[3], NULL, 0), atof(argv[4]), strtoull(argv[5], NULL, 0) << 20, atoi(argv[6]), 0, 1);
    if (!strcmp(argv[1], "buf") && argc >= 4)
        return buf_seq(argv[2], strtoull(argv[3], NULL, 0), argc > 4 ? (unsigned)strtoul(argv[4], NULL, 0) : 0);
    if (!strcmp(argv[1], "swapin") && argc >= 6)
        return swapin(argv[2], strtoull(argv[3], NULL, 0), (unsigned)strtoul(argv[4], NULL, 0), argv[5], argc > 6 ? argv[6] : "");
    err("usage");
    return 2;
}
