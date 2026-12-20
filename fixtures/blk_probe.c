/*
 * blk_probe: guest block-device read probe for the LKL virtio-blk path (scripts/core-blkprobe.py), also runnable natively on any Linux for the baseline.
 *
 *   blk_probe fill  <dev> <MiB>                          write a non-zero pattern (reads of a sparse image would be answered without a device read)
 *   blk_probe rand  <dev> <bs> <qd> <secs> <MiB> [dir]   <qd> threads, each pread()s random aligned <bs> blocks of the first <MiB>; dir=1 (default) O_DIRECT, 0 buffered
 *   blk_probe seq   <dev> <bs> <qd> <secs> <MiB> [dir]   <qd> threads, each reads its own slice of the span sequentially in <bs> blocks (wraps)
 *   blk_probe fault <dev> <threads> <secs> <MiB> <random 0|1|2>  mmap the device read-only; threads touch one byte per page: 0 sequential with read-around, 1 random pages with MADV_RANDOM, 2 random pages with read-around
 *   blk_probe buf   <dev> <MiB> [ra_kb] [chunk_kb]       buffered sequential read() of the span through the page cache (cache dropped first) in chunk_kb calls (default 1024: a game's fread is 4 KiB); optionally sets read_ahead_kb first
 *   blk_probe swapin <dev> <MiB> <threads> <seq|rand|run16|slotseq> [knobs]   swap-in cost: mkswap+swapon <dev>, fill <MiB> of incompressible anonymous memory, MADV_PAGEOUT all of it, then <threads> threads
 *                                                          touch every page once (seq = ascending, rand = a random permutation, run16 = random 16-page runs, ascending inside a run, slotseq = pages evicted one by one in a random order and touched in that order: consecutive swap slots, scattered addresses) while the
 *                                                          touch latency and the /proc/vmstat deltas are taken.  knobs = comma list of page-cluster=N, vma_ra=0|1, vma_ra_order=N, ra_kb=N (the swap
 *                                                          disk's read_ahead_kb).  zswap is switched off: this is the disk path.  (scripts/core-swapin.py, docs/PS5_SWAP_LATENCY.md)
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
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define BUCKETS 64                      /* log2 microsecond buckets with 4 sub-buckets: 0..2^16 us */
#define SUB 4

static uint64_t vmstat(const char *key);   /* /proc/vmstat counter (below) */
static int put(const char *path, const char *val);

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
    uint64_t bytes = 0, t0, pgin0 = vmstat("pgpgin");
    char *map = NULL, extra[64];

    if (fd < 0)
        err("open");
    if (fault) {
        put("/proc/sys/vm/drop_caches", "3");         /* a cold page cache, or the run measures memory */
        map = mmap(NULL, span, PROT_READ, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED)
            err("mmap");
        if (madvise(map, span, random == 1 ? MADV_RANDOM : MADV_NORMAL))      /* 2: random offsets WITH the kernel's read-around (a game's mapped paks) */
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
    snprintf(extra, sizeof(extra), ",\"pgpgin_kb\":%" PRIu64, vmstat("pgpgin") - pgin0);       /* what the device was asked for, to compare with the bytes the threads used */
    report(mode, dev, bs, qd, &all, (now_ns() - t0) / 1e9, bytes, extra);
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

static int buf_seq(const char *dev, uint64_t mib, unsigned ra_kb, unsigned chunk_kb)
{
    int fd;
    char *buf;
    uint64_t off, t0, t1;
    struct hist h;
    char extra[96];
    const uint64_t chunk = (uint64_t)(chunk_kb ? chunk_kb : 1024) << 10;

    if (ra_kb && set_ra(dev, ra_kb))
        err("set-ra");
    fd = open(dev, O_RDONLY);
    if (fd < 0)
        err("open");
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    if (posix_memalign((void **)&buf, 4096, chunk))
        err("memalign");
    memset(&h, 0, sizeof(h));
    t0 = now_ns();
    for (off = 0; off < mib << 20; off += chunk) {
        uint64_t a = now_ns();

        if (pread(fd, buf, chunk, (off_t)off) != (ssize_t)chunk)
            err("pread");
        hist_add(&h, now_ns() - a);
    }
    t1 = now_ns();
    snprintf(extra, sizeof(extra), ",\"ra_kb\":%u,\"chunk_kb\":%u", ra_kb, (unsigned)(chunk >> 10));
    report("buf", dev, chunk, 1, &h, (t1 - t0) / 1e9, mib << 20, extra);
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

/* ---- swapin ---- */
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

static uint64_t vmstat(const char *key)
{
    char line[128];
    size_t kl = strlen(key);
    uint64_t v = 0;
    FILE *f = fopen("/proc/vmstat", "r");

    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        if (!strncmp(line, key, kl) && line[kl] == ' ') {
            v = strtoull(line + kl + 1, NULL, 10);
            break;
        }
    }
    if (f != NULL)
        fclose(f);
    return v;
}

static uint64_t smaps_swap_kb(void)
{
    char line[128];
    uint64_t v = 0;
    FILE *f = fopen("/proc/self/smaps_rollup", "r");

    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (!strncmp(line, "Swap:", 5))
            v = strtoull(line + 5, NULL, 10);
    if (f != NULL)
        fclose(f);
    return v;
}

static int put(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY), rc;

    if (fd < 0)
        return -1;
    rc = write(fd, val, strlen(val)) == (ssize_t)strlen(val) ? 0 : -1;
    close(fd);
    return rc;
}

