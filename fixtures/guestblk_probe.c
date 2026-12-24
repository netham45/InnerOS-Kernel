/*
 * guestblk_probe: what the guest kernel does with its disks and its swap (scripts/core-guestblk.py).  Every check is one JSON line {"fixture":"guestblk_probe","check":...,"ok":...}
 * with the numbers behind it; all data written is read back and compared.
 *
 *   guestblk_probe run <swap-sectors> <data-sectors>              driver defaults, read-ahead, swap slots, zero pages
 *   guestblk_probe fsync <data-sectors> <seconds> <wbt 0|1>       saturating writers against an fsync probe and a create/unlink probe on an ext4 data disk, with or without its write throttle
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define PG 4096ul
#define DATA_DIR "/mnt/gbdata"
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

static void die(const char *what)
{
    printf("{\"fixture\":\"guestblk_probe\",\"event\":\"error\",\"what\":\"%s\",\"errno\":%d}\n", what, errno);
    fflush(stdout);
    exit(1);
}

static void check(const char *name, int ok, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void check(const char *name, int ok, const char *fmt, ...)
{
    __builtin_va_list ap;

    printf("{\"fixture\":\"guestblk_probe\",\"check\":\"%s\",\"ok\":%s,", name, ok ? "true" : "false");
    __builtin_va_start(ap, fmt);
    vprintf(fmt, ap);
    __builtin_va_end(ap);
    printf("}\n");
    fflush(stdout);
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

static const char *get(const char *path, char *out, size_t n)
{
    int fd = open(path, O_RDONLY);
    ssize_t got = fd >= 0 ? read(fd, out, n - 1) : -1;

    if (fd >= 0)
        close(fd);
    out[got > 0 ? got - 1 : 0] = 0;
    return out;
}

static long queue_attr(const char *disk, const char *attr)
{
    char path[160], buf[64];

    snprintf(path, sizeof(path), "/sys/block/%s/queue/%s", disk, attr);
    return atol(get(path, buf, sizeof(buf)));
}

static int set_queue_attr(const char *disk, const char *attr, const char *val)
{
    char path[160];

    snprintf(path, sizeof(path), "/sys/block/%s/queue/%s", disk, attr);
    return put(path, val);
}

/* the disk with this many sectors, and a device node for it */
static void find_disk(uint64_t sectors, char *name, char *node)
{
    DIR *d = opendir("/sys/block");
    struct dirent *e;
    unsigned maj, min;
    char path[320], buf[64];

    if (!d)
        die("sys-block");
    name[0] = 0;
    while ((e = readdir(d)) != NULL) {
        snprintf(path, sizeof(path), "/sys/block/%s/size", e->d_name);
        if (e->d_name[0] != '.' && strtoull(get(path, buf, sizeof(buf)), NULL, 10) == sectors)
            snprintf(name, 32, "%.31s", e->d_name);
    }
    closedir(d);
    if (!name[0])
        die("no-disk-of-that-size");
    snprintf(path, sizeof(path), "/sys/block/%s/dev", name);
    if (sscanf(get(path, buf, sizeof(buf)), "%u:%u", &maj, &min) != 2)
        die("devno");
    snprintf(node, 64, "/mnt/gb-%s", name);
    unlink(node);
    if (mknod(node, S_IFBLK | 0600, makedev(maj, min)))
        die("mknod");
}

/* /sys/block/<disk>/stat: reads, read merges, read sectors, read ms, writes, write merges, write sectors */
static void disk_stat(const char *disk, uint64_t v[7])
{
    char path[160], buf[256];

    snprintf(path, sizeof(path), "/sys/block/%s/stat", disk);
    get(path, buf, sizeof(buf));
    if (sscanf(buf, "%" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) != 7)
        die("disk-stat");
}

static uint64_t vmstat(const char *key)
{
    FILE *f = fopen("/proc/vmstat", "r");
    char name[64];
    uint64_t v, r = 0;

    if (!f)
        die("vmstat");
    while (fscanf(f, "%63s %" SCNu64, name, &v) == 2)
        if (!strcmp(name, key))
            r = v;
    fclose(f);
    return r;
}

