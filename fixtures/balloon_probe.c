/*
 * balloon_probe.c - guest-side checks of the virtio-balloon (docs/PS5_GPU_BALLOON.md), run by scripts/core-balloon.py inside the guest while the host side (lklctl balloon gpud) lends and takes back windows.
 *
 *   balloon_probe info                     the balloon code is in the kernel (/proc/vmstat balloon_*), a bound virtio device when /sys is mounted, MemTotal/MemFree/MemAvailable, /proc/vmstat balloon_inflate / balloon_deflate / balloon_migrate
 *   balloon_probe frag PERCENT SECONDS     fragment physical memory (fill PERCENT of what is available, give back a random half of the 4 KiB pages) and hold: scattered free pages between pages in use
 *   balloon_probe hog SECONDS LEAVE_MIB [DELAY_S [cold|over]]    `over`: LEAVE_MIB is instead the size to take, whatever that swaps out (a working set larger than RAM: the guest thrashes).  (after DELAY_S) memory pressure with integrity checking: allocate and fill 1 MiB chunks (every word = f(chunk, offset, seed)) until MemAvailable <= LEAVE_MIB, keep the
 *                                          pressure on for SECONDS (chunks are given back when MemAvailable falls under LEAVE_MIB/2 and taken again when it rises: the balloon moves while the hog lives),
 *                                          re-verify every chunk continuously and at the end.  Exit 0 = no corrupt word, never killed.  `cold`: fill once and leave the chunks alone (an idle
 *                                          application's memory, which the guest can swap out), verify them at the end only.
 *   balloon_probe swapon DISK              make the whole virtio disk DISK (vdc) swap space: write the header, swapon
 *   balloon_probe refault SECONDS MIB [PATH]   page-cache thrash with plenty of MemAvailable (the cache counts as available): read a sparse MIB-MiB file front to back, over and over; MIB above the
 *                                          guest's RAM, so every pass evicts the pages the next one wants and each re-read is a workingset refault (/proc/vmstat workingset_refault_file).  Reports the refault rate
 *                                          and MemAvailable each second.
 *
 * One JSON object per line, fields `fixture`, `event`.  gcc -static -O2 -pthread -o balloon_probe-linux balloon_probe.c
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHUNK (1u << 20)
#define MAXCHUNKS 8192u

static uint64_t kb_of(const char *text, const char *key)
{
    const char *p = strstr(text, key);
    return p ? strtoull(p + strlen(key), NULL, 10) : 0;
}

static int slurp(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY);
    ssize_t r;

    if (fd < 0)
        return -1;
    r = read(fd, buf, n - 1);
    close(fd);
    if (r < 0)
        return -1;
    buf[r] = 0;
    return 0;
}

static void meminfo(uint64_t *total, uint64_t *free_kb, uint64_t *avail)
{
    static char text[8192];

    if (slurp("/proc/meminfo", text, sizeof(text)) != 0) {
        *total = *free_kb = *avail = 0;
        return;
    }
    *total = kb_of(text, "MemTotal:");
    *free_kb = kb_of(text, "MemFree:");
    *avail = kb_of(text, "MemAvailable:");
}

static int vmstat_has(const char *key)
{
    static char text[16384];
    char needle[64];

    if (slurp("/proc/vmstat", text, sizeof(text)) != 0)
        return 0;
    snprintf(needle, sizeof(needle), "\n%s ", key);
    return strstr(text, needle) != NULL;
}

static uint64_t vmstat(const char *key)
{
    static char text[16384];
    char needle[64];
    const char *p;

    if (slurp("/proc/vmstat", text, sizeof(text)) != 0)
        return 0;
    snprintf(needle, sizeof(needle), "\n%s ", key);
    p = strstr(text, needle);
    return p ? strtoull(p + strlen(needle), NULL, 10) : 0;
}

static int info(void)
{
    uint64_t total, freekb, avail;
    DIR *d = opendir("/sys/bus/virtio/drivers/virtio_balloon");
    struct dirent *e;
    int bound = 0;

    if (d != NULL) {
        while ((e = readdir(d)) != NULL)
            if (strncmp(e->d_name, "virtio", 6) == 0)
                bound++;
        closedir(d);
    }
    meminfo(&total, &freekb, &avail);
    printf("{\"fixture\":\"balloon_probe\",\"event\":\"info\",\"driver_dir\":%d,\"bound_devices\":%d,\"vmstat_balloon\":%d,\"memtotal_kb\":%llu,\"memfree_kb\":%llu,\"memavailable_kb\":%llu,"
           "\"balloon_inflate\":%llu,\"balloon_deflate\":%llu,\"balloon_migrate\":%llu}\n",
           d != NULL, bound, vmstat_has("balloon_inflate"), (unsigned long long)total, (unsigned long long)freekb, (unsigned long long)avail,
           (unsigned long long)vmstat("balloon_inflate"), (unsigned long long)vmstat("balloon_deflate"), (unsigned long long)vmstat("balloon_migrate"));
    fflush(stdout);
    return total != 0 && vmstat_has("balloon_inflate") ? 0 : 3;     /* /sys may not be mounted: the vmstat items are what proves the balloon code is in this kernel */
}