static int get(const char *path)
{
    char b[32] = "";
    FILE *f = fopen(path, "r");

    if (f == NULL)
        return -1;
    if (fgets(b, sizeof(b), f) == NULL)
        b[0] = 0;
    fclose(f);
    return b[0] == 't' ? 1 : b[0] == 'f' ? 0 : atoi(b);       /* kstrtobool files read "true"/"false" */
}

struct sjob {
    volatile char *base;
    uint32_t *order;                    /* page indexes this thread touches, in order */
    uint64_t n, seed;
    struct hist h;
    pthread_barrier_t *go;
};

static void *swap_worker(void *arg)
{
    struct sjob *j = arg;
    volatile char sink = 0;

    pthread_barrier_wait(j->go);
    for (uint64_t i = 0; i < j->n; i++) {
        uint64_t t0 = now_ns();

        sink += j->base[(uint64_t)j->order[i] * 4096];
        hist_add(&j->h, now_ns() - t0);
    }
    (void)sink;
    return NULL;
}

static int swapin(const char *dev, uint64_t mib, unsigned threads, const char *pattern, const char *knobs)
{
    uint64_t pages = mib << 8, per, seed = 0x9e3779b97f4a7c15ull;
    char *mem, ks[256], extra[512], path[160];
    uint32_t hdr[3];
    unsigned char *page = calloc(1, 4096);
    struct sjob *jobs;
    pthread_t *tid;
    pthread_barrier_t go;
    struct hist all;
    int fd, pat = !strcmp(pattern, "seq") ? 0 : !strcmp(pattern, "rand") ? 1 : !strcmp(pattern, "slotseq") ? 3 : 2;
    uint32_t *perm_all = NULL;
    uint64_t in0, ra0, rah0, maj0, out0, t0, t1, swapped = 0;
    const char *name = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;

    if (threads == 0 || pages < threads * 64)
        err("swapin-args");
    per = pages / threads;
    pages = per * threads;
    put("/sys/module/zswap/parameters/enabled", "N");
    snprintf(ks, sizeof(ks), "%s", knobs ? knobs : "");
    for (char *tok = strtok(ks, ","); tok != NULL; tok = strtok(NULL, ",")) {
        char *eq = strchr(tok, '=');

        if (eq == NULL)
            continue;
        *eq++ = 0;
        if (!strcmp(tok, "page-cluster"))
            put("/proc/sys/vm/page-cluster", eq);
        else if (!strcmp(tok, "vma_ra"))
            put("/sys/kernel/mm/swap/vma_ra_enabled", atoi(eq) ? "true" : "false");
        else if (!strcmp(tok, "vma_ra_order"))
            put("/sys/kernel/mm/swap/vma_ra_max_order", eq);
        else if (!strcmp(tok, "ra_kb")) {
            snprintf(path, sizeof(path), "/sys/block/%s/queue/read_ahead_kb", name);
            put(path, eq);
        }
    }
    swapoff(dev);
    fd = open(dev, O_RDWR);
    if (fd < 0)
        err("open-swap");
    uint64_t dev_pages = (uint64_t)lseek(fd, 0, SEEK_END) / 4096;

    hdr[0] = 1;
    hdr[1] = (uint32_t)(dev_pages - 1);
    hdr[2] = 0;
    memcpy(page + 1024, hdr, sizeof(hdr));
    memcpy(page + 4096 - 10, "SWAPSPACE2", 10);
    if (pwrite(fd, page, 4096, 0) != 4096)
        err("mkswap");
    close(fd);
    if (swapon(dev, 0) != 0)
        err("swapon");
    mem = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED)
        err("mmap");
    for (uint64_t i = 0; i < pages * 512; i++)                /* incompressible and never the zero page */
        ((uint64_t *)mem)[i] = rnd(&seed) | 1;
    out0 = vmstat("pswpout");
    unsigned char *vec = malloc(pages);

    if (vec == NULL)
        err("alloc");
    if (pat == 3) {                                         /* slotseq: page out one page at a time in a random order, so the swap slots follow the permutation and the addresses do not */
        perm_all = malloc(pages * sizeof(uint32_t));
        if (perm_all == NULL)
            err("alloc");
        for (uint64_t k = 0; k < pages; k++)
            perm_all[k] = (uint32_t)k;
        for (uint64_t k = pages - 1; k > 0; k--) {
            uint64_t r = rnd(&seed) % (k + 1);
            uint32_t x = perm_all[k];

            perm_all[k] = perm_all[r];
            perm_all[r] = x;
        }
        for (uint64_t k = 0; k < pages; k++)
            madvise(mem + (uint64_t)perm_all[k] * 4096, 4096, MADV_PAGEOUT);
    }
    for (int round = 0; round < 8; round++) {
        uint64_t resident = 0;

        for (uint64_t off = 0; off < pages * 4096; off += 8ull << 20)
            madvise(mem + off, (pages * 4096 - off) < (8ull << 20) ? pages * 4096 - off : 8ull << 20, MADV_PAGEOUT);
        for (int w = 0; w < 600; w++) {                      /* the writes complete in the background: wait until the pages are all out */
            swapped = smaps_swap_kb();
            if (swapped >= pages * 4 * 98 / 100)
                break;
            usleep(200000);
        }
        sync();
        if (mincore(mem, pages * 4096, vec) != 0)
            err("mincore");
        for (uint64_t p = 0; p < pages; p++)
            resident += vec[p] & 1;
        if (resident * 100 <= pages)
            break;
        /* what is still resident is clean swap cache (written, not yet reclaimed): map those pages, then page them out again; a clean swap-cache page is freed without I/O */
        for (uint64_t p = 0; p < pages; p++)
            if (vec[p] & 1)
                (void)*(volatile char *)(mem + p * 4096);
    }
    free(vec);
    in0 = vmstat("pswpin");
    ra0 = vmstat("swap_ra");
    rah0 = vmstat("swap_ra_hit");
    maj0 = vmstat("pgmajfault");
    jobs = calloc(threads, sizeof(*jobs));
    tid = calloc(threads, sizeof(*tid));
    pthread_barrier_init(&go, NULL, threads + 1);
    for (unsigned t = 0; t < threads; t++) {
        struct sjob *j = &jobs[t];
        uint64_t lo = t * per;

        j->base = mem;
        j->n = per;
        j->go = &go;
        j->order = malloc(per * sizeof(uint32_t));
        if (j->order == NULL)
            err("alloc");
        if (pat == 3) {                                      /* the slice of the eviction order: consecutive swap slots, scattered addresses */
            for (uint64_t k = 0; k < per; k++)
                j->order[k] = perm_all[lo + k];
        } else if (pat == 2) {                               /* runs of 16: permute the runs, keep each run ascending */
            uint64_t runs = per / 16, k = 0;
            uint32_t *perm = malloc(runs * sizeof(uint32_t));

            for (uint64_t r = 0; r < runs; r++)
                perm[r] = (uint32_t)r;
            for (uint64_t r = runs - 1; r > 0; r--) {
                uint64_t s = rnd(&seed) % (r + 1);
                uint32_t x = perm[r];

                perm[r] = perm[s];
                perm[s] = x;
            }
            for (uint64_t r = 0; r < runs; r++)
                for (unsigned q = 0; q < 16; q++)
                    j->order[k++] = (uint32_t)(lo + perm[r] * 16ull + q);
            for (; k < per; k++)
                j->order[k] = (uint32_t)(lo + k);
            free(perm);
        } else {
            for (uint64_t k = 0; k < per; k++)
                j->order[k] = (uint32_t)(lo + k);
            if (pat == 1)
                for (uint64_t k = per - 1; k > 0; k--) {
                    uint64_t s = rnd(&seed) % (k + 1);
                    uint32_t x = j->order[k];

                    j->order[k] = j->order[s];
                    j->order[s] = x;
                }
        }
        if (pthread_create(&tid[t], NULL, swap_worker, j) != 0)
            err("pthread_create");
    }
    pthread_barrier_wait(&go);
    t0 = now_ns();
    for (unsigned t = 0; t < threads; t++)
        pthread_join(tid[t], NULL);
    t1 = now_ns();
    memset(&all, 0, sizeof(all));
    for (unsigned t = 0; t < threads; t++)
        hist_merge(&all, &jobs[t].h);
    snprintf(extra, sizeof(extra),
             ",\"pattern\":\"%s\",\"threads\":%u,\"mib\":%" PRIu64 ",\"knobs\":\"%s\",\"swapped_kb\":%" PRIu64 ",\"pswpout\":%" PRIu64 ",\"pswpin\":%" PRIu64 ",\"swap_ra\":%" PRIu64
             ",\"swap_ra_hit\":%" PRIu64 ",\"pgmajfault\":%" PRIu64 ",\"page_cluster\":%d,\"vma_ra\":%d,\"ra_kb\":%d,\"elapsed_ms\":%.1f,\"pages_per_s\":%.0f",
             pattern, threads, mib, knobs ? knobs : "", swapped, vmstat("pswpout") - out0, vmstat("pswpin") - in0, vmstat("swap_ra") - ra0, vmstat("swap_ra_hit") - rah0,
             vmstat("pgmajfault") - maj0, get("/proc/sys/vm/page-cluster"), get("/sys/kernel/mm/swap/vma_ra_enabled"),
             (snprintf(path, sizeof(path), "/sys/block/%s/queue/read_ahead_kb", name), get(path)), (t1 - t0) / 1e6, pages / ((t1 - t0) / 1e9));
    report("swapin", dev, 4096, threads, &all, (t1 - t0) / 1e9, pages * 4096, extra);
    swapoff(dev);
    return 0;
}