static void swap_on(const char *dev, uint64_t pages, int prio)
{
    static char page[PG];
    uint32_t hdr[3] = { 1, (uint32_t)(pages - 1), 0 };
    int fd = open(dev, O_RDWR);

    if (fd < 0)
        die("open-swap");
    memcpy(page + 1024, hdr, sizeof(hdr));
    memcpy(page + PG - 10, "SWAPSPACE2", 10);
    if (pwrite(fd, page, PG, 0) != (ssize_t)PG || fsync(fd))
        die("mkswap");
    close(fd);
    if (swapon(dev, prio < 0 ? 0 : SWAP_FLAG_PREFER | prio))
        die("swapon");
}

static uint8_t *anon(size_t pages, int flags)
{
    uint8_t *p = mmap(NULL, pages * PG, PROT_READ | PROT_WRITE, flags | MAP_ANONYMOUS, -1, 0);

    if (p == MAP_FAILED)
        die("mmap");
    madvise(p, pages * PG, MADV_NOHUGEPAGE);
    return p;
}

static uint64_t word(uint64_t page, uint64_t i)
{
    uint64_t x = (page << 20) + i + 1;

    x *= 0x9e3779b97f4a7c15ull;
    return (x ^ (x >> 29)) | 1;
}

static void fill(uint8_t *p, uint64_t page)
{
    uint64_t *w = (uint64_t *)(p + page * PG);

    for (unsigned i = 0; i < PG / 8; i++)
        w[i] = word(page, i);
}

/* bytes of page that differ from fill(), where byte 0 may have been bumped by `bumps` */
static int intact(const uint8_t *p, uint64_t page, uint8_t bumps)
{
    uint64_t want[PG / 8];

    for (unsigned i = 0; i < PG / 8; i++)
        want[i] = word(page, i);
    *(uint8_t *)want += bumps;
    return !memcmp(p + page * PG, want, PG);
}

static int is_zero(const uint8_t *p)
{
    for (unsigned i = 0; i < PG; i++)
        if (p[i])
            return 0;
    return 1;
}

/* the swap entry of each page: type and offset from /proc/self/pagemap, type -1 if not in swap */
struct slot { int type; uint64_t off; };

static void slots(const uint8_t *p, size_t pages, struct slot *s)
{
    int fd = open("/proc/self/pagemap", O_RDONLY);

    if (fd < 0)
        die("pagemap");
    for (size_t i = 0; i < pages; i++) {
        uint64_t e;

        if (pread(fd, &e, 8, (off_t)(((uintptr_t)(p + i * PG)) / PG * 8)) != 8)
            die("pagemap-read");
        s[i].type = (e >> 62) & 1 ? (int)(e & 31) : -1;
        s[i].off = (e >> 5) & ((1ull << 50) - 1);
    }
    close(fd);
}

/* page every page of the range out and wait until it has left */
static size_t pageout(uint8_t *p, size_t pages, struct slot *s)
{
    size_t in = 0;

    for (int attempt = 0; attempt < 10; attempt++) {
        if (madvise(p, pages * PG, MADV_PAGEOUT))
            die("pageout");
        slots(p, pages, s);
        in = 0;
        for (size_t i = 0; i < pages; i++)
            in += s[i].type >= 0;
        if (in == pages)
            break;
        usleep(20000);
    }
    return in;
}

