/* SPDX-License-Identifier: MIT */
/*
 * hotset_probe: does the guest keep a hot mapped set resident while a reader streams through more data than fits (memory-design 3.6.1, the accessed bit)?
 *
 *   hotset_probe DEV HOT_MIB COLD_MIB AVAIL_MIB PASSES
 *
 * The block device DEV is mapped read-only, so its pages are page cache exactly like a mapped game file:
 *   hot     the first HOT_MIB, touched at random by a thread with plain loads (no system call: on our port only the native accessed bit sees these accesses);
 *   stream  the next COLD_MIB, mapped, read one load per page from start to end, unmapped, PASSES times (a loader reading its paks once each).
 * Before the run an mlocked anonymous ballast brings MemAvailable down to AVAIL_MIB, so a stock Linux VM and the port measure the same squeeze whatever their own
 * kernel and init use.  HOT_MIB must fit in what is left and HOT_MIB + COLD_MIB must not.  The page cache is dropped, the hot set is read in, then the stream runs.
 *
 * One JSON line per pass ({"fixture":"hotset_probe","event":"pass",...}) and a final {"event":"result",...}: the hot set's residency (mincore) after each pass, the hot
 * thread's own major faults while the stream ran (getrusage RUSAGE_THREAD), the /proc/vmstat deltas.  The verdict is the driver's (scripts/core-hotset.py).
 *
 * Run as PID 1 (the stock Linux VM boots it as rdinit from an initramfs) it mounts /proc, /sys and /dev first, takes its arguments from the kernel command line after
 * `--`, and powers the VM off at the end.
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
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024ull * 1024ull)
#define PAGE 4096ull

static const unsigned char *g_hot;
static size_t g_hot_pages;
static volatile int g_stop;
static volatile uint64_t g_hot_ops, g_hot_majflt;

static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void fail(const char *what, int error)
{
    printf("{\"fixture\":\"hotset_probe\",\"event\":\"error\",\"what\":\"%s\",\"errno\":%d}\n", what, error);
    fflush(stdout);
}

struct vm { const char *name; uint64_t v; };
static struct vm g_keys[] = {
    { "pgmajfault", 0 }, { "workingset_refault_file", 0 }, { "workingset_activate_file", 0 }, { "pgscan_kswapd", 0 }, { "pgscan_direct", 0 },
    { "pgsteal_kswapd", 0 }, { "pgsteal_direct", 0 }, { "pgactivate", 0 }, { "pgdeactivate", 0 }, { "pgpgin", 0 },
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

static void print_vmstat_delta(const uint64_t *a, const uint64_t *b)
{
    for (size_t i = 0; i < NKEYS; i++)
        printf(",\"%s\":%llu", g_keys[i].name, (unsigned long long)(b[i] - a[i]));
}

static uint64_t meminfo_kib(const char *key)
{
    char line[256];
    unsigned long long v = 0;
    size_t n = strlen(key);
    FILE *f = fopen("/proc/meminfo", "r");

    if (f == NULL)
        return 0;
    while (fgets(line, sizeof(line), f) != NULL)
        if (!strncmp(line, key, n) && line[n] == ':') {
            sscanf(line + n + 1, "%llu", &v);
            break;
        }
    fclose(f);
    return v;
}

/* Hot pages in the page cache (mincore), in percent of the hot set. */
static double hot_resident_pct(void)
{
    unsigned char *vec = malloc(g_hot_pages);
    size_t in = 0;

    if (vec == NULL || mincore((void *)g_hot, g_hot_pages * PAGE, vec) != 0) {
        fail("mincore", errno);
        free(vec);
        return -1;
    }
    for (size_t i = 0; i < g_hot_pages; i++)
        in += vec[i] & 1;
    free(vec);
    return 100.0 * (double)in / (double)g_hot_pages;
}

static uint64_t thread_majflt(void)
{
    struct rusage ru;

    return getrusage(RUSAGE_THREAD, &ru) == 0 ? (uint64_t)ru.ru_majflt : 0;
}

/* The hot set: plain loads at random pages, nothing else.  Its own major faults are published for the passes. */
static void *hot_thread(void *arg)
{
    uint64_t s = 0x9e3779b97f4a7c15ull, ops = 0, base = thread_majflt();
    unsigned sink = 0;

    (void)arg;
    while (!g_stop) {
        for (unsigned k = 0; k < 4096; k++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            sink += g_hot[(s % g_hot_pages) * PAGE + ((s >> 40) & (PAGE - 1))];
        }
        ops += 4096;
        g_hot_ops = ops;
        g_hot_majflt = thread_majflt() - base;
    }
    return (void *)(uintptr_t)sink;
}

/* The device node: DEV when it exists, else one made from /sys/block/NAME/dev under /mnt (the port's fixture PID 1 runs no udev and /dev may lack it; the scratch ext4 is
 * mounted there), as fixtures/thrash_probe.c does. */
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

