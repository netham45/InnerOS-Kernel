/* SPDX-License-Identifier: MIT */
/*
 * thrash_probe: the page-cache / swap behaviour of the guest kernel under a game-load-shaped memory squeeze, one JSON line per phase.
 *
 *   thrash_probe run LRU_GEN ROTATIONAL HOT_MIB COLD_MIB ANON_MIB OPS [DATA_DEV SWAP_DEV]
 *
 * Two threads share the guest's RAM, which is smaller than what they use together (the shape of a BL4 load on a 5 GiB guest):
 *   loader  streams COLD_MIB of a block device through a read mapping, over and over (a game reading its paks: every page is used once, then it is cache that should not push
 *           the working set out);
 *   game    makes OPS random page accesses, 70 % to a HOT_MIB read mapping of the same device (the engine's hot files; a page touched again is the signal a kernel needs to
 *           keep it) and 30 % read-modify-write to ANON_MIB of anonymous memory (what swap holds).
 * The block device is mapped, not a filesystem file, so the pages are page cache of a disk exactly like a mapped game file, and the whole run needs no filesystem on the data disk.
 *
 * Before the run the program sets what a Linux VM on SSD storage would have: /sys/kernel/mm/lru_gen/enabled (LRU_GEN 1 = "y", 0 = "n": the classic two-list LRU) and
 * /sys/block/<swap>/queue/rotational (ROTATIONAL 1 / 0; -1 on either = leave the kernel's own default and print it) BEFORE swapon, because the kernel reads the flag once, at swapon (SWP_SOLIDSTATE, nr_rotate_swap: VMA read-ahead against
 * cluster read-ahead).  It writes the swap header, swapon()s the swap device, drops the page cache, runs, and prints the /proc/vmstat deltas and the game thread's elapsed time.
 * The result line is what the VM test compares.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024ull * 1024ull)
#define PAGE 4096ull

static volatile int g_stop;
static unsigned char *g_file;           /* the mapped data device */
static size_t g_hot, g_cold;            /* bytes */
static unsigned char *g_anon;
static size_t g_anon_bytes;
static uint64_t g_ops, g_loader_pages;
static uint64_t g_lat_hist[48], g_lat_slow_n, g_lat_slow_sum, g_lat_max;
static unsigned g_fill_pct = 50;
static uint64_t g_seqread_mib;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t rng(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

static int write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    ssize_t n;

    if (fd < 0)
        return -errno;
    n = write(fd, text, strlen(text));
    close(fd);
    return n < 0 ? -errno : 0;
}

struct vm { const char *name; uint64_t v; };
static struct vm g_keys[] = {
    { "pgmajfault", 0 }, { "workingset_refault_file", 0 }, { "workingset_refault_anon", 0 }, { "workingset_activate_file", 0 },
    { "pswpin", 0 }, { "pswpout", 0 }, { "pgscan_kswapd", 0 }, { "pgscan_direct", 0 }, { "pgsteal_kswapd", 0 }, { "pgsteal_direct", 0 },
    { "allocstall_normal", 0 }, { "allocstall_movable", 0 }, { "zswpin", 0 }, { "zswpout", 0 }, { "pgpgin", 0 }, { "pgpgout", 0 }, { "swap_ra", 0 }, { "swap_ra_hit", 0 },
};
#define NKEYS (sizeof(g_keys) / sizeof(g_keys[0]))

static void read_vmstat(uint64_t *out)
{
    char line[256];
    FILE *f = fopen("/proc/vmstat", "r");

    for (size_t i = 0; i < NKEYS; i++)
        out[i] = 0;
    if (f == NULL)
        return;
    while (fgets(line, sizeof(line), f) != NULL) {
        char name[64];
        unsigned long long v;

        if (sscanf(line, "%63s %llu", name, &v) != 2)
            continue;
        for (size_t i = 0; i < NKEYS; i++)
            if (!strcmp(name, g_keys[i].name))
                out[i] = v;
    }
    fclose(f);
}