static void defaults(const char *swap, const char *data)
{
    char buf[64];
    long wbt = queue_attr(swap, "wbt_lat_usec"), chunk = queue_attr(swap, "chunk_sectors"), segs = queue_attr(swap, "max_segments");
    long dsegs = queue_attr(data, "max_segments"), dchunk = queue_attr(data, "chunk_sectors"), dwbt = queue_attr(data, "wbt_lat_usec"), on, ra0, ra1;
    int rc;

    check("swap-wbt-off", wbt == 0, "\"wbt_lat_usec\":%ld", wbt);
    rc = set_queue_attr(swap, "wbt_lat_usec", "-1");
    on = queue_attr(swap, "wbt_lat_usec");
    set_queue_attr(swap, "wbt_lat_usec", "0");
    check("swap-wbt-overridable", rc == 0 && on == 2000, "\"rc\":%d,\"after_override\":%ld", rc, on);
    check("data-wbt-state", 1, "\"wbt_lat_usec\":%ld", dwbt);
    check("swap-requests-64k", chunk == 128 && dchunk == 0, "\"swap_chunk_sectors\":%ld,\"data_chunk_sectors\":%ld", chunk, dchunk);
    check("segments-fit-queue", segs == 126 && dsegs == 126, "\"swap\":%ld,\"data\":%ld", segs, dsegs);
    check("vma-ra-off", !strcmp(get("/sys/kernel/mm/swap/vma_ra_enabled", buf, sizeof(buf)), "false"), "\"vma_ra_enabled\":\"%s\"", buf);

    ra0 = queue_attr(data, "read_ahead_kb");
    set_queue_attr(data, "read_ahead_kb", "32");
    set_queue_attr(data, "max_sectors_kb", "64");               /* any later change of the queue's limits */
    ra1 = queue_attr(data, "read_ahead_kb");
    set_queue_attr(data, "read_ahead_kb", "64");
    check("read-ahead-kept", ra0 == 64 && ra1 == 32, "\"at_probe\":%ld,\"after_limits_change\":%ld", ra0, ra1);
}

/* one fault in a fresh, uncached file: which pages did the read-ahead window bring in */
static void fault_window(void)
{
    enum { PAGES = 4096 };
    static uint8_t buf[PG];
    static const unsigned at[] = { 100 * 16 + 9, 140 * 16 + 3, 180 * 16 + 15 };
    int fd = open(DATA_DIR "/window", O_RDWR | O_CREAT, 0600);
    uint8_t *m;

    if (fd < 0)
        die("window-file");
    for (unsigned i = 0; i < PAGES; i++) {
        for (unsigned j = 0; j < PG / 8; j++)
            ((uint64_t *)buf)[j] = word(i, j);
        if (write(fd, buf, PG) != (ssize_t)PG)
            die("window-write");
    }
    if (fsync(fd))
        die("window-sync");
    for (unsigned k = 0; k < sizeof(at) / sizeof(at[0]); k++) {
        unsigned char res[64];
        unsigned first = PAGES, last = 0, base = (at[k] & ~15u) - 16;
        int ok;

        if (posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED))
            die("fadvise");
        m = mmap(NULL, PAGES * PG, PROT_READ, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED)
            die("window-map");
        ok = intact(m, at[k], 0);
        usleep(300000);
        if (mincore(m + base * PG, 48 * PG, res))
            die("mincore");
        for (unsigned i = 0; i < 48; i++)
            if (res[i] & 1) {
                if (first == PAGES)
                    first = base + i;
                last = base + i;
            }
        for (unsigned i = at[k] & ~15u; i <= (at[k] | 15u); i++)
            ok &= intact(m, i, 0);
        check(k == 0 ? "window-aligned-a" : k == 1 ? "window-aligned-b" : "window-aligned-c", ok && first == (at[k] & ~15u) && last == (at[k] | 15u),
              "\"fault\":%u,\"first\":%u,\"last\":%u,\"data_ok\":%d", at[k], first, last, ok);
        munmap(m, PAGES * PG);
    }
    close(fd);
}