static uint64_t word(unsigned chunk, uint64_t i, uint64_t seed)
{
    uint64_t x = (seed + chunk * 0x100000001b3ull + i) * 0x9e3779b97f4a7c15ull;

    return x ^ (x >> 31);
}

static void fill(uint64_t *p, unsigned chunk, uint64_t seed)
{
    size_t i;

    for (i = 0; i < CHUNK / 8; i++)
        p[i] = word(chunk, i, seed);
}

static uint64_t verify(const uint64_t *p, unsigned chunk, uint64_t seed)
{
    size_t i;
    uint64_t bad = 0;

    for (i = 0; i < CHUNK / 8; i++)
        if (p[i] != word(chunk, i, seed))
            bad++;
    return bad;
}

static double now_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int swap_on(const char *disk)
{
    static char text[16384];
    static uint8_t page[4096];
    char path[64], needle[64];
    unsigned major_no = 0, minor_no = 0;
    uint64_t bytes = 0;
    const char *line;
    int fd = -1, ok = 0;

    snprintf(path, sizeof(path), "/dev/%s", disk);
    snprintf(needle, sizeof(needle), " %s\n", disk);
    if (slurp("/proc/partitions", text, sizeof(text)) == 0 && (line = strstr(text, needle)) != NULL) {
        while (line > text && line[-1] != '\n')
            line--;
        if (sscanf(line, "%u %u", &major_no, &minor_no) == 2 && (mknod(path, S_IFBLK | 0600, makedev(major_no, minor_no)) == 0 || errno == EEXIST))
            fd = open(path, O_RDWR);
    }
    if (fd >= 0 && ioctl(fd, BLKGETSIZE64, &bytes) == 0 && bytes >= 1u << 20) {
        const uint32_t version = 1, last = (uint32_t)(bytes / 4096 - 1);

        memcpy(page + 1024, &version, sizeof(version));          /* union swap_header: info.version, info.last_page */
        memcpy(page + 1028, &last, sizeof(last));
        memcpy(page + 4096 - 10, "SWAPSPACE2", 10);
        ok = pwrite(fd, page, sizeof(page), 0) == sizeof(page) && fsync(fd) == 0 && swapon(path, 0) == 0;
    }
    printf("{\"fixture\":\"balloon_probe\",\"event\":\"swapon\",\"ok\":%s,\"errno\":%d,\"swap_mib\":%llu}\n", ok ? "true" : "false", ok ? 0 : errno, (unsigned long long)(bytes >> 20));
    if (fd >= 0)
        close(fd);
    fflush(stdout);
    return ok ? 0 : 1;
}