static uint64_t psi_memory_some_us(void)
{
    char line[256];
    unsigned long long total = 0;
    FILE *f = fopen("/proc/pressure/memory", "r");

    if (f == NULL)
        return 0;
    while (fgets(line, sizeof(line), f) != NULL)
        if (!strncmp(line, "some ", 5)) {
            char *p = strstr(line, "total=");
            if (p != NULL)
                total = strtoull(p + 6, NULL, 10);
        }
    fclose(f);
    return total;
}

static void *loader(void *arg)
{
    volatile unsigned char sink = 0;
    size_t pos = 0;

    (void)arg;
    while (!g_stop) {
        for (size_t i = 0; i < 32 && !g_stop; i++) {            /* 128 KiB a pass, like a pak read */
            sink ^= g_file[g_hot + pos];
            pos += PAGE;
            if (pos >= g_cold)
                pos = 0;
            g_loader_pages++;
        }
    }
    (void)sink;
    return NULL;
}

static void *game(void *arg)
{
    uint64_t s = 0x9e3779b97f4a7c15ull;
    volatile unsigned char sink = 0;
    size_t hot_pages = g_hot / PAGE, anon_pages = g_anon_bytes / PAGE;

    (void)arg;
    for (uint64_t i = 0; i < g_ops; i++) {
        uint64_t r = rng(&s);

        if (r % 10 < 7) {
            /* zipf-ish: a quarter of the hot set takes 3/4 of its accesses */
            size_t page = (r >> 8) % 4 ? (size_t)((r >> 16) % (hot_pages / 4)) : (size_t)((r >> 16) % hot_pages);
            sink ^= g_file[page * PAGE];
        } else {
            size_t page = (r >> 8) % 4 ? (size_t)((r >> 16) % (anon_pages / 4)) : (size_t)((r >> 16) % anon_pages);
            {
                struct timespec a, b;
                uint64_t d;

                clock_gettime(CLOCK_MONOTONIC, &a);
                g_anon[page * PAGE] += 1;
                clock_gettime(CLOCK_MONOTONIC, &b);
                d = (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ull + (uint64_t)(b.tv_nsec - a.tv_nsec);
                if (d > 50000) {
                    int bucket = 63 - __builtin_clzll(d);
                    g_lat_slow_n++;
                    g_lat_slow_sum += d;
                    g_lat_hist[bucket < 48 ? bucket : 47]++;
                    if (d > g_lat_max)
                        g_lat_max = d;
                }
            }
        }
    }
    (void)sink;
    g_stop = 1;
    return NULL;
}

static int mkswap_dev(const char *dev, uint64_t pages)
{
    unsigned char *page = calloc(1, PAGE);
    int fd = open(dev, O_WRONLY);
    uint32_t *hdr;

    if (fd < 0 || page == NULL)
        return -errno;
    hdr = (uint32_t *)(page + 1024);
    hdr[0] = 1;                                         /* version */
    hdr[1] = (uint32_t)(pages - 1);                     /* last_page */
    hdr[2] = 0;                                         /* nr_badpages */
    memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
    if (pwrite(fd, page, PAGE, 0) != (ssize_t)PAGE) {
        close(fd);
        return -errno;
    }
    close(fd);
    free(page);
    return 0;
}

/* The device node: /dev/NAME when devtmpfs has it, else one made from /sys/block/NAME/dev under /mnt (the scratch ext4; /tmp may be nodev) (the fixture init does not run udev). */
static const char *dev_node(const char *dev, char *out, size_t n)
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

static int read_int(const char *path)
{
    char text[32];
    FILE *f = fopen(path, "r");
    int v = -1;

    if (f != NULL && fgets(text, sizeof(text), f) != NULL)
        v = atoi(text);
    if (f != NULL)
        fclose(f);
    return v;
}

static void emit_err(const char *what, int err)
{
    printf("{\"fixture\":\"thrash_probe\",\"event\":\"error\",\"what\":\"%s\",\"errno\":%d}\n", what, err);
    fflush(stdout);
}

static uint64_t meminfo_kb(const char *key)
{
    char line[160];
    FILE *f = fopen("/proc/meminfo", "r");
    uint64_t v = 0;

    if (f == NULL)
        return 0;
    while (fgets(line, sizeof(line), f) != NULL)
        if (!strncmp(line, key, strlen(key)))
            v = strtoull(line + strlen(key), NULL, 10);
    fclose(f);
    return v;
}

/* The anonymous memory: every page gets g_fill_pct percent random bytes and the rest zeros, with a nonzero first word, so zswap neither sees same-filled pages (a memset) nor
 * incompressible ones: a title's heap compresses about 2-3x with zstd; 50 is the default (about 2x). */
static void fill_anon(void)
{
    uint64_t s = 0x2545f4914f6cdd1dull;
    size_t random_bytes = (size_t)(PAGE * (g_fill_pct > 100 ? 100 : g_fill_pct) / 100);

    for (size_t p = 0; p < g_anon_bytes / PAGE; p++) {
        uint64_t *w = (uint64_t *)(g_anon + p * PAGE);

        for (size_t i = 0; i < random_bytes / 8; i++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            w[i] = s;
        }
        memset((char *)w + (random_bytes & ~7ull), 0, PAGE - (random_bytes & ~7ull));
        w[0] |= 1;
    }
}

/* What the kernel runs with before any knob: the controls a memory-starved guest cares about, as one event. */
static void print_defaults(const char *data_dev)
{
    static const char *const paths[] = {
        "/proc/sys/vm/swappiness", "/proc/sys/vm/page-cluster", "/proc/sys/vm/watermark_scale_factor", "/proc/sys/vm/min_free_kbytes", "/proc/sys/vm/vfs_cache_pressure",
        "/proc/sys/vm/watermark_boost_factor", "/proc/sys/vm/dirty_ratio", "/proc/sys/vm/dirty_background_ratio", "/proc/sys/vm/compaction_proactiveness", "/proc/sys/vm/overcommit_memory",
        "/sys/module/zswap/parameters/enabled", "/sys/module/zswap/parameters/compressor", "/sys/module/zswap/parameters/zpool", "/sys/module/zswap/parameters/max_pool_percent",
        "/sys/module/zswap/parameters/accept_threshold_percent", "/sys/module/zswap/parameters/shrinker_enabled", "/sys/module/zswap/parameters/same_filled_pages_enabled",
        "/sys/module/zswap/parameters/non_same_filled_pages_enabled", "/sys/kernel/mm/transparent_hugepage/enabled", "/sys/kernel/mm/ksm/run", "/sys/kernel/mm/lru_gen/enabled",
        "/sys/kernel/mm/lru_gen/min_ttl_ms", "/sys/kernel/mm/swap/vma_ra_enabled", "/sys/kernel/mm/swap/vma_ra_max_order",
    };
    char path[160], back[96];

    printf("{\"fixture\":\"thrash_probe\",\"event\":\"defaults\"");
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        FILE *f = fopen(paths[i], "r");

        back[0] = 0;
        if (f != NULL && fgets(back, sizeof(back), f) != NULL)
            back[strcspn(back, "\n")] = 0;
        {
            const char *base = strrchr(paths[i], '/') + 1;
            const char *prefix = strstr(paths[i], "zswap/") ? "zswap_" : strstr(paths[i], "transparent_hugepage/") ? "thp_" : strstr(paths[i], "lru_gen/") ? "lru_gen_" :
                                 strstr(paths[i], "/ksm/") ? "ksm_" : strstr(paths[i], "/swap/") ? "swap_" : "";

            printf(",\"%s%s\":\"%s\"", prefix, base, f ? back : "absent");
        }
        if (f != NULL)
            fclose(f);
    }
    snprintf(path, sizeof(path), "/sys/block/%s/queue/read_ahead_kb", strrchr(data_dev, '/') + 1);
    {
        FILE *f = fopen(path, "r");

        back[0] = 0;
        if (f != NULL && fgets(back, sizeof(back), f) != NULL)
            back[strcspn(back, "\n")] = 0;
        printf(",\"read_ahead_kb\":\"%s\"", f ? back : "absent");
        if (f != NULL)
            fclose(f);
    }
    printf("}\n");
    fflush(stdout);
}

