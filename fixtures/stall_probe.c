/*
 * stall_probe: what a stuck or slow host disk does to the rest of the guest (scripts/core-diskstall.py, docs/PS5_DISK_STALL.md).
 *
 *   stall_probe devs
 *   stall_probe run <fs|swap> <dev> <secs> <arm_kib> <after_ms> <stall_ms> <period_ms> [probes]
 *
 * The core-test blob models the host disk (core/dev/dev_blk_file.c file_test_model: slow calls, STALL windows in which no host call of the disk answers, optionally coupled to the host's page
 * famine).  `run` loads <dev> (the modelled disk) and runs interactive probes that never touch it, measuring how long each of their operations takes:
 *
 *   load  fs    <dev> is an ext4 file system (made by the harness) mounted on /mnt/data: 4 writers (256 KiB writes to new pages; two fsync every 8th write, two never), a sync() every 1.5 s, 2 cold readers
 *         swap  <dev> is a swap device: 2 threads write 2x the guest's free RAM of incompressible anonymous memory over and over, so the kernel swaps out to <dev> and reclaims in every allocator
 *   probes (each a thread; <probes> = comma list of names, default all)
 *         timer    nanosleep(1 ms): the overshoot                       spin     busy loop, gaps between two iterations
 *         alloc    mmap 256 KiB, touch it, munmap                       thread   pthread_create + join
 *         fork     fork + _exit + waitpid                               exec     vfork + execve(/bin/true) + waitpid (a cached binary of the root disk)
 *         tmpfs    create / write 4 KiB / read / unlink on /dev/shm     rootrd   open + read + stat of a cached file of the root disk
 *         kthread  attach and detach a loop device (the workqueue's rescuer kthread: kthreadd creates it, from a lease holder's kernel thread creation)
 *         otherfs  append + fdatasync 4 KiB on /mnt (the scratch disk, another device, another journal, another bdi): is a writer of a healthy disk throttled by the stuck one?
 *         otherbulk  1 MiB of buffered writes to /mnt every 100 ms, no sync: the global dirty limit (balance_dirty_pages) against a bulk writer of the healthy disk
 *   "waits" are the operations that touch <dev> and are expected to stall; they are reported but never judged (wr_fs: write + fsync on the modelled disk's file system, fs only).
 *
 * The model is armed by a doorbell, a 4 KiB O_DIRECT read of <dev> at <arm_kib> KiB (and disarmed by one at <arm_kib>+1024 KiB at the end), so t=0 of the windows is the instant this program
 * starts its probes.  A sample is "in a window" when it overlaps a window plus the second after it (it started before the window's end + 1 s and ended after its start).  One JSON line per probe:
 *   {"fixture":"stall_probe","event":"probe","name":..,"n":..,"p50_us":..,"p99_us":..,"max_us":..,"max_in_us":..,"max_out_us":..,"n_in":..,"gt100ms_in":..,"gt1s_in":..,"gt100ms_out":..}
 * and {"fixture":"stall_probe","event":"load",...} with what the load did.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/loop.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void err(const char *what)
{
    printf("{\"fixture\":\"stall_probe\",\"event\":\"error\",\"what\":\"%s\",\"errno\":%d}\n", what, errno);
    fflush(stdout);
    exit(2);
}

static int put(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY), ok;

    if (fd < 0)
        return -1;
    ok = write(fd, val, strlen(val)) == (ssize_t)strlen(val);
    close(fd);
    return ok ? 0 : -1;
}

static uint64_t vmstat(const char *key)
{
    char line[128];
    size_t kl = strlen(key);
    uint64_t v = 0;
    FILE *f = fopen("/proc/vmstat", "r");

    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (!strncmp(line, key, kl) && line[kl] == ' ') {
            v = strtoull(line + kl + 1, NULL, 10);
            break;
        }
    if (f != NULL)
        fclose(f);
    return v;
}

static uint64_t meminfo_kb(const char *key)
{
    char line[128];
    size_t kl = strlen(key);
    uint64_t v = 0;
    FILE *f = fopen("/proc/meminfo", "r");

    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (!strncmp(line, key, kl) && line[kl] == ':') {
            v = strtoull(line + kl + 1, NULL, 10);
            break;
        }
    if (f != NULL)
        fclose(f);
    return v;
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
                buf[n - 1] = 0;
            close(fd);
        }
        printf("{\"fixture\":\"stall_probe\",\"event\":\"dev\",\"name\":\"%s\",\"sectors\":\"%s\"}\n", e->d_name, buf);
    }
    closedir(d);
    fflush(stdout);
    return 0;
}

/* The guest has no udev: a /dev/<name> that is missing gets a node made from /sys/block/<name>/dev under /mnt (tmpfs is nodev). */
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