static int run(const char *dev, unsigned hot_mib, unsigned cold_mib, unsigned avail_mib, unsigned passes)
{
    const size_t hot = (size_t)hot_mib * MIB, cold = (size_t)cold_mib * MIB;
    uint64_t v0[NKEYS], v1[NKEYS], vp[NKEYS], t0, majflt_before, avail_before, ballast_mib = 0;
    double res, res_min = 100.0, res_last = 0.0;
    unsigned sink = 0;
    pthread_t thread;
    char node[64];
    int fd;

    fd = open(dev_node(dev, node, sizeof(node)), O_RDONLY);
    if (fd < 0) {
        fail("open", errno);
        return 1;
    }
    g_hot = mmap(NULL, hot, PROT_READ, MAP_SHARED, fd, 0);
    if (g_hot == MAP_FAILED) {
        fail("mmap-hot", errno);
        return 1;
    }
    g_hot_pages = hot / PAGE;
    sync();
    {
        int dc = open("/proc/sys/vm/drop_caches", O_WRONLY);

        if (dc < 0 || write(dc, "3\n", 2) != 2)
            fail("drop_caches", errno);
        if (dc >= 0)
            close(dc);
    }
    avail_before = meminfo_kib("MemAvailable") / 1024;
    if (avail_before > avail_mib) {
        void *ballast;

        ballast_mib = avail_before - avail_mib;
        ballast = mmap(NULL, ballast_mib * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE | MAP_LOCKED, -1, 0);
        if (ballast == MAP_FAILED) {
            fail("ballast", errno);
            return 1;
        }
    }
    for (unsigned round = 0; round < 3; round++)                 /* read the hot set in and use it: it starts resident and referenced */
        for (size_t i = 0; i < g_hot_pages; i++)
            sink += g_hot[i * PAGE];
    printf("{\"fixture\":\"hotset_probe\",\"event\":\"start\",\"hot_mib\":%u,\"cold_mib\":%u,\"avail_target_mib\":%u,\"avail_before_mib\":%llu,\"ballast_mib\":%llu,\"avail_now_mib\":%llu,"
           "\"hot_resident_pct\":%.2f,\"sink\":%u}\n", hot_mib, cold_mib, avail_mib, (unsigned long long)avail_before, (unsigned long long)ballast_mib,
           (unsigned long long)(meminfo_kib("MemAvailable") / 1024), hot_resident_pct(), sink & 1);
    fflush(stdout);
    if (pthread_create(&thread, NULL, hot_thread, NULL) != 0) {
        fail("pthread_create", errno);
        return 1;
    }
    while (g_hot_ops == 0)
        usleep(1000);
    majflt_before = g_hot_majflt;
    read_vmstat(v0);
    t0 = now_ms();
    for (unsigned pass = 1; pass <= passes; pass++) {
        uint64_t tp = now_ms(), mf0 = g_hot_majflt;
        const unsigned char *s;

        read_vmstat(vp);
        s = mmap(NULL, cold, PROT_READ, MAP_SHARED, fd, (off_t)hot);
        if (s == MAP_FAILED) {
            fail("mmap-stream", errno);
            return 1;
        }
        for (size_t off = 0; off < cold; off += PAGE)
            sink += s[off];
        munmap((void *)s, cold);
        read_vmstat(v1);
        res = hot_resident_pct();
        res_last = res;
        if (res < res_min)
            res_min = res;
        printf("{\"fixture\":\"hotset_probe\",\"event\":\"pass\",\"pass\":%u,\"ms\":%llu,\"hot_resident_pct\":%.2f,\"hot_majflt\":%llu,\"hot_ops\":%llu",
               pass, (unsigned long long)(now_ms() - tp), res, (unsigned long long)(g_hot_majflt - mf0), (unsigned long long)g_hot_ops);
        print_vmstat_delta(vp, v1);
        printf("}\n");
        fflush(stdout);
    }
    g_stop = 1;
    pthread_join(thread, NULL);
    read_vmstat(v1);
    printf("{\"fixture\":\"hotset_probe\",\"event\":\"result\",\"hot_mib\":%u,\"cold_mib\":%u,\"avail_target_mib\":%u,\"ballast_mib\":%llu,\"passes\":%u,\"elapsed_ms\":%llu,"
           "\"hot_pages\":%zu,\"hot_resident_min_pct\":%.2f,\"hot_resident_last_pct\":%.2f,\"hot_majflt\":%llu,\"hot_ops\":%llu,\"sink\":%u",
           hot_mib, cold_mib, avail_mib, (unsigned long long)ballast_mib, passes, (unsigned long long)(now_ms() - t0), g_hot_pages, res_min, res_last,
           (unsigned long long)(g_hot_majflt - majflt_before), (unsigned long long)g_hot_ops, sink & 1);
    print_vmstat_delta(v0, v1);
    printf("}\n");
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    int pid1 = getpid() == 1, rc;

    if (pid1) {                                                  /* the stock VM: we are the whole userland */
        mount("proc", "/proc", "proc", 0, NULL);
        mount("sysfs", "/sys", "sysfs", 0, NULL);
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        if (argc > 1 && !strcmp(argv[1], "--")) {
            argv++;
            argc--;
        }
    }
    if (argc != 6) {
        fprintf(stderr, "usage: hotset_probe DEV HOT_MIB COLD_MIB AVAIL_MIB PASSES\n");
        rc = 2;
    } else {
        rc = run(argv[1], (unsigned)strtoul(argv[2], NULL, 0), (unsigned)strtoul(argv[3], NULL, 0), (unsigned)strtoul(argv[4], NULL, 0),
                 (unsigned)strtoul(argv[5], NULL, 0));
    }
    if (pid1) {
        printf("{\"fixture\":\"hotset_probe\",\"event\":\"exit\",\"status\":%d}\n", rc);
        fflush(stdout);
        sync();
        reboot(RB_POWER_OFF);
    }
    return rc;
}