/* swapped out, read back, one page in 16 changed, swapped out again */
static void rewritten_slots(const char *swap)
{
    enum { PAGES = 2048, STEP = 16 };
    static struct slot first[PAGES], second[PAGES];
    uint8_t *p = anon(PAGES, MAP_PRIVATE);
    size_t changed = 0, moved = 0, clean_kept = 0, bad = 0, out1, out2;
    uint64_t before[7], after[7];

    for (size_t i = 0; i < PAGES; i++)
        fill(p, i);
    out1 = pageout(p, PAGES, first);
    for (size_t i = 0; i < PAGES; i++)
        bad += !intact(p, i, 0);
    for (size_t i = 0; i < PAGES; i += STEP)
        p[i * PG]++;
    sync();
    disk_stat(swap, before);
    out2 = pageout(p, PAGES, second);
    disk_stat(swap, after);
    for (size_t i = 0; i < PAGES; i++) {
        if (i % STEP == 0) {
            changed++;
            moved += second[i].off != first[i].off;
        } else {
            clean_kept += second[i].off == first[i].off;
        }
    }
    for (size_t i = 0; i < PAGES; i++)
        bad += !intact(p, i, i % STEP == 0);
    check("rewritten-page-takes-new-slot", out1 == PAGES && out2 == PAGES && moved * 10 >= changed * 9 && clean_kept * 10 >= (PAGES - changed) * 9 && !bad,
          "\"changed\":%zu,\"moved\":%zu,\"unchanged_kept\":%zu,\"written_sectors\":%" PRIu64 ",\"bad_pages\":%zu,\"out\":[%zu,%zu]", changed, moved, clean_kept, after[6] - before[6], bad, out1, out2);
    munmap(p, PAGES * PG);
}

/* zero and real pages alternating, only the disk as swap: do the real ones fill their 64 KiB blocks */
static void zero_holes(const char *swap)
{
    enum { PAGES = 2048 };
    static struct slot s[PAGES];
    static uint8_t seen[1u << 16];
    uint8_t *p = anon(PAGES, MAP_PRIVATE);
    uint64_t before[7], after[7];
    size_t blocks = 0, real = 0, bad = 0, out;

    for (size_t i = 0; i < PAGES; i++) {
        fill(p, i);
        if (i & 1)
            memset(p + i * PG, 0, PG);
    }
    disk_stat(swap, before);
    out = pageout(p, PAGES, s);
    disk_stat(swap, after);
    memset(seen, 0, sizeof(seen));
    for (size_t i = 0; i < PAGES; i += 2) {
        uint64_t block = s[i].off / 16;

        real++;
        if (block < sizeof(seen) && !seen[block]) {
            seen[block] = 1;
            blocks++;
        }
    }
    check("zero-pages-leave-no-holes", out == PAGES && blocks * 16 <= real * 5 / 4 && after[6] - before[6] <= (real + 64) * 8,
          "\"real_pages\":%zu,\"blocks\":%zu,\"written_sectors\":%" PRIu64 ",\"requests\":%" PRIu64 ",\"out\":%zu", real, blocks, after[6] - before[6], after[4] - before[4], out);
    disk_stat(swap, before);
    for (size_t i = 1; i < PAGES; i += 2)
        bad += !is_zero(p + i * PG);
    disk_stat(swap, after);
    check("zero-faults-read-nothing", !bad && after[2] == before[2], "\"bad_pages\":%zu,\"read_sectors\":%" PRIu64, bad, after[2] - before[2]);
    for (size_t i = 0; i < PAGES; i += 2)
        bad += !intact(p, i, 0);
    check("swap-data-intact", !bad, "\"bad_pages\":%zu", bad);
    munmap(p, PAGES * PG);
}