/* ---- windows ---- */
static uint64_t t0_ns, win_after_ns, win_len_ns, win_period_ns, run_end_ns;

/* affected: the operation [start, start + lat) overlaps a window [after + k*period, after + k*period + len + 1 s) */
static int in_window(uint64_t start_ns, uint64_t lat_ns)
{
    uint64_t k, ws, we;

    if (win_len_ns == 0)
        return 0;
    for (k = 0; k < 4096; k++) {
        ws = t0_ns + win_after_ns + k * win_period_ns;
        we = ws + win_len_ns + 1000000000ull;
        if (ws >= start_ns + lat_ns)
            return 0;
        if (start_ns < we)
            return 1;
        if (win_period_ns == 0)
            return 0;
    }
    return 0;
}

/* ---- statistics ---- */
struct stat_probe {
    const char *name;
    int judged;                  /* 0: the operation touches the modelled disk (reported, not judged) */
    pthread_mutex_t lock;
    uint64_t n, n_in, gt100_in, gt1s_in, gt100_out, max_ns, max_in_ns, max_out_ns;
    uint64_t sum_ns;
    uint64_t hist[40];           /* log2 of microseconds */
};

static void rec(struct stat_probe *p, uint64_t start, uint64_t lat_ns)
{
    unsigned b = 63 - (unsigned)__builtin_clzll(lat_ns / 1000 + 1);
    int in = in_window(start, lat_ns);

    pthread_mutex_lock(&p->lock);
    p->n++;
    p->sum_ns += lat_ns;
    p->hist[b < 40 ? b : 39]++;
    if (lat_ns > p->max_ns)
        p->max_ns = lat_ns;
    if (in) {
        p->n_in++;
        if (lat_ns > p->max_in_ns)
            p->max_in_ns = lat_ns;
        if (lat_ns > 100000000ull)
            p->gt100_in++;
        if (lat_ns > 1000000000ull)
            p->gt1s_in++;
    } else {
        if (lat_ns > p->max_out_ns)
            p->max_out_ns = lat_ns;
        if (lat_ns > 100000000ull)
            p->gt100_out++;
    }
    pthread_mutex_unlock(&p->lock);
    if (lat_ns > 1000000000ull) {       /* when it happened, for lining up with the harness's snapshots (run start = 0) */
        printf("{\"fixture\":\"stall_probe\",\"event\":\"gap\",\"name\":\"%s\",\"at_ms\":%" PRIu64 ",\"ms\":%" PRIu64 "}\n", p->name, (start - t0_ns) / 1000000, lat_ns / 1000000);
        fflush(stdout);
    }
}

static uint64_t pct_us(const struct stat_probe *p, double q)
{
    uint64_t want = (uint64_t)(p->n * q / 100.0 + 0.999999), acc = 0;

    for (unsigned i = 0; i < 40; i++) {
        acc += p->hist[i];
        if (acc >= want)
            return (1ull << (i + 1)) - 1;
    }
    return p->max_ns / 1000;
}