/* coldanon: a game loading levels next to idle programs.  <anon_MiB> of incompressible anonymous memory is written once and never touched again (the cold Discord / steamwebhelper / plasma heaps),
 * then <passes> sequential buffered passes read the first <file_MiB> of <dev> in 64 KiB calls (a level's files, read again at the next load) while the page cache is short of memory.  knobs: swappiness=N,
 * ra_kb=N.  <swapdev> (a raw disk, written with a swap header) is the swap space.  Per pass: elapsed, the file pages that had to be read again (workingset_refault_file), pswpout, pgpgin. */
static int coldanon(const char *dev, const char *swapdev, uint64_t anon_mib, uint64_t file_mib, unsigned passes, const char *knobs)
{
    char ks[256], path[160];
    const char *name = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;
    uint64_t seed = 0x2545f4914f6cdd1dull, total0, t_all, t_anon;
    char *mem, *buf;
    int fd;
    const uint64_t pages = anon_mib << 8, swap_pages = (anon_mib + 64) << 8;
    unsigned char hdr[4096];
    uint32_t h[3];

    snprintf(ks, sizeof(ks), "%s", knobs ? knobs : "");
    for (char *tok = strtok(ks, ","); tok != NULL; tok = strtok(NULL, ",")) {
        char *eq = strchr(tok, '=');

        if (eq == NULL)
            continue;
        *eq++ = 0;
        if (!strcmp(tok, "swappiness"))
            put("/proc/sys/vm/swappiness", eq);
        else if (!strcmp(tok, "ra_kb")) {
            snprintf(path, sizeof(path), "/sys/block/%s/queue/read_ahead_kb", name);
            put(path, eq);
        }
    }
    put("/sys/module/zswap/parameters/enabled", "N");
    swapoff(swapdev);
    fd = open(swapdev, O_RDWR);
    if (fd < 0)
        err("swapdev");
    memset(hdr, 0, sizeof(hdr));
    h[0] = 1;
    h[1] = (uint32_t)(swap_pages - 1);
    h[2] = 0;
    memcpy(hdr + 1024, h, sizeof(h));
    memcpy(hdr + 4096 - 10, "SWAPSPACE2", 10);
    if (pwrite(fd, hdr, 4096, 0) != 4096)
        err("mkswap");
    close(fd);
    if (swapon(swapdev, 0) != 0)
        err("swapon");
    mem = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED)
        err("mmap");
    for (uint64_t i = 0; i < pages * 512; i++)
        ((uint64_t *)mem)[i] = rnd(&seed) | 1;
    put("/proc/sys/vm/drop_caches", "3");
    fd = open(dev, O_RDONLY);
    if (fd < 0 || posix_memalign((void **)&buf, 4096, 65536))
        err("open");
    total0 = now_ns();
    for (unsigned pass = 0; pass < passes; pass++) {
        uint64_t t0 = now_ns(), rf0 = vmstat("workingset_refault_file"), so0 = vmstat("pswpout"), pi0 = vmstat("pgpgin"), si0 = vmstat("pswpin");

        for (uint64_t off = 0; off < file_mib << 20; off += 65536)
            if (pread(fd, buf, 65536, (off_t)off) != 65536)
                err("pread");
        printf("{\"fixture\":\"blk_probe\",\"event\":\"coldpass\",\"pass\":%u,\"elapsed_ms\":%.1f,\"refault_file_pages\":%" PRIu64 ",\"pswpout\":%" PRIu64 ",\"pswpin\":%" PRIu64 ",\"pgpgin_kb\":%" PRIu64 "}\n",
               pass, (now_ns() - t0) / 1e6, vmstat("workingset_refault_file") - rf0, vmstat("pswpout") - so0, vmstat("pswpin") - si0, vmstat("pgpgin") - pi0);
        fflush(stdout);
    }
    t_all = now_ns() - total0;
    t_anon = now_ns();
    for (uint64_t i = 0; i < pages; i++)                        /* the idle program wakes up: what its memory costs to get back */
        (void)*(volatile char *)(mem + i * 4096);
    t_anon = now_ns() - t_anon;
    snprintf(path, sizeof(path), ",\"anon_mib\":%" PRIu64 ",\"file_mib\":%" PRIu64 ",\"passes\":%u,\"knobs\":\"%s\",\"swappiness\":%d,\"ra_kb\":%d,\"passes_ms\":%.1f,\"anon_wake_ms\":%.1f,\"pswpout\":%" PRIu64,
             anon_mib, file_mib, passes, knobs ? knobs : "", get("/proc/sys/vm/swappiness"), (snprintf(ks, sizeof(ks), "/sys/block/%s/queue/read_ahead_kb", name), get(ks)),
             t_all / 1e6, t_anon / 1e6, vmstat("pswpout"));
    {
        struct hist hh;

        memset(&hh, 0, sizeof(hh));
        hist_add(&hh, t_all);
        report("coldanon", dev, 65536, 1, &hh, t_all / 1e9, passes * (file_mib << 20), path);
    }
    swapoff(swapdev);
    return 0;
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
        return buf_seq(argv[2], strtoull(argv[3], NULL, 0), argc > 4 ? (unsigned)strtoul(argv[4], NULL, 0) : 0, argc > 5 ? (unsigned)strtoul(argv[5], NULL, 0) : 0);
    if (!strcmp(argv[1], "swapin") && argc >= 6)
        return swapin(argv[2], strtoull(argv[3], NULL, 0), (unsigned)strtoul(argv[4], NULL, 0), argv[5], argc > 6 ? argv[6] : "");
    if (!strcmp(argv[1], "coldanon") && argc >= 7) {
        char nb2[96];

        return coldanon(argv[2], node(argv[3], nb2, sizeof(nb2)), strtoull(argv[4], NULL, 0), strtoull(argv[5], NULL, 0), (unsigned)strtoul(argv[6], NULL, 0), argc > 7 ? argv[7] : "");
    }
    err("usage");
    return 2;
}