/* zram above the disk: the zero pages go to the disk (and cost it nothing), the real ones to zram; shared memory on zram reads ahead 8 pages */
static void zero_with_zram(const char *swap)
{
    enum { PAGES = 2048, SHARED = 4096 };
    static struct slot s[SHARED];
    uint8_t *zero = anon(PAGES, MAP_PRIVATE), *real = anon(PAGES, MAP_PRIVATE), *shared;
    uint64_t before[7], after[7], ra, faults;
    size_t zero_on_disk = 0, real_on_zram = 0, bad = 0, o1, o2, o3;
    struct rusage r0, r1;
    FILE *f;
    char line[256];
    int disk_type = -1, type = 0;

    if (put("/sys/block/zram0/disksize", "256M"))
        die("zram-size");
    if (access("/mnt/gb-zram0", F_OK)) {
        char buf[64];
        unsigned maj, min;

        if (sscanf(get("/sys/block/zram0/dev", buf, sizeof(buf)), "%u:%u", &maj, &min) != 2 || mknod("/mnt/gb-zram0", S_IFBLK | 0600, makedev(maj, min)))
            die("zram-node");
    }
    swap_on("/mnt/gb-zram0", (256ull << 20) / PG, 100);
    f = fopen("/proc/swaps", "r");                       /* one line per area in type order */
    if (!f || !fgets(line, sizeof(line), f))
        die("swaps");
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, "zram"))
            disk_type = type;
        type++;
    }
    fclose(f);
    for (size_t i = 0; i < PAGES; i++) {
        memset(zero + i * PG, 0xff, PG);
        memset(zero + i * PG, 0, PG);
        fill(real, i);
    }
    disk_stat(swap, before);
    o1 = pageout(zero, PAGES, s);
    for (size_t i = 0; i < PAGES; i++)
        zero_on_disk += s[i].type == disk_type;
    o2 = pageout(real, PAGES, s);
    for (size_t i = 0; i < PAGES; i++)
        real_on_zram += s[i].type >= 0 && s[i].type != disk_type;
    sync();
    for (size_t i = 0; i < PAGES; i++)
        bad += !is_zero(zero + i * PG) + !intact(real, i, 0);
    disk_stat(swap, after);
    check("zero-pages-go-to-disk", disk_type >= 0 && o1 == PAGES && o2 == PAGES && zero_on_disk * 10 >= PAGES * 9 && real_on_zram * 10 >= PAGES * 9 && !bad && after[6] - before[6] < 256 && after[2] - before[2] < 256,
          "\"disk_type\":%d,\"zero_on_disk\":%zu,\"real_on_zram\":%zu,\"disk_written_sectors\":%" PRIu64 ",\"disk_read_sectors\":%" PRIu64 ",\"bad_pages\":%zu", disk_type, zero_on_disk, real_on_zram, after[6] - before[6], after[2] - before[2], bad);
    munmap(zero, PAGES * PG);
    munmap(real, PAGES * PG);

    shared = anon(SHARED, MAP_SHARED);
    for (size_t i = 0; i < SHARED; i++)
        fill(shared, i);
    o3 = pageout(shared, SHARED, s);
    ra = vmstat("swap_ra");
    getrusage(RUSAGE_SELF, &r0);
    for (size_t i = 0; i < SHARED; i++)
        bad += !intact(shared, i, 0);
    getrusage(RUSAGE_SELF, &r1);
    ra = vmstat("swap_ra") - ra;
    faults = (uint64_t)(r1.ru_majflt - r0.ru_majflt);
    check("zram-read-ahead-stays-8-pages", faults && ra <= faults * 7 && !bad, "\"major_faults\":%" PRIu64 ",\"read_ahead_pages\":%" PRIu64 ",\"out\":%zu,\"bad_pages\":%zu", faults, ra, o3, bad);
    munmap(shared, SHARED * PG);
    if (swapoff("/mnt/gb-zram0"))
        die("swapoff-zram");
}

/* ------------------------------------------------------------------ fsync ------------------------------------------------------------------ */

static volatile int stop;

static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct worker { pthread_t t; int id; uint64_t ops, max_ms, over_1s; };

static void timed(struct worker *w, uint64_t start)
{
    uint64_t took = now_ms() - start;

    w->ops++;
    if (took > w->max_ms)
        w->max_ms = took;
    w->over_1s += took >= 1000;
}