static void report(const struct stat_probe *p)
{
    printf("{\"fixture\":\"stall_probe\",\"event\":\"probe\",\"name\":\"%s\",\"judged\":%d,\"n\":%" PRIu64 ",\"p50_us\":%" PRIu64 ",\"p99_us\":%" PRIu64 ",\"max_us\":%" PRIu64
           ",\"max_in_us\":%" PRIu64 ",\"max_out_us\":%" PRIu64 ",\"n_in\":%" PRIu64 ",\"gt100ms_in\":%" PRIu64 ",\"gt1s_in\":%" PRIu64 ",\"gt100ms_out\":%" PRIu64 "}\n",
           p->name, p->judged, p->n, pct_us(p, 50), pct_us(p, 99), p->max_ns / 1000, p->max_in_ns / 1000, p->max_out_ns / 1000, p->n_in, p->gt100_in, p->gt1s_in, p->gt100_out);
}

#define NPROBE 16
static struct stat_probe probes[NPROBE];
static int nprobes;
static volatile int stop;

static struct stat_probe *add_probe(const char *name, int judged)
{
    struct stat_probe *p = &probes[nprobes++];

    p->name = name;
    p->judged = judged;
    pthread_mutex_init(&p->lock, NULL);
    return p;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

    nanosleep(&ts, NULL);
}

/* ---- probes: each returns 0 to carry on ---- */
static void op_timer(void *arg)
{
    struct stat_probe *p = arg;
    uint64_t a = now_ns();
    struct timespec ts = { 0, 1000000 };

    nanosleep(&ts, NULL);
    {
        uint64_t e = now_ns() - a;

        rec(p, a, e > 1000000ull ? e - 1000000ull : 0);
    }
}

static void *probe_spin(void *arg)
{
    struct stat_probe *p = arg;
    uint64_t last = now_ns(), t;

    while (!stop) {
        t = now_ns();
        if (t - last > 5000000ull)
            rec(p, last, t - last);
        last = t;
        if ((t & 0xff) == 0)
            sched_yield();
    }
    return NULL;
}