static int hog(unsigned seconds, uint64_t leave_mib, unsigned delay_s, int cold, int over)
{
    static uint64_t *chunk[MAXCHUNKS];
    unsigned n = 0, peak = 0, i, rounds = 0;
    uint64_t total, freekb, avail, corrupt = 0, seed = 0x5eed1234ull;
    double t0, last;
    int ok = 1, filled = 0;

    if (delay_s != 0)
        sleep(delay_s);                                  /* the controller takes its memory first */
    t0 = now_s();
    last = t0;
    while (now_s() - t0 < (double)seconds) {
        meminfo(&total, &freekb, &avail);
        if (cold && filled) {
            usleep(100000);
        } else if ((over ? n < leave_mib : avail / 1024 > leave_mib + 16) && n < MAXCHUNKS) {          /* room (or `over`: not at its size yet): take more */
            unsigned k, want = over ? (unsigned)(leave_mib - n) : (unsigned)((avail / 1024 - leave_mib) / 2) + 1;

            if (want > 32)
                want = 32;
            for (k = 0; k < want && n < MAXCHUNKS; k++) {
                void *m = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

                if (m == MAP_FAILED)
                    break;
                fill(m, n, seed);
                chunk[n++] = m;
            }
            if (n > peak)
                peak = n;
        } else if (cold) {
            filled = 1;
        } else if (!over && avail / 1024 < leave_mib / 2 && n > 0) {   /* squeezed: give some back (the balloon needs air too) */
            unsigned k;

            for (k = 0; k < 8 && n > 0; k++) {
                corrupt += verify(chunk[n - 1], n - 1, seed);
                munmap(chunk[n - 1], CHUNK);
                n--;
            }
        } else {
            for (i = 0; i < n && i < 16; i++) {                         /* steady: keep verifying (a rotating slice) */
                unsigned c = (rounds * 16 + i) % n;

                corrupt += verify(chunk[c], c, seed);
            }
            rounds++;
            usleep(20000);
        }
        if (now_s() - last >= 1.0) {
            last = now_s();
            printf("{\"fixture\":\"balloon_probe\",\"event\":\"hog\",\"t\":%.0f,\"hog_mib\":%u,\"avail_mib\":%llu,\"corrupt_words\":%llu,\"balloon_inflate\":%llu,\"balloon_deflate\":%llu}\n",
                   last - t0, n, (unsigned long long)(avail / 1024), (unsigned long long)corrupt,
                   (unsigned long long)vmstat("balloon_inflate"), (unsigned long long)vmstat("balloon_deflate"));
            fflush(stdout);
        }
    }
    for (i = 0; i < n; i++)
        corrupt += verify(chunk[i], i, seed);
    if (corrupt != 0)
        ok = 0;
    printf("{\"fixture\":\"balloon_probe\",\"event\":\"done\",\"ok\":%s,\"peak_mib\":%u,\"corrupt_words\":%llu}\n", ok ? "true" : "false", peak, (unsigned long long)corrupt);
    fflush(stdout);
    return ok ? 0 : 1;
}

/* Fragment physical memory: fill PERCENT of what is available with anonymous pages, then give back a random half of the 4 KiB pages (madvise DONTNEED): free memory is left as scattered single pages
 * between pages in use, the situation in which 2 MiB windows are hardest to come by.  Holds for SECONDS. */
static int frag(unsigned percent, unsigned seconds)
{
    uint64_t total, freekb, avail, want, got = 0, freed = 0;
    uint32_t rng = 0x2545f491u;
    unsigned n = 0, c;
    static uint8_t *chunk[MAXCHUNKS];
    double t0 = now_s();

    meminfo(&total, &freekb, &avail);
    want = avail / 1024 * percent / 100;
    while (got < want && n < MAXCHUNKS) {
        uint8_t *m = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        size_t i;

        if (m == MAP_FAILED)
            break;
        for (i = 0; i < CHUNK; i += 4096)
            m[i] = (uint8_t)i;
        chunk[n++] = m;
        got++;
    }
    for (c = 0; c < n; c++) {
        size_t i;

        for (i = 0; i < CHUNK; i += 4096) {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            if (rng & 1) {
                madvise(chunk[c] + i, 4096, MADV_DONTNEED);
                freed++;
            }
        }
    }
    meminfo(&total, &freekb, &avail);
    printf("{\"fixture\":\"balloon_probe\",\"event\":\"frag_ready\",\"chunks\":%u,\"freed_pages\":%llu,\"memfree_kb\":%llu,\"memavailable_kb\":%llu}\n", n, (unsigned long long)freed, (unsigned long long)freekb, (unsigned long long)avail);
    fflush(stdout);
    while (now_s() - t0 < (double)seconds)
        usleep(100000);
    printf("{\"fixture\":\"balloon_probe\",\"event\":\"done\",\"ok\":true}\n");
    fflush(stdout);
    return 0;
}

/* Hours of allocator use compressed: for SECONDS, anonymous allocations of 4 KiB to 1 MiB (most of them single pages) made and freed at random around LIVE_PERCENT of RAM, small files made and removed under DIR
 * (kernel slab between them) and short-lived processes.  Every page carries its owner's tag, checked when the block goes (compaction moves pages under us).  Then the live set stays where it fell for HOLD
 * seconds: the guest as fragmented as the churn left it, for the host to lend from. */