/* KNOBS: comma separated key=value pairs applied before swapon, each a stock Linux control: zswap.NAME (/sys/module/zswap/parameters/NAME: max_pool_percent, compressor,
 * shrinker_enabled, accept_threshold_percent, same_filled_pages_enabled, ...), vm.NAME (/proc/sys/vm/NAME: swappiness, page-cluster, watermark_scale_factor, min_free_kbytes, vfs_cache_pressure, ...),
 * ra_kb (the data disk's read_ahead_kb), thp (transparent_hugepage/enabled), ksm (/sys/kernel/mm/ksm/run), mglru_ttl (lru_gen/min_ttl_ms).  Each is echoed with what the kernel read back, or an error. */
static void apply_knobs(const char *knobs, const char *data_dev)
{
    char buf[512], path[160], back[64];
    char *save = NULL;

    snprintf(buf, sizeof(buf), "%s", knobs);
    for (char *tok = strtok_r(buf, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        int e;
        FILE *f;

        if (eq == NULL)
            continue;
        *eq = 0;
        if (!strcmp(tok, "seqread")) {                       /* not a kernel control either: MiB of the data disk to read sequentially before the squeeze */
            g_seqread_mib = strtoull(eq + 1, NULL, 10);
            continue;
        }
        if (!strcmp(tok, "fill")) {                          /* not a kernel control: the share of each anonymous page that is random bytes (the rest is zeros), i.e. its compressibility */
            g_fill_pct = (unsigned)atoi(eq + 1);
            printf("{\"fixture\":\"thrash_probe\",\"event\":\"knob\",\"key\":\"fill\",\"want\":\"%s\",\"errno\":0,\"readback\":\"%u\"}\n", eq + 1, g_fill_pct);
            continue;
        }
        if (!strncmp(tok, "zswap.", 6))
            snprintf(path, sizeof(path), "/sys/module/zswap/parameters/%s", tok + 6);
        else if (!strncmp(tok, "vm.", 3))
            snprintf(path, sizeof(path), "/proc/sys/vm/%s", tok + 3);
        else if (!strcmp(tok, "ra_kb"))
            snprintf(path, sizeof(path), "/sys/block/%s/queue/read_ahead_kb", strrchr(data_dev, '/') + 1);
        else if (!strcmp(tok, "thp"))
            snprintf(path, sizeof(path), "/sys/kernel/mm/transparent_hugepage/enabled");
        else if (!strcmp(tok, "ksm"))
            snprintf(path, sizeof(path), "/sys/kernel/mm/ksm/run");
        else if (!strcmp(tok, "mglru_ttl"))
            snprintf(path, sizeof(path), "/sys/kernel/mm/lru_gen/min_ttl_ms");
        else
            continue;
        e = write_file(path, eq + 1);
        back[0] = 0;
        f = fopen(path, "r");
        if (f != NULL && fgets(back, sizeof(back), f) != NULL)
            back[strcspn(back, "\n")] = 0;
        if (f != NULL)
            fclose(f);
        printf("{\"fixture\":\"thrash_probe\",\"event\":\"knob\",\"key\":\"%s\",\"want\":\"%s\",\"errno\":%d,\"readback\":\"%s\"}\n", tok, eq + 1, -e, back);
        fflush(stdout);
    }
}

int main(int argc, char **argv)
{
    const char *data_dev = "/dev/vdc", *swap_dev = "/dev/vdd", *knobs = NULL;
    int lru_gen, rotational, fd;
    uint64_t before[NKEYS], after[NKEYS], psi0, psi1, t0, t1, swap_pages;
    pthread_t tl, tg;
    struct rusage ru0, ru1;
    char path[96], node_s[64], node_d[64], lru_state[32] = "";
    struct stat st;

    if (argc < 8 || strcmp(argv[1], "run") != 0) {
        fprintf(stderr, "usage: thrash_probe run LRU_GEN ROTATIONAL HOT_MIB COLD_MIB ANON_MIB OPS [DATA_DEV SWAP_DEV [KNOBS]]\n");
        return 2;
    }
    lru_gen = atoi(argv[2]);
    rotational = atoi(argv[3]);
    g_hot = (size_t)strtoull(argv[4], NULL, 10) * MIB;
    g_cold = (size_t)strtoull(argv[5], NULL, 10) * MIB;
    g_anon_bytes = (size_t)strtoull(argv[6], NULL, 10) * MIB;
    g_ops = strtoull(argv[7], NULL, 10);
    if (argc > 9) {
        data_dev = argv[8];
        swap_dev = argv[9];
    }
    if (argc > 10)
        knobs = argv[10];
    swap_dev = dev_node(swap_dev, node_s, sizeof(node_s));
    data_dev = dev_node(data_dev, node_d, sizeof(node_d));

    /* the knobs under test */
    if (lru_gen >= 0) {                                         /* -1: leave the kernel's default alone */
        int e = write_file("/sys/kernel/mm/lru_gen/enabled", lru_gen ? "y" : "n");
        if (e != 0 && lru_gen)
            emit_err("lru_gen-enable", -e);                   /* no MGLRU in this kernel: say so, run the classic LRU */
    }
    snprintf(path, sizeof(path), "/sys/block/%s/queue/rotational", strrchr(swap_dev, '/') + 1);
    if (rotational >= 0 && write_file(path, rotational ? "1" : "0") != 0)
        emit_err("rotational", errno);
    if (rotational < 0)
        printf("{\"fixture\":\"thrash_probe\",\"event\":\"default\",\"rotational\":%d}\n", read_int(path));
    if (knobs && *knobs) {
        print_defaults(data_dev);
        apply_knobs(knobs, data_dev);
    }

    /* a fresh swap device with the flag already set; a cold page cache */
    swapoff(swap_dev);
    fd = open(swap_dev, O_RDWR);
    if (fd < 0) {
        emit_err("open-swap", errno);
        return 1;
    }
    swap_pages = (uint64_t)lseek(fd, 0, SEEK_END) / PAGE;
    close(fd);
    if (mkswap_dev(swap_dev, swap_pages) != 0 || swapon(swap_dev, 0) != 0) {
        emit_err("swapon", errno);
        return 1;
    }
    sync();
    write_file("/proc/sys/vm/drop_caches", "3");
    if (g_seqread_mib) {   /* what the read-ahead setting costs a streaming read: a cold sequential read() of the first g_seqread_mib MiB of the data disk in 1 MiB calls */
        char *chunk = malloc(MIB);
        int rfd = open(data_dev, O_RDONLY);
        uint64_t a = now_ns(), got = 0;

        while (chunk != NULL && rfd >= 0 && got < g_seqread_mib * MIB) {
            ssize_t r = read(rfd, chunk, MIB);

            if (r <= 0)
                break;
            got += (uint64_t)r;
        }
        a = now_ns() - a;
        printf("{\"fixture\":\"thrash_probe\",\"event\":\"seqread\",\"mib\":%llu,\"ms\":%llu,\"mib_per_s\":%llu}\n", (unsigned long long)(got / MIB), (unsigned long long)(a / 1000000ull),
               (unsigned long long)(a ? got * 1000000000ull / a / MIB : 0));
        fflush(stdout);
        if (rfd >= 0)
            close(rfd);
        free(chunk);
        write_file("/proc/sys/vm/drop_caches", "3");
    }
    {
        FILE *lf = fopen("/sys/kernel/mm/lru_gen/enabled", "r");
        if (lf == NULL || fgets(lru_state, sizeof(lru_state), lf) == NULL)
            strcpy(lru_state, "absent");
        if (lf != NULL)
            fclose(lf);
        lru_state[strcspn(lru_state, "\n")] = 0;
    }

    fd = open(data_dev, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0) {
        emit_err("open-data", errno);
        return 1;
    }
    {
        off_t size = lseek(fd, 0, SEEK_END);

        if ((uint64_t)size < g_hot + g_cold) {
            emit_err("data-too-small", (int)(size / MIB));
            return 1;
        }
    }
    g_file = mmap(NULL, g_hot + g_cold, PROT_READ, MAP_SHARED, fd, 0);
    g_anon = mmap(NULL, g_anon_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_file == MAP_FAILED || g_anon == MAP_FAILED) {
        emit_err("mmap", errno);
        return 1;
    }
    fill_anon();

    read_vmstat(before);
    psi0 = psi_memory_some_us();
    getrusage(RUSAGE_SELF, &ru0);
    t0 = now_ns();
    pthread_create(&tl, NULL, loader, NULL);
    pthread_create(&tg, NULL, game, NULL);
    pthread_join(tg, NULL);
    t1 = now_ns();
    pthread_join(tl, NULL);
    getrusage(RUSAGE_SELF, &ru1);
    psi1 = psi_memory_some_us();
    read_vmstat(after);

    printf("{\"fixture\":\"thrash_probe\",\"event\":\"result\",\"lru_gen_readback\":\"%s\",\"rotational_readback\":%d,\"vma_ra\":%d,\"lru_gen\":%d,\"rotational\":%d,\"hot_mib\":%llu,\"cold_mib\":%llu,\"anon_mib\":%llu,\"ops\":%llu,"
           "\"elapsed_ms\":%llu,\"loader_pages\":%llu,\"majflt\":%ld,\"psi_some_ms\":%llu",
           lru_state, read_int(path), read_int("/sys/kernel/mm/swap/vma_ra_enabled") , lru_gen, rotational, (unsigned long long)(g_hot / MIB), (unsigned long long)(g_cold / MIB), (unsigned long long)(g_anon_bytes / MIB), (unsigned long long)g_ops,
           (unsigned long long)((t1 - t0) / 1000000ull), (unsigned long long)g_loader_pages, ru1.ru_majflt - ru0.ru_majflt, (unsigned long long)((psi1 - psi0) / 1000ull));
    for (size_t i = 0; i < NKEYS; i++)
        printf(",\"%s\":%llu", g_keys[i].name, (unsigned long long)(after[i] - before[i]));
    {   /* the latency of the game's anonymous accesses (a miss is a swap-in: zswap decompress or a disk read): the slow ones (over 50 us) and where the tail is */
        uint64_t seen = 0, want50 = g_lat_slow_n / 2, want99 = g_lat_slow_n - g_lat_slow_n / 100, p50 = 0, p99 = 0;
        for (int b = 0; b < 48; b++) {
            seen += g_lat_hist[b];
            if (!p50 && seen > want50) p50 = 1ull << b;
            if (!p99 && seen >= want99) p99 = 1ull << b;
        }
        printf(",\"anon_slow_n\":%llu,\"anon_slow_mean_us\":%llu,\"anon_slow_p50_us\":%llu,\"anon_slow_p99_us\":%llu,\"anon_max_us\":%llu,\"zswap_kb\":%llu,\"zswapped_kb\":%llu,\"knobs\":\"%s\"",
               (unsigned long long)g_lat_slow_n, (unsigned long long)(g_lat_slow_n ? g_lat_slow_sum / g_lat_slow_n / 1000 : 0), (unsigned long long)(p50 >> 10), (unsigned long long)(p99 >> 10),
               (unsigned long long)(g_lat_max / 1000), (unsigned long long)meminfo_kb("Zswap:"), (unsigned long long)meminfo_kb("Zswapped:"), knobs ? knobs : "");
    }
    printf("}\n");
    fflush(stdout);
    munmap(g_file, g_hot + g_cold);
    swapoff(swap_dev);
    return 0;
}