static void op_alloc(void *arg)
{
    struct stat_probe *p = arg;
    uint64_t a = now_ns();
    char *m = mmap(NULL, 256 << 10, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (m != MAP_FAILED) {
        for (size_t i = 0; i < (256 << 10); i += 4096)
            m[i] = 1;
        munmap(m, 256 << 10);
    }
    rec(p, a, now_ns() - a);
}

static void *empty_thread(void *arg)
{
    return arg;
}

static void op_thread(void *arg)
{
    struct stat_probe *p = arg;
    uint64_t a = now_ns();
    pthread_t t;

    if (pthread_create(&t, NULL, empty_thread, NULL) == 0)
        pthread_join(t, NULL);
    rec(p, a, now_ns() - a);
}

static void op_fork(void *arg)
{
    struct stat_probe *p = arg;
    uint64_t a = now_ns();
    pid_t c = fork();

    if (c == 0)
        _exit(0);
    if (c > 0)
        waitpid(c, NULL, 0);
    rec(p, a, now_ns() - a);
}

static void op_exec(void *arg)
{
    struct stat_probe *p = arg;
    uint64_t a = now_ns();
    pid_t c = vfork();

    if (c == 0) {
        execl("/bin/true", "true", (char *)NULL);
        _exit(127);
    }
    if (c > 0)
        waitpid(c, NULL, 0);
    rec(p, a, now_ns() - a);
}

static void op_tmpfs(void *arg)
{
    struct stat_probe *p = arg;
    uint64_t a = now_ns();
    char buf[4096];
    int fd = open("/dev/shm/stall_probe.tmp", O_RDWR | O_CREAT | O_TRUNC, 0600);

    if (fd >= 0) {
        memset(buf, 7, sizeof(buf));
        if (write(fd, buf, sizeof(buf)) < 0 || pread(fd, buf, sizeof(buf), 0) < 0)
            err("tmpfs-io");
        close(fd);
        unlink("/dev/shm/stall_probe.tmp");
    }
    rec(p, a, now_ns() - a);
}

static void op_rootrd(void *arg)
{
    struct stat_probe *p = arg;
    uint64_t a = now_ns();
    char buf[4096];
    struct stat st;
    int fd = open("/etc/passwd", O_RDONLY);

    if (fd >= 0) {
        if (read(fd, buf, sizeof(buf)) < 0 || fstat(fd, &st) < 0)
            err("rootrd");
        close(fd);
    }
    rec(p, a, now_ns() - a);
}

/* A device node from /sys/<path>/dev under /mnt (the guest has no udev, and /dev is no good for a node: tmpfs is nodev there). */
static int open_node(const char *sysdev, const char *out, int flags)
{
    char text[32];
    unsigned maj, min;
    FILE *f = fopen(sysdev, "r");

    if (f == NULL || fgets(text, sizeof(text), f) == NULL || sscanf(text, "%u:%u", &maj, &min) != 2) {
        if (f != NULL)
            fclose(f);
        return -1;
    }
    fclose(f);
    unlink(out);
    if (mknod(out, S_IFBLK | 0600, makedev(maj, min)) != 0 && mknod(out, S_IFCHR | 0600, makedev(maj, min)) != 0)
        return -1;
    return open(out, flags);
}

/* A loop device on a tmpfs file: LOOP_CONFIGURE allocates the device's workqueue (WQ_MEM_RECLAIM), whose rescuer kthread kthreadd creates (the guest's kernel-thread creation), LOOP_CLR_FD
 * destroys it again.  The kernel makes loop0..loop7 itself (CONFIG_BLK_DEV_LOOP_MIN_COUNT), the guest has no udev: a node under /mnt for the one that is free. */
static void op_kthread(void *arg)
{
    struct stat_probe *p = arg;
    static int backing = -1, failed;
    uint64_t a;
    int n, fd = -1;
    char sys[64], path[32];
    struct loop_config cfg;

    if (failed)
        return;
    if (backing < 0) {
        backing = open("/dev/shm/stall_probe.loop", O_RDWR | O_CREAT, 0600);
        if (backing >= 0 && ftruncate(backing, 1 << 20) != 0)
            err("loop-backing");
    }
    for (n = 0; n < 8 && backing >= 0; n++) {
        snprintf(sys, sizeof(sys), "/sys/block/loop%d/dev", n);
        snprintf(path, sizeof(path), "/mnt/loop%d", n);
        fd = open_node(sys, path, O_RDWR);
        if (fd >= 0)
            break;
    }
    if (fd < 0) {
        failed = 1;
        printf("{\"fixture\":\"stall_probe\",\"event\":\"note\",\"what\":\"no loop device: kthread probe skipped\",\"errno\":%d}\n", errno);
        fflush(stdout);
        return;
    }
    a = now_ns();
    memset(&cfg, 0, sizeof(cfg));
    cfg.fd = (uint32_t)backing;
    if (ioctl(fd, LOOP_CONFIGURE, &cfg) == 0) {
        ioctl(fd, LOOP_CLR_FD, 0);
        rec(p, a, now_ns() - a);
    }
    close(fd);
}

/* A bulk writer on the healthy disk: 1 MiB of buffered writes to a file of /mnt, no fsync.  balance_dirty_pages throttles it when the stuck disk's dirty pages fill the global limit. */
static void op_otherbulk(void *arg)
{
    struct stat_probe *p = arg;
    static int fd = -1;
    static uint64_t off;
    static char *buf;
    uint64_t a;

    if (fd < 0) {
        fd = open("/mnt/stall_probe.bulk", O_RDWR | O_CREAT | O_TRUNC, 0600);
        buf = malloc(1 << 20);
        if (fd < 0 || buf == NULL)
            return;
        memset(buf, 3, 1 << 20);
    }
    a = now_ns();
    if (pwrite(fd, buf, 1 << 20, (off_t)off) < 0)
        err("otherbulk");
    off = (off + (1 << 20)) % (24ull << 20);
    rec(p, a, now_ns() - a);
}

static void op_otherfs(void *arg)
{
    struct stat_probe *p = arg;
    static int fd = -1;
    char buf[4096];
    uint64_t a;

    if (fd < 0) {
        fd = open("/mnt/stall_probe.other", O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0)
            return;
    }
    a = now_ns();
    memset(buf, 9, sizeof(buf));
    if (write(fd, buf, sizeof(buf)) < 0 || fdatasync(fd) < 0)
        err("otherfs");
    rec(p, a, now_ns() - a);
}

struct periodic {
    void (*op)(void *);
    struct stat_probe *p;
    unsigned period_ms;
};

static void *probe_loop(void *arg)
{
    struct periodic *pp = arg;

    while (!stop) {
        pp->op(pp->p);
        sleep_ms(pp->period_ms);
    }
    return NULL;
}

/* ---- load ---- */
static uint64_t load_bytes, load_fsync, load_syncs, load_swap_cycles;
static struct stat_probe *wr_probe, *fsync_probe;

static void *fs_writer(void *arg)
{
    long id = (long)arg;
    char path[64];
    char *buf = malloc(256 << 10);
    int fd;
    uint64_t off = 0;
    unsigned i = 0;

    snprintf(path, sizeof(path), "/mnt/data/w%ld", id);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || buf == NULL)
        err("fs-writer-open");
    memset(buf, 0x5a + (int)id, 256 << 10);
    while (!stop) {
        uint64_t a = now_ns();

        if (pwrite(fd, buf, 256 << 10, (off_t)off) < 0)
            break;
        rec(wr_probe, a, now_ns() - a);
        __atomic_add_fetch(&load_bytes, 256 << 10, __ATOMIC_RELAXED);
        off = (off + (256 << 10)) % (240ull << 20);                 /* four files of 240 MiB: new pages until the ring wraps, far more than the 32 MiB dirty limit */
        if (id < 2 && ++i % 8 == 0) {                               /* writers 0 and 1 fsync every 8th write (a journald, a database), 2 and 3 never (a download) */
            a = now_ns();
            fsync(fd);
            rec(fsync_probe, a, now_ns() - a);
            __atomic_add_fetch(&load_fsync, 1, __ATOMIC_RELAXED);
        }
    }
    return NULL;
}