#define CHURN_SLOTS 262144u
static int churn(unsigned seconds, unsigned live_percent, unsigned hold, const char *dir)
{
    static struct { uint8_t *at; uint32_t pages, tag; } slot[CHURN_SLOTS];
    uint64_t total, freekb, avail, live = 0, target, ops = 0, corrupt = 0, rng = 0x9e3779b97f4a7c15ull, files = 0;
    double t0, last;
    char path[256];

    meminfo(&total, &freekb, &avail);
    target = total / 4 * live_percent / 100;                 /* 4 KiB pages */
    t0 = last = now_s();
    while (now_s() - t0 < (double)seconds) {
        uint32_t i, p;

        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        i = (uint32_t)(rng >> 16) % CHURN_SLOTS;
        if (slot[i].at) {
            for (p = 0; p < slot[i].pages; p++)
                corrupt += *(uint32_t *)(slot[i].at + (size_t)p * 4096) != slot[i].tag + p;
            munmap(slot[i].at, (size_t)slot[i].pages * 4096);
            live -= slot[i].pages;
            slot[i].at = NULL;
        } else if (live < target) {
            const uint32_t pages = (rng & 7) < 5 ? 1u : 1u << ((rng >> 40) % 9);
            void *m = mmap(NULL, (size_t)pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

            if (m != MAP_FAILED) {
                slot[i].at = m;
                slot[i].pages = pages;
                slot[i].tag = (uint32_t)rng;
                live += pages;
                for (p = 0; p < pages; p++)
                    *(uint32_t *)(slot[i].at + (size_t)p * 4096) = slot[i].tag + p;
            }
        }
        if ((++ops & 1023) == 0) {                            /* kernel objects between the pages: dentries, inodes, small page cache; half stay */
            unsigned k;

            for (k = 0; k < 16; k++, files++) {
                int fd;

                snprintf(path, sizeof(path), "%s/churn.%llu", dir, (unsigned long long)(files % 8192));
                fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (fd >= 0) {
                    if (write(fd, path, sizeof(path)) < 0)
                        corrupt++;
                    close(fd);
                }
                if (files & 1)
                    unlink(path);
            }
        }
        if ((ops & 16383) == 0) {
            const pid_t child = fork();

            if (child == 0)
                _exit(0);
            if (child > 0)
                waitpid(child, NULL, 0);
        }
        if ((ops & 4095) == 0 && now_s() - last >= 10.0) {
            last = now_s();
            meminfo(&total, &freekb, &avail);
            printf("{\"fixture\":\"balloon_probe\",\"event\":\"churn\",\"t\":%.0f,\"ops\":%llu,\"live_mib\":%llu,\"memfree_mib\":%llu,\"corrupt_words\":%llu,\"compact_success\":%llu,\"migrated\":%llu}\n",
                   last - t0, (unsigned long long)ops, (unsigned long long)(live >> 8), (unsigned long long)(freekb / 1024), (unsigned long long)corrupt,
                   (unsigned long long)vmstat("compact_success"), (unsigned long long)vmstat("pgmigrate_success"));
            fflush(stdout);
        }
    }
    /* Leave it at its worst: fill what is left with single pages, then give back every second block at random, so that free memory is small holes between pages in use. */
    meminfo(&total, &freekb, &avail);
    for (uint32_t i = 0; i < CHURN_SLOTS && avail > total / 6; i++) {
        void *m;

        if (slot[i].at)
            continue;
        m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED)
            break;
        slot[i].at = m;
        slot[i].pages = 1;
        slot[i].tag = i;
        *(uint32_t *)m = i;
        live++;
        if ((i & 4095) == 0)
            meminfo(&total, &freekb, &avail);
    }
    for (uint32_t i = 0; i < CHURN_SLOTS; i++) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        if (!slot[i].at || !(rng & 1))
            continue;
        for (uint32_t p = 0; p < slot[i].pages; p++)
            corrupt += *(uint32_t *)(slot[i].at + (size_t)p * 4096) != slot[i].tag + p;
        munmap(slot[i].at, (size_t)slot[i].pages * 4096);
        live -= slot[i].pages;
        slot[i].at = NULL;
    }
    meminfo(&total, &freekb, &avail);
    printf("{\"fixture\":\"balloon_probe\",\"event\":\"churn_ready\",\"ops\":%llu,\"live_mib\":%llu,\"memfree_mib\":%llu}\n", (unsigned long long)ops, (unsigned long long)(live >> 8), (unsigned long long)(freekb / 1024));
    fflush(stdout);
    t0 = now_s();
    while (now_s() - t0 < (double)hold)
        usleep(100000);
    for (uint32_t i = 0; i < CHURN_SLOTS; i++)
        for (uint32_t p = 0; slot[i].at && p < slot[i].pages; p++)
            corrupt += *(uint32_t *)(slot[i].at + (size_t)p * 4096) != slot[i].tag + p;
    printf("{\"fixture\":\"balloon_probe\",\"event\":\"done\",\"ok\":%s,\"corrupt_words\":%llu,\"compact_success\":%llu,\"compact_fail\":%llu,\"migrated\":%llu}\n", corrupt ? "false" : "true",
           (unsigned long long)corrupt, (unsigned long long)vmstat("compact_success"), (unsigned long long)vmstat("compact_fail"), (unsigned long long)vmstat("pgmigrate_success"));
    fflush(stdout);
    return corrupt ? 1 : 0;
}