static void *writer(void *arg)
{
    struct worker *w = arg;
    char path[64];
    static uint8_t block[65536];
    int fd;

    snprintf(path, sizeof(path), DATA_DIR "/load%d", w->id);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        die("load-open");
    memset(block, 0x5a, sizeof(block));
    for (uint64_t off = 0; !stop; off = (off + sizeof(block)) % (96ull << 20)) {
        uint64_t t = now_ms();

        if (pwrite(fd, block, sizeof(block), (off_t)off) != (ssize_t)sizeof(block))
            die("load-write");
        timed(w, t);
    }
    close(fd);
    return NULL;
}

static void *syncer(void *arg)
{
    struct worker *w = arg;
    int fd = open(DATA_DIR "/sync", O_WRONLY | O_CREAT, 0600);
    static uint8_t page[PG];

    if (fd < 0)
        die("sync-open");
    while (!stop) {
        uint64_t t = now_ms();

        if (pwrite(fd, page, PG, 0) != (ssize_t)PG || fsync(fd))
            die("fsync");
        timed(w, t);
        usleep(100000);
    }
    close(fd);
    return NULL;
}

static void *creator(void *arg)
{
    struct worker *w = arg;

    while (!stop) {
        uint64_t t = now_ms();
        int fd = open(DATA_DIR "/meta", O_WRONLY | O_CREAT, 0600);

        if (fd < 0 || close(fd) || unlink(DATA_DIR "/meta"))
            die("create");
        timed(w, t);
        usleep(100000);
    }
    return NULL;
}

static void fsync_load(const char *data, unsigned seconds, int wbt)
{
    static struct worker w[6];
    uint64_t writes = 0, wmax = 0;

    if (set_queue_attr(data, "wbt_lat_usec", wbt ? "-1" : "0"))
        die("wbt");
    for (int i = 0; i < 6; i++) {
        w[i].id = i;
        if (pthread_create(&w[i].t, NULL, i < 4 ? writer : i == 4 ? syncer : creator, &w[i]))
            die("thread");
    }
    sleep(seconds);
    stop = 1;
    for (int i = 0; i < 6; i++)
        pthread_join(w[i].t, NULL);
    for (int i = 0; i < 4; i++) {
        writes += w[i].ops;
        if (w[i].max_ms > wmax)
            wmax = w[i].max_ms;
    }
    check("fsync-load", 1, "\"wbt\":%d,\"wbt_lat_usec\":%ld,\"written_mib\":%" PRIu64 ",\"write_max_ms\":%" PRIu64 ",\"fsync_n\":%" PRIu64 ",\"fsync_max_ms\":%" PRIu64 ",\"fsync_over_1s\":%" PRIu64
          ",\"create_n\":%" PRIu64 ",\"create_max_ms\":%" PRIu64 ",\"create_over_1s\":%" PRIu64, wbt, queue_attr(data, "wbt_lat_usec"), writes / 16, wmax, w[4].ops, w[4].max_ms, w[4].over_1s, w[5].ops, w[5].max_ms, w[5].over_1s);
}

int main(int argc, char **argv)
{
    char swap[32], swapnode[64], data[32], datanode[64];
    int run = argc == 4 && !strcmp(argv[1], "run");

    if (!run && !(argc == 5 && !strcmp(argv[1], "fsync")))
        die("usage");
    find_disk(strtoull(argv[run ? 3 : 2], NULL, 0), data, datanode);
    mkdir(DATA_DIR, 0700);
    if (mount(datanode, DATA_DIR, "ext4", 0, NULL))
        die("mount-data");
    if (run) {
        find_disk(strtoull(argv[2], NULL, 0), swap, swapnode);        /* the core has swapped it on at boot */
        defaults(swap, data);
        fault_window();
        put("/sys/module/zswap/parameters/enabled", "N");
        rewritten_slots(swap);
        zero_holes(swap);
        zero_with_zram(swap);
    } else {
        fsync_load(data, (unsigned)atoi(argv[3]), atoi(argv[4]));
    }
    if (umount(DATA_DIR))
        die("umount");
    printf("{\"fixture\":\"guestblk_probe\",\"event\":\"done\"}\n");
    return 0;
}