static void *fs_syncer(void *arg)
{
    (void)arg;
    while (!stop) {
        sync();
        __atomic_add_fetch(&load_syncs, 1, __ATOMIC_RELAXED);
        sleep_ms(1500);
    }
    return NULL;
}

static void *fs_reader(void *arg)
{
    char path[64], *buf = malloc(256 << 10);
    int fd;
    uint64_t off = 0;

    snprintf(path, sizeof(path), "/mnt/data/w%ld", (long)arg % 4);
    while (!stop) {
        fd = open(path, O_RDONLY);
        if (fd >= 0) {
            posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
            if (pread(fd, buf, 256 << 10, (off_t)off) < 0)
                err("fs-reader");
            close(fd);
        }
        off = (off + (256 << 10)) % (32ull << 20);
        sleep_ms(20);
    }
    return NULL;
}

static uint64_t hog_mib;

static void *swap_hog(void *arg)
{
    uint64_t seed = 0x2545f4914f6cdd1dull ^ (uint64_t)(long)arg, per = hog_mib << 20;
    char *m = mmap(NULL, per, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (m == MAP_FAILED)
        err("hog-mmap");
    while (!stop) {
        for (uint64_t i = 0; i < per / 8 && !stop; i++) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            ((uint64_t *)m)[i] = seed | 1;
        }
        __atomic_add_fetch(&load_swap_cycles, 1, __ATOMIC_RELAXED);
    }
    munmap(m, per);
    return NULL;
}