static int refault(unsigned seconds, uint64_t mib, const char *path)
{
    static char buf[CHUNK];
    uint64_t first = vmstat("workingset_refault_file"), last_count = first, total, freekb, avail, min_avail = ~0ull, passes = 0, bytes = 0;
    double t0 = now_s(), last = t0;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);

    if (fd < 0 || ftruncate(fd, (off_t)(mib << 20)) != 0) {
        printf("{\"fixture\":\"balloon_probe\",\"event\":\"done\",\"ok\":false,\"error\":\"%s\"}\n", strerror(errno));
        return 1;
    }
    {
        struct statfs sf;

        memset(&sf, 0, sizeof(sf));
        fstatfs(fd, &sf);
        meminfo(&total, &freekb, &avail);
        printf("{\"fixture\":\"balloon_probe\",\"event\":\"refault_start\",\"path\":\"%s\",\"fs_magic\":\"0x%llx\",\"mib\":%llu,\"avail_mib\":%llu,\"refault_file\":%llu}\n",
               path, (unsigned long long)sf.f_type, (unsigned long long)mib, (unsigned long long)(avail / 1024), (unsigned long long)first);
        fflush(stdout);
    }
    while (now_s() - t0 < (double)seconds) {
        ssize_t r = read(fd, buf, sizeof(buf));

        if (r <= 0) {                                         /* end of the file: the next pass */
            lseek(fd, 0, SEEK_SET);
            passes++;
        } else {
            bytes += (uint64_t)r;
        }
        if (now_s() - last >= 1.0) {
            const uint64_t count = vmstat("workingset_refault_file");

            meminfo(&total, &freekb, &avail);
            if (avail < min_avail)
                min_avail = avail;
            printf("{\"fixture\":\"balloon_probe\",\"event\":\"refault\",\"t\":%.0f,\"refault_per_s\":%llu,\"avail_mib\":%llu,\"passes\":%llu,\"read_mib\":%llu}\n",
                   now_s() - t0, (unsigned long long)((count - last_count) / (uint64_t)(now_s() - last + 0.5)), (unsigned long long)(avail / 1024),
                   (unsigned long long)passes, (unsigned long long)(bytes >> 20));
            fflush(stdout);
            last_count = count;
            last = now_s();
        }
    }
    close(fd);
    unlink(path);
    printf("{\"fixture\":\"balloon_probe\",\"event\":\"done\",\"ok\":true,\"refaults\":%llu,\"min_avail_mib\":%llu,\"passes\":%llu}\n",
           (unsigned long long)(vmstat("workingset_refault_file") - first), (unsigned long long)(min_avail == ~0ull ? 0 : min_avail / 1024), (unsigned long long)passes);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "info") == 0)
        return info();
    if (argc >= 4 && strcmp(argv[1], "hog") == 0)
        return hog((unsigned)strtoul(argv[2], NULL, 0), strtoull(argv[3], NULL, 0), argc >= 5 ? (unsigned)strtoul(argv[4], NULL, 0) : 0, argc >= 6 && strcmp(argv[5], "cold") == 0,
                   argc >= 6 && strcmp(argv[5], "over") == 0);
    if (argc >= 3 && strcmp(argv[1], "swapon") == 0)
        return swap_on(argv[2]);
    if (argc >= 4 && strcmp(argv[1], "frag") == 0)
        return frag((unsigned)strtoul(argv[2], NULL, 0), (unsigned)strtoul(argv[3], NULL, 0));
    if (argc >= 5 && strcmp(argv[1], "churn") == 0)
        return churn((unsigned)strtoul(argv[2], NULL, 0), (unsigned)strtoul(argv[3], NULL, 0), (unsigned)strtoul(argv[4], NULL, 0), argc >= 6 ? argv[5] : "/mnt/fixtures");
    if (argc >= 4 && strcmp(argv[1], "refault") == 0)
        return refault((unsigned)strtoul(argv[2], NULL, 0), strtoull(argv[3], NULL, 0), argc >= 5 ? argv[4] : "/mnt/fixtures/balloon-refault.dat");
    fprintf(stderr, "usage: balloon_probe info | hog SECONDS LEAVE_MIB [DELAY_S [cold]] | swapon DISK | frag PERCENT SECONDS | refault SECONDS MIB [PATH]\n");
    return 2;
}
