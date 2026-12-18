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
            g_anon[page * PAGE] += 1;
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

int main(int argc, char **argv)
{
    const char *data_dev = "/dev/vdc", *swap_dev = "/dev/vdd";
    int lru_gen, rotational, fd;
    uint64_t before[NKEYS], after[NKEYS], psi0, psi1, t0, t1, swap_pages;
    pthread_t tl, tg;
    struct rusage ru0, ru1;
    char path[96], node_s[64], node_d[64], lru_state[32] = "";
    struct stat st;

    if (argc < 8 || strcmp(argv[1], "run") != 0) {
        fprintf(stderr, "usage: thrash_probe run LRU_GEN ROTATIONAL HOT_MIB COLD_MIB ANON_MIB OPS [DATA_DEV SWAP_DEV]\n");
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
    memset(g_anon, 1, g_anon_bytes);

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
    printf("}\n");
    fflush(stdout);
    munmap(g_file, g_hot + g_cold);
    swapoff(swap_dev);
    return 0;
}