static int run(const char *kind, const char *dev, double secs, unsigned arm_kib, unsigned after_ms, unsigned stall_ms, unsigned period_ms, const char *want)
{
    struct { const char *name; void (*op)(void *); unsigned period_ms; } table[] = {
        { "timer", op_timer, 2 }, { "alloc", op_alloc, 5 }, { "thread", op_thread, 20 }, { "fork", op_fork, 100 }, { "exec", op_exec, 500 },
        { "tmpfs", op_tmpfs, 10 }, { "rootrd", op_rootrd, 50 }, { "kthread", op_kthread, 300 }, { "otherfs", op_otherfs, 100 }, { "otherbulk", op_otherbulk, 100 },
    };
    struct stat_probe *spin = NULL;
    struct periodic pp[16];
    int nth = 0, fs = !strcmp(kind, "fs"), fd, i;
    char *buf, text[256];
    uint64_t v0[8], mem_mib;

    if (fs) {
        mkdir("/mnt/data", 0700);
        if (mount(dev, "/mnt/data", "ext4", 0, "") != 0)
            err("mount");
        wr_probe = add_probe("wr_fs", 0);
        fsync_probe = add_probe("fsync_fs", 0);
    } else {
        int sfd;
        uint64_t dev_pages, sizes[3] = { 0 };
        unsigned char hdr[4096];
        uint32_t h[3];

        swapoff(dev);                                          /* the disk may be active swap from an earlier run (ETXTBSY) */
        sfd = open(dev, O_RDWR);
        if (sfd < 0)
            err("open-swap");
        dev_pages = (uint64_t)lseek(sfd, 0, SEEK_END) / 4096;
        memset(hdr, 0, sizeof(hdr));
        h[0] = 1;
        h[1] = (uint32_t)(dev_pages - 1);
        h[2] = 0;
        (void)sizes;
        memcpy(hdr + 1024, h, sizeof(h));
        memcpy(hdr + 4096 - 10, "SWAPSPACE2", 10);
        if (pwrite(sfd, hdr, 4096, 0) != 4096)
            err("mkswap");
        close(sfd);
        put("/sys/module/zswap/parameters/enabled", "N");
        swapoff(dev);
        if (swapon(dev, 0) != 0)
            err("swapon");
    }
    if (want != NULL && strstr(want, "nowbt") != NULL) {         /* option token: blk-wbt off on the modelled disk (writeback throttling in front of every writer, swap-out included) */
        char wbt[96];
        const char *dn = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;

        snprintf(wbt, sizeof(wbt), "/sys/block/%s/queue/wbt_lat_usec", dn);
        printf("{\"fixture\":\"stall_probe\",\"event\":\"note\",\"what\":\"wbt off %s\",\"rc\":%d}\n", wbt, put(wbt, "0"));
        fflush(stdout);
    }
    for (i = 0; i < (int)(sizeof(table) / sizeof(table[0])); i++) {
        if (want != NULL && want[0] != 0 && !strstr(want, "nowbt") && !strstr(want, table[i].name))
            continue;
        pp[nth].op = table[i].op;
        pp[nth].p = add_probe(table[i].name, 1);
        pp[nth].period_ms = table[i].period_ms;
        nth++;
    }

    if (want == NULL || want[0] == 0 || strstr(want, "nowbt") || strstr(want, "spin"))
        spin = add_probe("spin", 1);

    /* doorbell: arm the model, t=0 of the windows */
    if (posix_memalign((void **)&buf, 4096, 4096))
        err("memalign");
    fd = open(dev, O_RDONLY | O_DIRECT);
    if (fd < 0 || pread(fd, buf, 4096, (off_t)arm_kib << 10) != 4096)
        err("doorbell");
    t0_ns = now_ns();
    win_after_ns = (uint64_t)after_ms * 1000000ull;
    win_len_ns = (uint64_t)stall_ms * 1000000ull;
    win_period_ns = (uint64_t)period_ms * 1000000ull;
    run_end_ns = t0_ns + (uint64_t)(secs * 1e9);
    v0[0] = vmstat("pswpout");
    v0[1] = vmstat("allocstall_normal") + vmstat("allocstall_movable");
    v0[2] = vmstat("pgmajfault");
    v0[3] = vmstat("nr_dirtied");
    mem_mib = meminfo_kb("MemAvailable") >> 10;
    hog_mib = mem_mib * 6 / 10 + 16;                       /* two hogs: together ~1.2x the available memory */

    {
        pthread_t tt[40];
        int nt = 0;

        if (fs) {
            for (long w = 0; w < 4; w++)
                pthread_create(&tt[nt++], NULL, fs_writer, (void *)w);
            pthread_create(&tt[nt++], NULL, fs_syncer, NULL);
            for (long r = 0; r < 2; r++)
                pthread_create(&tt[nt++], NULL, fs_reader, (void *)r);
        } else {
            for (long h = 0; h < 2; h++)
                pthread_create(&tt[nt++], NULL, swap_hog, (void *)h);
        }
        for (i = 0; i < nth; i++)
            pthread_create(&tt[nt++], NULL, probe_loop, &pp[i]);
        if (spin != NULL)
            pthread_create(&tt[nt++], NULL, probe_spin, spin);
        while (now_ns() < run_end_ns)
            sleep_ms(100);
        stop = 1;
        /* the doorbell's second ring: the model stops stalling, the load drains */
        if (pread(fd, buf, 4096, ((off_t)arm_kib + 1024) << 10) < 0)
            errno = 0;
        for (i = 0; i < nt; i++)
            pthread_join(tt[i], NULL);
    }
    for (i = 0; i < nprobes; i++)
        report(&probes[i]);
    snprintf(text, sizeof(text), ",\"kind\":\"%s\",\"bytes\":%" PRIu64 ",\"fsyncs\":%" PRIu64 ",\"syncs\":%" PRIu64 ",\"swap_cycles\":%" PRIu64 ",\"pswpout\":%" PRIu64
             ",\"allocstall\":%" PRIu64 ",\"majflt\":%" PRIu64 ",\"dirtied\":%" PRIu64 ",\"mem_mib\":%" PRIu64 ",\"hog_mib\":%" PRIu64,
             kind, load_bytes, load_fsync, load_syncs, load_swap_cycles, vmstat("pswpout") - v0[0], vmstat("allocstall_normal") + vmstat("allocstall_movable") - v0[1],
             vmstat("pgmajfault") - v0[2], vmstat("nr_dirtied") - v0[3], mem_mib, hog_mib);
    printf("{\"fixture\":\"stall_probe\",\"event\":\"load\"%s}\n", text);
    fflush(stdout);
    if (fs)
        umount("/mnt/data");
    else
        swapoff(dev);
    return 0;
}

/* dirty: the guest's current writeback thresholds (pages) from /proc/vmstat: they follow the host's free pages (host op host_dirty_cap) */
static int dirty(void)
{
    FILE *f = fopen("/proc/vmstat", "r");
    char key[64];
    unsigned long long v, thr = 0, bg = 0;

    if (f == NULL)
        { err("vmstat"); return 1; }
    while (fscanf(f, "%63s %llu", key, &v) == 2) {
        if (!strcmp(key, "nr_dirty_threshold"))
            thr = v;
        else if (!strcmp(key, "nr_dirty_background_threshold"))
            bg = v;
    }
    fclose(f);
    printf("{\"fixture\":\"stall_probe\",\"event\":\"dirty\",\"thresh_pages\":%llu,\"bg_pages\":%llu}\n", thr, bg);
    return 0;
}

int main(int argc, char **argv)
{
    char nb[96];

    if (argc >= 2 && !strcmp(argv[1], "dirty"))
        return dirty();
    if (argc >= 2 && !strcmp(argv[1], "devs"))
        return devs();
    if (argc >= 9 && !strcmp(argv[1], "run")) {
        /* the probe table of op_* takes `arg` = the stat; adapt the spin/timer signatures */
        return run(argv[2], node(argv[3], nb, sizeof(nb)), atof(argv[4]), (unsigned)strtoul(argv[5], NULL, 0), (unsigned)strtoul(argv[6], NULL, 0), (unsigned)strtoul(argv[7], NULL, 0),
                   (unsigned)strtoul(argv[8], NULL, 0), argc > 9 ? argv[9] : "");
    }
    err("usage");
    return 2;
}
