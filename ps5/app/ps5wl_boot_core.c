/*
 * ps5wl_boot_core.c - the in-app BOOT recipe (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2 session sequence step 4, linked into ps5wl with -Dsession_boot_c=<this file>).
 *
 * Runs in the FOREGROUND APP after ml_attach (stage 5 CONTROL | ATTACH | BIND) on a core that the plain payload INIT'd and PREPAREd (`core:2:prepare`): the kproc "lkl" already exists, so BOOT only
 * adopts the host layer and creates kthreads inside it; every Linux process is forked later by the kproc's spawn kthread, never by the app (user rule 2026-11-20).  Nothing here forks, execs or
 * creates a thread.
 *
 *   1. open the root disk image (a GPT/ext4 distribution image), read its size, filesystem and open flags without changing it;
 *   2. open the app's socket directories: the vtest (Venus) server's, PulseAudio's, ps5wl's own Wayland socket's;
 *   3. LKL_CTL_BOOT with MOUNT_ROOT | EARLY_MOUNTS | PAD_INPUT | FASTCALL (and FASTIDENT | FASTFUTEX for a UP blob), virtio-gpu over the vtest server
 *      with optional GPU_VIRGL in gpu_flags (not the global BOOT flags), and a KMS scanout of the PS5 screen
 *      (so the virtio-input keyboard/tablet exist: Quit's KEY_POWER needs the keyboard),
 *      virtio-snd over PulseAudio, the scanout shown as a fullscreen window of ps5wl's Wayland socket (gpu_wl_*), the
 *      host-socket NIC, RAM from the accepted donation (or native-app default);
 *   4. LKL_CTL_BRIDGE ADD of ps5wl's Wayland socket into the guest (/run/lkl-bridge/wayland-0): bridges are added AFTER BOOT returns (the guest FS exists then), exactly like the
 *      desktop scripts (scripts/core-desktop.py).
 *
 * Configuration: the native app's environment and ACTUAL accepted donation, not guest-Linux settings.
 * PS5WL_SESSION_CONFIG optionally names a key=value file. Legacy env
 * overrides win over file values. disk.N and xmount.N are numbered from 0
 * without gaps; xmount uses numeric ABI flags and six | separated fields.
 * PS5WL_LKL_ROOT_IMG
 * defaults to /data/lkl/root.img; PS5WL_LKL_RAM_MIB defaults to 192 without donation or to the accepted donation
 * minus PS5WL_BOOT_RESERVE_MIB when donated (leave backed, aligned RAM for the core's hosted page-table reserve).
 * An explicit native-app PS5WL_LKL_RAM_MIB may request less but cannot consume the reserve; it does not change extents.
 * PS5WL_LKL_TRY_UNDERLYING=1 (native-app diagnostic only) may open the
 * underlying /user/data path after dev+ino identity, or verified /data
 * nullfs provenance and matching inode/type/size/mtime/content at both ends.
 * PS5WL_LKL_PART defaults to 0 (whole disk), PS5WL_LKL_ROOT_OPTS configures mount options.
 * The native socket directories default to /system_tmp for Venus and Wayland and
 * /system_tmp/pulse for sound; PS5WL_GPU_DIR, PS5WL_SND_DIR and PS5WL_WL_DIR
 * override them separately. PS5WL_SOCK_DIR keeps the old shared-directory
 * contract for embedded host fixtures, with PS5WL_{GPU,SND,WL}_NAME overrides.
 * PS5WL_SCANOUT_W/H default to 1920x1080.
 * PS5WL_CPUS=game (default) or all selects the fixed PS5 CPU set at BOOT.
 * Optional session key: boot.lease_watchdog_ms (default 0/off).
 * Returns 0 or -errno (the BOOT/BRIDGE errno, -ENOENT for a missing image/socket directory).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __FreeBSD__
#include <sys/mount.h>
#else
#include <sys/vfs.h>
#endif
#include <unistd.h>

#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"

/* FreeBSD ABI value; Linux host tests get the real one from <fcntl.h> (_GNU_SOURCE). */
#ifndef O_DIRECT
#define O_DIRECT 0x00010000
#endif

extern int ps5wl_core_ctl(unsigned op, void *args);            /* syscall(210, op, args): 0 or -errno (session_ps5.c) */
/* Uses the compositor's existing log channel; these read-only queries never
 * change the native file descriptor or the guest root image. */
extern void ps5wl_boot_disk_log(const char *fmt, ...);

#define RECIPE_VTEST_NAME   "ps5wl-gpu-0"                      /* gpud's PS5 vtest endpoint */
#define RECIPE_PULSE_NAME   "native"                            /* inside /system_tmp/pulse */
#define RECIPE_WAYLAND_NAME "wayland-0"
#define RECIPE_LEGACY_VTEST_NAME "vtest"
#define RECIPE_LEGACY_PULSE_NAME "pulse/native"
#define RECIPE_WAYLAND_GUEST "/run/lkl-bridge/wayland-0"
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
#if defined(PS5WL_BOOT_RESERVE_MIB) && PS5WL_BOOT_RESERVE_MIB >= PS5WL_DONATE_MIB
#error "BOOT reserve must leave positive guest RAM"
#endif
#if defined(PS5WL_BOOT_RESERVE_MIB) && PS5WL_BOOT_RESERVE_MIB > 0 && PS5WL_BOOT_RESERVE_MIB < 4
#error "Nonzero BOOT reserve must leave at least 4 MiB of donated slack"
#endif
#if defined(PS5WL_BOOT_RESERVE_MIB)
#define PS5WL_BOOT_DEFAULT_RAM_MIB (PS5WL_DONATE_MIB - PS5WL_BOOT_RESERVE_MIB)
#else
#define PS5WL_BOOT_DEFAULT_RAM_MIB PS5WL_DONATE_MIB
#endif
#elif defined(PS5WL_BOOT_RESERVE_MIB) && PS5WL_BOOT_RESERVE_MIB > 0
#error "BOOT reserve needs a donation"
#else
#define PS5WL_BOOT_DEFAULT_RAM_MIB 192u
#endif

static unsigned env_uint(const char *name, unsigned def)
{
    const char *v = getenv(name);
    char *end;
    unsigned long n;

    if (v == NULL || *v == 0)
        return def;
    n = strtoul(v, &end, 0);
    return *end == 0 ? (unsigned)n : def;
}

static const char *env_str(const char *name, const char *def)
{
    const char *v = getenv(name);

    return v != NULL && *v != 0 ? v : def;
}

#define RECIPE_CMDLINE_MAX 766
/* tty0 backs /dev/console; ttyLKL0 still forwards printk to the core ring. */
static const char base_cmdline[] =
    "loglevel=7 printk.devkmsg=on vkms.disable=1 snd_aloop.enable=0 console=ttyLKL0 console=tty0";

struct session_config {
    struct {
        char *path;
        unsigned flags;
        struct lkl_boot_stripe_set *sets;
        char **parts;
        lkl_s32 *fds;
        unsigned set_count, part_count;
    } disk[LKL_BOOT_MAX_DISKS];
    struct lkl_boot_xmount xmount[LKL_BOOT_MAX_XMOUNTS];
    const char *opts, *fstype, *newroot, *sock_dir, *cmdline_extra;
    unsigned ndisks, nxmounts, root_disk, root_part, gpu_mib, ram_mib, slack_mib;
    unsigned lease_watchdog_ms;
    int has_ram, has_slack, has_io_direct, has_zswap;
    unsigned io_direct, zswap;
};

/* The app serializes BOOT; pointers into this file buffer live through it. */
static char config_text[131072];
static struct session_config config;
static char cmdline_buf[RECIPE_CMDLINE_MAX + 1];

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = 0;
    return s;
}

static int config_uint(const char *v, unsigned max, unsigned *out)
{
    char *end;
    unsigned long n;

    if (*v < '0' || *v > '9') return -EINVAL;
    errno = 0;
    n = strtoul(v, &end, v[0] == '0' && (v[1] == 'x' || v[1] == 'X') ? 16 : 10);
    if (errno == ERANGE || *end || n > max) return -EINVAL;
    *out = (unsigned)n;
    return 0;
}

static int config_stripe_sets(struct session_config *c, unsigned disk, char *value)
{
    unsigned nsets = 1, nparts = 1, index = 0;
    struct lkl_boot_stripe_set *sets;
    char **paths;
    lkl_s32 *fds;
    void *storage;
    char *cursor = value;

    for (const char *p = value; *p; p++) {
        nsets += *p == '+';
        nparts += *p == '|' || *p == '+';
    }
    storage = calloc(1, (size_t)nsets * sizeof(*sets) +
                       (size_t)nparts * (sizeof(*paths) + sizeof(*fds)));
    if (storage == NULL)
        return -ENOMEM;
    sets = storage;
    paths = (char **)(sets + nsets);
    fds = (lkl_s32 *)(paths + nparts);
    for (unsigned i = 0; i < nparts; i++)
        fds[i] = -1;
    for (unsigned s = 0; s < nsets; s++) {
        char *at = strchr(cursor, '@'), *end, *unit, *plus = strchr(cursor, '+');
        unsigned first = index;
        unsigned long long bytes, stripe, expected;
        char separator = 0;

        if (at == NULL || (plus && at > plus))
            goto invalid;
        *at++ = 0;
        unit = strchr(cursor, '/');
        if (unit == NULL)
            goto invalid;
        *unit++ = 0;
        if (*cursor < '0' || *cursor > '9')
            goto invalid;
        errno = 0;
        bytes = strtoull(cursor, &end, 10);
        if (errno == ERANGE || *end || bytes == 0)
            goto invalid;
        errno = 0;
        stripe = strtoull(unit, &end, 10);
        if (errno == ERANGE || *end ||
            (stripe != 65536 && stripe != 262144 && stripe != 1048576) ||
            bytes % stripe)
            goto invalid;
        cursor = at;
        for (;;) {
            char *delimiter = strpbrk(cursor, "|+");

            separator = delimiter ? *delimiter : 0;
            if (delimiter)
                *delimiter = 0;
            if (*cursor != '/' || index == nparts)
                goto invalid;
            paths[index++] = cursor;
            cursor = delimiter ? delimiter + 1 : NULL;
            if (separator != '|')
                break;
        }
        /* the part count of the 8 GiB layout (every set made before disk_stripe_v2) or of the 2 GiB layout */
        expected = index - first;
        if (!lkl_boot_stripe_parts_ok(bytes, expected) || bytes / stripe < expected ||
            ((bytes / stripe + expected - 1) / expected) *
                stripe > LKL_BOOT_STRIPE_MAX_PART_BYTES ||
            (s + 1 < nsets ? separator != '+' : separator != 0))
            goto invalid;
        sets[s] = (struct lkl_boot_stripe_set){
            .size = bytes, .part_count = index - first, .stripe_bytes = (lkl_u32)stripe,
            .fds = fds + first,
        };
    }
    if (index != nparts)
        goto invalid;
    c->disk[disk].path = paths[0];
    c->disk[disk].sets = sets;
    c->disk[disk].parts = paths;
    c->disk[disk].fds = fds;
    c->disk[disk].set_count = nsets;
    c->disk[disk].part_count = nparts;
    return 0;
invalid:
    free(storage);
    return -EINVAL;
}

static int config_disk(struct session_config *c, unsigned n, char *value)
{
    char *suffix = strchr(value, ':');
    unsigned flags = 0;

    if (suffix) *suffix++ = 0;
    if (!*value || c->disk[n].path) return -EINVAL;
    while (suffix) {
        unsigned flag;
        char *next = strchr(suffix, ':');
        if (next) *next++ = 0;
        if (!strcmp(suffix, "ro")) flag = LKL_BOOT_F_DISK_RO;
        else if (!strcmp(suffix, "swap")) flag = LKL_BOOT_F_DISK_SWAP;
        else if (!strcmp(suffix, "grow")) flag = LKL_BOOT_F_DISK_GROW;
        else if (!strcmp(suffix, "stripe1")) flag = LKL_BOOT_F_DISK_STRIPED;
        else return -EINVAL;
        if (flags & flag) return -EINVAL;
        flags |= flag;
        suffix = next;
    }
    if ((flags & LKL_BOOT_F_DISK_STRIPED) != 0) {
        int e = config_stripe_sets(c, n, value);

        if (e)
            return e;
    } else {
        c->disk[n].path = value;
    }
    c->disk[n].flags = flags;
    if (n >= c->ndisks) c->ndisks = n + 1;
    return 0;
}

static int config_xmount(struct session_config *c, unsigned n, char *value)
{
    char *field[6] = { value };
    unsigned flags, disk;
    struct lkl_boot_xmount *x = &c->xmount[n];

    for (unsigned i = 1; i < 6; i++) {
        char *sep = strchr(field[i - 1], '|');
        if (!sep) return -EINVAL;
        *sep = 0;
        field[i] = sep + 1;
    }
    if (strchr(field[5], '|') || x->path || field[4][0] != '/' ||
        config_uint(field[0], UINT_MAX, &flags) || config_uint(field[1], LKL_BOOT_MAX_DISKS - 1, &disk))
        return -EINVAL;
    *x = (struct lkl_boot_xmount){
        .flags = flags, .disk = disk, .source = *field[2] ? field[2] : NULL,
        .fstype = *field[3] ? field[3] : NULL, .path = field[4],
        .options = *field[5] ? field[5] : NULL,
    };
    if (n >= c->nxmounts) c->nxmounts = n + 1;
    return 0;
}

static int config_line(struct session_config *c, char *line)
{
    unsigned n;
    char *key = trim(line);
    if (!*key || *key == '#') return 0;
    char *value = strchr(key, '=');
    if (!value) return -EINVAL;
    *value++ = 0;
    key = trim(key);
    value = trim(value);
    if (!strncmp(key, "disk.", 5)) {
        return config_uint(key + 5, LKL_BOOT_MAX_DISKS - 1, &n) ? -EINVAL : config_disk(c, n, value);
    }
    if (!strncmp(key, "xmount.", 7))
        return config_uint(key + 7, LKL_BOOT_MAX_XMOUNTS - 1, &n) ? -EINVAL : config_xmount(c, n, value);
    if (!strcmp(key, "root.disk")) return config_uint(value, LKL_BOOT_MAX_DISKS - 1, &c->root_disk);
    if (!strcmp(key, "root.part")) return config_uint(value, 255, &c->root_part);
    if (!strcmp(key, "gpu.region_mib")) return config_uint(value, UINT_MAX, &c->gpu_mib);
    if (!strcmp(key, "swap.zswap")) {
        c->has_zswap = 1;
        return config_uint(value, 1, &c->zswap);
    }
    if (!strcmp(key, "io.direct")) {
        c->has_io_direct = 1;
        return config_uint(value, 1, &c->io_direct);
    }
    if (!strcmp(key, "boot.lease_watchdog_ms")) {
        if (config_uint(value, 3600000u, &c->lease_watchdog_ms)) return -EINVAL;
        return c->lease_watchdog_ms && c->lease_watchdog_ms < 50 ? -EINVAL : 0;
    }
    if (!strcmp(key, "ram.mib")) {
        c->has_ram = 1;
        return config_uint(value, UINT_MAX, &c->ram_mib);
    }
    if (!strcmp(key, "ram.boot_slack_mib")) {
        c->has_slack = 1;
        if (config_uint(value, UINT_MAX, &c->slack_mib)) return -EINVAL;
        return c->slack_mib && c->slack_mib < 4 ? -EINVAL : 0;
    }
    if (!strcmp(key, "root.fstype")) c->fstype = value;
    else if (!strcmp(key, "root.opts")) c->opts = value;
    else if (!strcmp(key, "newroot")) c->newroot = value;
    else if (!strcmp(key, "sock.dir")) c->sock_dir = value;
    else if (!strcmp(key, "cmdline.extra")) c->cmdline_extra = value;
    /* Other keys can be owned by the compositor or manager. */
    return 0;
}

static int load_session_config(void)
{
    const char *path = env_str("PS5WL_SESSION_CONFIG", NULL);

    for (unsigned i = 0; i < LKL_BOOT_MAX_DISKS; i++)
        free(config.disk[i].sets);
    memset(&config, 0, sizeof(config));
    config.gpu_mib = 4096;
    if (!path) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return -errno;
    size_t got = fread(config_text, 1, sizeof(config_text), f);
    int e = ferror(f) ? -EIO : got == sizeof(config_text) ? -E2BIG : 0;
    fclose(f);
    if (e) return e;
    if (memchr(config_text, 0, got)) return -EINVAL;
    config_text[got] = 0;
    for (char *line = config_text, *next; line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        if ((e = config_line(&config, line)) != 0) return e;
    }
    for (unsigned i = 0; i < config.ndisks; i++)
        if (!config.disk[i].path) return -EINVAL;
    for (unsigned i = 0; i < config.nxmounts; i++)
        if (!config.xmount[i].path) return -EINVAL;
    if (config.root_disk >= (config.ndisks ? config.ndisks : 1)) return -EINVAL;
    return 0;
}

static int open_dir(const char *base, const char *sub)
{
    char path[256];
    size_t n = strlen(base);

    if (n + 1 + strlen(sub) >= sizeof(path))
        return -ENAMETOOLONG;
    memcpy(path, base, n);
    path[n] = 0;
    if (sub[0] != 0) {
        path[n++] = '/';
        strcpy(path + n, sub);
    }
    {
        const int fd = open(path, O_RDONLY | O_DIRECTORY);

        return fd < 0 ? -errno : fd;
    }
}

static int copy_name(char *dst, size_t cap, const char *src)
{
    if (strlen(src) >= cap)
        return -ENAMETOOLONG;
    strcpy(dst, src);
    return 0;
}
/* The nullfs wrapper gives a different st_dev for the same backing vnode.
 * Only this exact /data <- /user/data mount permits cross-device equivalence. */
static int underlying_is_same_mount(int disk)
{
#ifdef __FreeBSD__
    struct statfs fs;
    if (fstatfs(disk, &fs) != 0) {
        ps5wl_boot_disk_log("underlying mount check failed errno=%d", errno);
        return 0;
    }
    int exact = strcmp(fs.f_fstypename, "nullfs") == 0 &&
        strcmp(fs.f_mntonname, "/data") == 0 &&
        strcmp(fs.f_mntfromname, "/user/data") == 0;
    ps5wl_boot_disk_log("underlying mount check type=%s mount=%s source=%s exact=%d",
        fs.f_fstypename, fs.f_mntonname, fs.f_mntfromname, exact);
    return exact;
#elif defined(PS5WL_BOOT_RECIPE_TEST)
    (void)disk;
    int exact = env_uint("PS5WL_TEST_NULLFS", 0) == 1;
    ps5wl_boot_disk_log("underlying mount check type=%s mount=%s source=%s exact=%d",
        exact ? "nullfs" : "other", exact ? "/data" : "other",
        exact ? "/user/data" : "other", exact);
    return exact;
#else
    (void)disk;
    return 0;
#endif
}

static int read_exact_at(int fd, unsigned char *buf, size_t count, off_t at)
{
    size_t done = 0;
    while (done < count) {
        ssize_t n = pread(fd, buf + done, count - done, at + (off_t)done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -errno;
        if (n == 0)
            return -EIO;
        done += (size_t)n;
    }
    return 0;
}

/* Compare both ends without reading the entire sparse disk (which can be
 * hundreds of GiB). Reject short reads and changes, not just mismatched data. */
static int same_image_edges(int first, int second, off_t size)
{
    unsigned char one[4096], two[4096];
    const off_t span = size < 65536 ? size : 65536;
    for (int edge = 0; edge < 2; edge++) {
        off_t begin = edge == 0 ? 0 : size - span;
        for (off_t off = 0; off < span; ) {
            size_t n = (size_t)(span - off);
            if (n > sizeof(one))
                n = sizeof(one);
            int rc = read_exact_at(first, one, n, begin + off);
            if (rc == 0)
                rc = read_exact_at(second, two, n, begin + off);
            if (rc != 0) {
                ps5wl_boot_disk_log("underlying content read failed edge=%d offset=%lld rc=%d",
                    edge, (long long)(begin + off), rc);
                return rc;
            }
            if (memcmp(one, two, n) != 0) {
                ps5wl_boot_disk_log("underlying content mismatch edge=%d offset=%lld bytes=%zu",
                    edge, (long long)(begin + off), n);
                return -EILSEQ;
            }
            off += (off_t)n;
        }
    }
    ps5wl_boot_disk_log("underlying content match first=%lld last=%lld bytes each",
        (long long)span, (long long)span);
    return 0;
}

#ifdef PS5WL_BOOT_RECIPE_TEST
int ps5wl_boot_test_edges(int first, int second, off_t size)
{
    return same_image_edges(first, second, size);
}
#endif

static int same_image_identity(int disk, int other, const struct stat *st,
    const struct stat *candidate)
{
    int nullfs = underlying_is_same_mount(disk);
    int dev_same = st->st_dev == candidate->st_dev;
#ifdef PS5WL_BOOT_RECIPE_TEST
    if (env_uint("PS5WL_TEST_FAKE_DEV_MISMATCH", 0) == 1)
        dev_same = 0; /* Fake nullfs hides its underlying st_dev on Linux. */
#endif
    ps5wl_boot_disk_log("underlying compare dev=%llu/%llu dev_equal=%d ino=%llu/%llu "
        "mode=%#o/%#o regular=%d/%d size=%lld/%lld mtime=%lld.%09ld/%lld.%09ld nullfs=%d",
        (unsigned long long)st->st_dev, (unsigned long long)candidate->st_dev,
        dev_same, (unsigned long long)st->st_ino, (unsigned long long)candidate->st_ino,
        (unsigned)st->st_mode, (unsigned)candidate->st_mode,
        S_ISREG(st->st_mode), S_ISREG(candidate->st_mode),
        (long long)st->st_size, (long long)candidate->st_size,
        (long long)st->st_mtim.tv_sec, st->st_mtim.tv_nsec,
        (long long)candidate->st_mtim.tv_sec, candidate->st_mtim.tv_nsec, nullfs);
    if ((!dev_same && !nullfs) || st->st_ino != candidate->st_ino ||
        !S_ISREG(st->st_mode) || !S_ISREG(candidate->st_mode) ||
        st->st_size != candidate->st_size ||
        st->st_mtim.tv_sec != candidate->st_mtim.tv_sec ||
        st->st_mtim.tv_nsec != candidate->st_mtim.tv_nsec) {
        ps5wl_boot_disk_log("underlying identity rejected; retaining /data");
        return 0;
    }
    if (same_image_edges(disk, other, st->st_size) != 0) {
        ps5wl_boot_disk_log("underlying contents rejected; retaining /data");
        return 0;
    }
    ps5wl_boot_disk_log("underlying identity accepted route=%s",
        dev_same ? "dev+ino" : "verified-nullfs");
    return 1;
}

/* The pathname can be replaced between the checked read-only open and the
 * final read-write open: the second fd must still be the checked vnode. */
static int same_reopened_identity(int rw, const struct stat *checked)
{
    struct stat now;
    if (fstat(rw, &now) != 0) {
        ps5wl_boot_disk_log("underlying read-write fstat failed errno=%d", errno);
        return 0;
    }
    ps5wl_boot_disk_log("underlying reopen compare dev=%llu/%llu ino=%llu/%llu "
        "mode=%#o/%#o regular=%d/%d size=%lld/%lld mtime=%lld.%09ld/%lld.%09ld",
        (unsigned long long)checked->st_dev, (unsigned long long)now.st_dev,
        (unsigned long long)checked->st_ino, (unsigned long long)now.st_ino,
        (unsigned)checked->st_mode, (unsigned)now.st_mode,
        S_ISREG(checked->st_mode), S_ISREG(now.st_mode),
        (long long)checked->st_size, (long long)now.st_size,
        (long long)checked->st_mtim.tv_sec, checked->st_mtim.tv_nsec,
        (long long)now.st_mtim.tv_sec, now.st_mtim.tv_nsec);
    return checked->st_dev == now.st_dev && checked->st_ino == now.st_ino &&
        S_ISREG(checked->st_mode) && S_ISREG(now.st_mode) &&
        checked->st_size == now.st_size &&
        checked->st_mtim.tv_sec == now.st_mtim.tv_sec &&
        checked->st_mtim.tv_nsec == now.st_mtim.tv_nsec;
}

static void log_disk_metadata(const char *path, int disk, const struct stat *st)
{
    struct statfs fs = {0};
    int fl = fcntl(disk, F_GETFL);
#ifndef __FreeBSD__
    (void)path;
#endif

    if (fstatfs(disk, &fs) == 0) {
#ifdef __FreeBSD__
        ps5wl_boot_disk_log("file fs type=%s mount=%s source=%s flags=%#lx bsize=%ld iosize=%ld blocks=%llu bfree=%llu",
            fs.f_fstypename, fs.f_mntonname, fs.f_mntfromname, (unsigned long)fs.f_flags,
            (long)fs.f_bsize, (long)fs.f_iosize,
            (unsigned long long)fs.f_blocks, (unsigned long long)fs.f_bfree);
#else
        ps5wl_boot_disk_log("file fs type=%#lx flags=%#lx bsize=%ld blocks=%llu bfree=%llu",
            (unsigned long)fs.f_type, (unsigned long)fs.f_flags, (long)fs.f_bsize,
            (unsigned long long)fs.f_blocks, (unsigned long long)fs.f_bfree);
#endif
    } else {
        ps5wl_boot_disk_log("file fstatfs failed errno=%d", errno);
    }
    if (fl < 0)
        ps5wl_boot_disk_log("file F_GETFL failed errno=%d", errno);
    ps5wl_boot_disk_log("file open_flags=%#x size=%lld blocks512=%lld blksize=%lld dev=%llu ino=%llu",
        fl, (long long)st->st_size, (long long)st->st_blocks, (long long)st->st_blksize,
        (unsigned long long)st->st_dev, (unsigned long long)st->st_ino);
#ifdef __FreeBSD__
    if (fs.f_fstypename[0] && strchr(path, '/')) {
        char parent_path[256];
        const char *slash = strrchr(path, '/');
        size_t n = (size_t)(slash - path);
        if (n == 0)
            n = 1;
        if (n >= sizeof(parent_path)) {
            ps5wl_boot_disk_log("parent path too long");
            return;
        }
        memcpy(parent_path, path, n);
        parent_path[n] = 0;
        int parent_fd = open(parent_path, O_RDONLY | O_DIRECTORY);
        if (parent_fd < 0) {
            ps5wl_boot_disk_log("parent open failed errno=%d", errno);
            return;
        }
        struct statfs parent;
        if (fstatfs(parent_fd, &parent) != 0)
            ps5wl_boot_disk_log("parent fstatfs failed errno=%d", errno);
        else if (memcmp(&parent.f_fsid, &fs.f_fsid, sizeof(fs.f_fsid)) != 0 ||
                strcmp(parent.f_mntonname, fs.f_mntonname) != 0)
            ps5wl_boot_disk_log("parent fs type=%s mount=%s source=%s flags=%#lx bsize=%ld iosize=%ld blocks=%llu bfree=%llu",
                parent.f_fstypename, parent.f_mntonname, parent.f_mntfromname,
                (unsigned long)parent.f_flags, (long)parent.f_bsize, (long)parent.f_iosize,
                (unsigned long long)parent.f_blocks, (unsigned long long)parent.f_bfree);
        close(parent_fd);
    }
#endif
}

/* The args live in .bss: lkl_ctl_boot_args is large and the app thread's stack is not. */
static struct lkl_ctl_boot_args boot_args;
static struct lkl_ctl_bridge_args bridge_args;
static char root_opts_buf[LKL_BOOT_ROOT_OPTS_MAX];

int ps5wl_session_virgl_enabled(void)
{
    return env_uint("PS5WL_GPU_VIRGL", 0) == 1;
}

/* The floor of the core's page-table reserve, in MiB: PS5_PTRES_FLOOR_BYTES in core/target/ps5/ps5_ptpool.h (keep in step). */
#define PS5WL_PT_RESERVE_FLOOR_MIB 96u

/* Single source of truth for both BOOT's guest memory and the pre-BOOT
 * RAMMAP self-test/range guard. A native-app override may make the guest
 * smaller than the donated extent; exposing the remainder would be unsafe. */
static int guest_ram_bytes(unsigned donated_mib, uint64_t *ram_bytes)
{
    if (!ram_bytes) return -EINVAL;
    unsigned reserve_mib =
#if defined(PS5WL_BOOT_RESERVE_MIB)
        PS5WL_BOOT_RESERVE_MIB;
#else
        0;
#endif
    if (config.has_slack)
        reserve_mib = config.slack_mib;
    else if (reserve_mib && donated_mib) {
        /* The build's reserve (192 MiB, sized for a 12 GiB guest) is a ceiling: the core's page-table reserve is max(96 MiB, 1/64 of the guest RAM)
         * (core/target/ps5/ps5_ptpool.c ps5_ptres_want, PS5_PTRES_FLOOR_BYTES: a user decision, 32 GiB of 4 KiB mappings whatever the RAM), so a 4-5 GiB donation
         * kept 96 MiB of direct memory outside the guest that nothing used.  1/64 of the whole donation is more than 1/64 of the RAM that is left, so BOOT's
         * "mandatory reserve" test always passes. */
        unsigned need_mib = (donated_mib + 63) / 64;
        if (need_mib < PS5WL_PT_RESERVE_FLOOR_MIB) need_mib = PS5WL_PT_RESERVE_FLOOR_MIB;
        if (need_mib < reserve_mib) reserve_mib = need_mib;
    }
    if (donated_mib != 0 && (reserve_mib >= donated_mib || donated_mib - reserve_mib <= 16))
        return -ENOMEM;
    unsigned ram_mib = env_uint("PS5WL_LKL_RAM_MIB",
                               config.has_ram ? config.ram_mib :
                               donated_mib ? donated_mib - reserve_mib : PS5WL_BOOT_DEFAULT_RAM_MIB);
    if (ram_mib < 16 || (donated_mib != 0 && ram_mib > donated_mib - reserve_mib))
        return -EINVAL;
    *ram_bytes = (uint64_t)ram_mib << 20;
    return 0;
}

int ps5wl_session_guest_ram_bytes(unsigned donated_mib, uint64_t *ram_bytes)
{
    int e = load_session_config();
    return e ? e : guest_ram_bytes(donated_mib, ram_bytes);
}

/* Guest disk images are opened O_DIRECT.  Sony's kernel honours it (kernel_1060.bin: vn_read/vn_write map f_flag O_DIRECT 0x10000 to IO_DIRECT 0x100 in the ioflag; BFS passes the ioflag to
 * its buffer queue, which marks a buffer B_NOCACHE|B_RELBUF after a read copy, so clean pages of what the guest read are not kept).  Writes ignore the flag and stay in the buffer cache
 * (the core bounds those, dev_blk_file.c file_trim_dirty).  BFS has no alignment or size rule on this path: it hands the in-block offset and length of the request to the same buffer queue
 * (a request is cut at 64 KiB block boundaries, the first block from the request's own offset), so sub-block reads need no rounding.  Every
 * read still gets a transient 64 KiB buffer (getblk -> allocbuf -> vm_page_grab), so a host that is out of pages can still make a read wait; what O_DIRECT removes is the cache the
 * guest's own page cache duplicates, which grew by every byte the guest read (BL4 load: 2.2 GB in 217 s).  If the open is refused the file is opened buffered and the line says so;
 * `io.direct=0` (session config) or PS5WL_DISK_DIRECT=0 turns it off. */
static unsigned disk_direct = 1;

static int open_disk(const char *path, int access)
{
    if (disk_direct) {
        int fd = open(path, access | O_DIRECT);

        if (fd >= 0)
            return fd;
        if (errno == EINVAL || errno == EOPNOTSUPP)          /* any other failure (ENOENT ...) is reported by the plain open below */
            ps5wl_boot_disk_log("O_DIRECT open refused path=%s errno=%d; buffered", path, errno);
    }
    return open(path, access);
}

/* zswap is OFF by default (user ruling: it compresses into a RAM pool that the guest's own page cache and the GPU also want, and a squeezed guest thrashed with the pool at its cap).  A guest with
 * a swap disk gets an explicit `zswap.enabled=0` on the BOOT command line; `swap.zswap=1` in the session config (the manager's per-install "zswap" setting) or PS5WL_ZSWAP=1 turns it on
 * (config/lkl-systemd.config: CONFIG_ZSWAP, zstd, zsmalloc, default pool cap 20 % of RAM).  A `zswap.` setting of the operator's own in cmdline.extra wins over both: nothing is added then.  A kernel
 * without CONFIG_ZSWAP ignores the argument. */
static int swap_zswap_wanted(void)
{
    if (config.cmdline_extra && strstr(config.cmdline_extra, "zswap."))
        return 0;
    for (unsigned i = 0; i < LKL_BOOT_MAX_DISKS; i++)
        if (config.disk[i].flags & LKL_BOOT_F_DISK_SWAP)
            return 1;
    return 0;
}

static int zswap_enabled(void)
{
    return env_uint("PS5WL_ZSWAP", config.has_zswap ? config.zswap : 0) != 0;
}

/* Swap-in read-ahead window: `vm.page-cluster` is the log2 of the pages one swap-in fault reads around the target (stock 3 = 8 pages, 32 KiB).  The kernel adapts the window to the hit rate, so a
 * larger ceiling costs nothing for random faults and lets sequential ones read 128 KiB at a time: in the LKL VM with a 0.5-1.5 ms host read (docs/PS5_SWAP_LATENCY.md) sequential swap-in went
 * 6.1 k -> 17.2 k pages/s at one thread (2.8x), runs of 16 pages 5.1 k -> 9.9 k, random faults unchanged (0.87 k).  5 is the ceiling of the virtual-address read-ahead (SWAP_RA_ORDER_CEILING).  A swap
 * disk gets `sysctl.vm.page-cluster=5` on the BOOT command line; PS5WL_PAGE_CLUSTER=N overrides it (3 = the stock kernel's) and a `page-cluster` setting in cmdline.extra wins over both. */
static int swap_cluster_wanted(void)
{
    if (config.cmdline_extra && strstr(config.cmdline_extra, "page-cluster"))
        return 0;
    for (unsigned i = 0; i < LKL_BOOT_MAX_DISKS; i++)
        if (config.disk[i].flags & LKL_BOOT_F_DISK_SWAP)
            return 1;
    return 0;
}

static unsigned swap_page_cluster(void)
{
    unsigned v = (unsigned)env_uint("PS5WL_PAGE_CLUSTER", 5);

    return v > 8 ? 8 : v;
}

/* Disk read-ahead: the window of every virtio-blk disk (the overlay's `virtio_blk.read_ahead_kb`, 32 KiB until now: it was tuned on a VM whose disk answers in microseconds).  The console's host read takes
 * 0.5-0.8 ms for anything up to 256 KiB (the BL4 / HL2 `blk.rd<=256k` histograms: 0.69-0.80 ms, 0.59-0.74 ms for <= 16 KiB, 1.4-1.6 ms above 256 KiB) whatever its size, so a sequential read()
 * is latency-bound: with the host read modelled at that cost (docs/PS5_LOAD_ATTRIBUTION.md) a buffered sequential read ran 91 / 137 / 241 / 393 MB/s at 32 / 64 / 128 / 256 KiB.  128 KiB is
 * the kernel's own default and keeps the read-around of a random mapped file small (the kernel stops reading around a file after 100 net misses).  A swap-disk guest gets
 * `virtio_blk.read_ahead_kb=128`; PS5WL_READ_AHEAD_KB=N overrides it (32 = the old value) and a `read_ahead_kb` in cmdline.extra wins over both. */
static int read_ahead_wanted(void)
{
    if (config.cmdline_extra && strstr(config.cmdline_extra, "read_ahead_kb"))
        return 0;
    for (unsigned i = 0; i < LKL_BOOT_MAX_DISKS; i++)
        if (config.disk[i].flags & LKL_BOOT_F_DISK_SWAP)
            return 1;
    return 0;
}

static unsigned read_ahead_kb(void)
{
    unsigned v = (unsigned)env_uint("PS5WL_READ_AHEAD_KB", 128);

    return v > 4096 ? 4096 : v;
}

static int open_image(struct lkl_boot_disk *d, const char *img, unsigned flags, int root)
{
    char underlying[256];
#ifdef PS5WL_BOOT_RECIPE_TEST
    /* Host fixture puts both mount views in its project-local TMPDIR. */
    const char *data_prefix = env_str("PS5WL_TEST_DATA_PREFIX", "/data/");
    const char *underlying_prefix = env_str("PS5WL_TEST_UNDERLYING_PREFIX", "/user/data/");
#else
    const char *data_prefix = "/data/";
    const char *underlying_prefix = "/user/data/";
#endif
    int direct_used = 0;
    struct stat st;
    int disk = open_disk(img, flags & LKL_BOOT_F_DISK_RO ? O_RDONLY : O_RDWR);
    if (disk < 0 && !(flags & (LKL_BOOT_F_DISK_RO | LKL_BOOT_F_DISK_SWAP |
                              LKL_BOOT_F_DISK_GROW | LKL_BOOT_F_DISK_STRIPED))) {
        disk = open_disk(img, O_RDONLY);
        flags |= LKL_BOOT_F_DISK_RO;
    }
    if (disk < 0)
        return -errno;
    if (fstat(disk, &st) != 0) {
        int e = -errno;
        close(disk);
        return e;
    }
    if (st.st_size <= 0 || (st.st_size & 511) != 0) {
        close(disk);
        return -EINVAL;
    }
    if (root && env_uint("PS5WL_LKL_TRY_UNDERLYING", 0) == 1) {
        if (strncmp(img, data_prefix, strlen(data_prefix)) != 0) {
            ps5wl_boot_disk_log("underlying skipped: image is not under /data: %s", img);
        } else {
            int n = snprintf(underlying, sizeof(underlying), "%s%s",
                underlying_prefix, img + strlen(data_prefix));
            if (n < 0 || (size_t)n >= sizeof(underlying)) {
                ps5wl_boot_disk_log("underlying skipped: candidate path too long");
            } else {
                int mode = fcntl(disk, F_GETFL);
                int other = mode < 0 ? -1 : open(underlying, O_RDONLY);
                if (other < 0) {
                    ps5wl_boot_disk_log("underlying read-only open failed path=%s errno=%d; using %s",
                        underlying, errno, img);
                } else {
                    struct stat other_stat;
                    int accepted = 0;
                    if (fstat(other, &other_stat) != 0) {
                        ps5wl_boot_disk_log("underlying fstat failed path=%s errno=%d; using %s",
                            underlying, errno, img);
                    } else {
                        accepted = same_image_identity(disk, other, &st, &other_stat);
                    }
                    if (accepted && (mode & O_ACCMODE) == O_RDWR) {
                        int rw = open(underlying, O_RDWR);
                        if (rw < 0) {
                            ps5wl_boot_disk_log("underlying read-write open failed path=%s errno=%d; using %s",
                                underlying, errno, img);
                            accepted = 0;
                        } else if (!same_reopened_identity(rw, &other_stat)) {
                            ps5wl_boot_disk_log("underlying changed before read-write open; using %s", img);
                            close(rw);
                            accepted = 0;
                        } else {
                            close(other);
                            other = rw;
                        }
                    }
                    if (accepted) {
                        close(disk);
                        disk = other;
                        st = other_stat;
                        img = underlying;
                        direct_used = 1;
                    } else {
                        close(other);
                    }
                }
            }
        }
    }
    ps5wl_boot_disk_log("selected path=%s underlying=%d dev=%llu ino=%llu",
        img, direct_used, (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    log_disk_metadata(img, disk, &st);
    *d = (struct lkl_boot_disk){ .fd = disk, .size = (lkl_u64)st.st_size, .flags = flags };
    return 0;
}

/* Both UP and SMP implement lease v3, but only the latter includes counter
 * records. The request works before BOOT and needs only the response length. */
static int boot_core_smp(void)
{
    lkl_u32 hdr[2];
    struct lkl_ctl_snapshot_args a = {
        .size = sizeof(a), .kind = LKL_SNAP_LEASE, .buf = hdr,
        .buf_len = sizeof(hdr), .reserved = { LKL_SNAPF_LEASE_CPUS, 0 },
    };
    int e = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a);

    if (e == -ENOTSUP || e == -EINVAL)         /* old UP core without v3 */
        return 0;
    if (e)
        return e;
    return hdr[1] == LKL_SNAP_LEASE_VERSION &&
           a.out_len > __builtin_offsetof(struct lkl_snap_lease, cpu_acct);
}
/* Preserve the launcher-provided allow-list verbatim for frontend sources,
 * but forward only core names into the kernel BOOT command line.  `gasp` is
 * both: the frontend's UDP channel and the core's heartbeat/vitals/crash
 * thread, which then runs even with no pf window layer on. */
static int core_pf_arg(char *out, size_t capacity, const char *enabled)
{
    static const char *const names[] = {"core_rec", "core_prof", "core_coord", "core_hostwait", "gasp"};
    static const char *const allowed[] = {
        "core_rec", "core_prof", "core_coord", "core_hostwait", "comp",
        "gpud", "radv", "venus", "hcpu", "gasp",
    };
    size_t used = 0;

    if (!enabled)
        return 0;
    for (const char *p = enabled; *p;) {
        const char *end = strchr(p, ',');
        int known = 0;

        if (!end)
            end = p + strlen(p);
        if (end == p || (*end && !end[1]))
            return -EINVAL;
        for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i)
            if ((size_t)(end - p) == strlen(allowed[i]) &&
                !memcmp(p, allowed[i], (size_t)(end - p)))
                known = 1;
        if (!known)
            return -EINVAL;
        p = *end ? end + 1 : end;
    }
    if (capacity < 4)
        return -E2BIG;
    memcpy(out, " pf=", 4);
    used = 4;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *p = enabled;
        size_t len = strlen(names[i]);
        while (*p) {
            const char *end = strchr(p, ',');
            if (!end)
                end = p + strlen(p);
            if ((size_t)(end - p) == len && !memcmp(p, names[i], len)) {
                if (used + len + 2 > capacity)
                    return -E2BIG;
                if (used != 4)
                    out[used++] = ',';
                memcpy(out + used, names[i], len);
                used += len;
                break;
            }
            p = *end ? end + 1 : end;
        }
    }
    out[used] = 0;
    return (int)used;
}

/* Runtime detailed-trace target list (guest task comm names), forwarded to the
 * Linux kernel command line as pf_targets=. Unset keeps the kernel default. */
static int core_pf_targets_arg(char *out, size_t capacity, const char *targets)
{
    static const char key[] = " pf_targets=";
    size_t len;

    if (!targets)
        return 0;
    len = strlen(targets);
    if (len > 255)
        return -E2BIG;
    for (size_t i = 0; i < len; i++) {
        char c = targets[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == ','))
            return -EINVAL;
    }
    if (capacity < sizeof(key) + len)
        return -E2BIG;
    memcpy(out, key, sizeof(key) - 1);
    memcpy(out + sizeof(key) - 1, targets, len + 1);
    return (int)(sizeof(key) - 1 + len);
}


int ps5wl_session_boot_core(unsigned donated_mib)
{
    const char *gpu_name, *snd_name, *wl_name;
    const char *cpus = getenv("PS5WL_CPUS");
    uint64_t ram_bytes;
    int gpu_dir = -1, snd_dir = -1, wl_dir = -1, e;
    unsigned opened = 0;
    int all_cpus = cpus && !strcmp(cpus, "all");

    if (cpus && !all_cpus && strcmp(cpus, "game"))
        return -EINVAL;

    if ((e = load_session_config()) != 0 || (e = guest_ram_bytes(donated_mib, &ram_bytes)) != 0)
        return e;
    disk_direct = env_uint("PS5WL_DISK_DIRECT", config.has_io_direct ? config.io_direct : 1) != 0;
    int smp = boot_core_smp();
    if (smp < 0)
        return smp;

    const char *legacy_dir = env_str("PS5WL_SOCK_DIR", NULL);
    const char *sock_base = env_str("PS5WL_RUNTIME_DIR",
        config.sock_dir && *config.sock_dir ? config.sock_dir : "/system_tmp");
    const char *gpu_base = env_str("PS5WL_GPU_DIR", legacy_dir ? legacy_dir : sock_base);
    const char *snd_base = env_str("PS5WL_SND_DIR", legacy_dir);
    const char *wl_base = env_str("PS5WL_WL_DIR", legacy_dir ? legacy_dir : sock_base);
    gpu_name = env_str("PS5WL_GPU_NAME", legacy_dir ? RECIPE_LEGACY_VTEST_NAME : RECIPE_VTEST_NAME);
    snd_name = env_str("PS5WL_SND_NAME", legacy_dir ? RECIPE_LEGACY_PULSE_NAME : RECIPE_PULSE_NAME);
    wl_name = env_str("PS5WL_WL_NAME", RECIPE_WAYLAND_NAME);

    memset(&boot_args, 0, sizeof(boot_args));
    boot_args.size = sizeof(boot_args);
    boot_args.cmdline = base_cmdline;
    {
        size_t n = strlen(base_cmdline);
        int added;

        memcpy(cmdline_buf, base_cmdline, n + 1);
        if (config.cmdline_extra && *config.cmdline_extra) {
            size_t extra = strlen(config.cmdline_extra);
            if (n + extra + 2 > sizeof(cmdline_buf))
                return -E2BIG;
            cmdline_buf[n++] = ' ';
            memcpy(cmdline_buf + n, config.cmdline_extra, extra + 1);
            n += extra;
        }
        if (swap_zswap_wanted()) {
            const char *zswap = zswap_enabled() ? " zswap.enabled=1" : " zswap.enabled=0";
            const size_t zlen = strlen(zswap);

            if (n + zlen + 1 > sizeof(cmdline_buf))
                return -E2BIG;
            memcpy(cmdline_buf + n, zswap, zlen + 1);
            n += zlen;
        }
        if (swap_cluster_wanted()) {
            char arg[48];
            int alen = snprintf(arg, sizeof(arg), " sysctl.vm.page-cluster=%u", swap_page_cluster());

            if (alen < 0 || n + (size_t)alen + 1 > sizeof(cmdline_buf))
                return -E2BIG;
            memcpy(cmdline_buf + n, arg, (size_t)alen + 1);
            n += (size_t)alen;
        }
        if (read_ahead_wanted()) {
            char arg[48];
            int alen = snprintf(arg, sizeof(arg), " virtio_blk.read_ahead_kb=%u", read_ahead_kb());

            if (alen < 0 || n + (size_t)alen + 1 > sizeof(cmdline_buf))
                return -E2BIG;
            memcpy(cmdline_buf + n, arg, (size_t)alen + 1);
            n += (size_t)alen;
        }
        added = core_pf_arg(cmdline_buf + n, sizeof(cmdline_buf) - n,
                            getenv("INNEROS_PF"));
        if (added < 0)
            return added;
        n += (size_t)added;
        {
            int targets = core_pf_targets_arg(cmdline_buf + n, sizeof(cmdline_buf) - n,
                                              getenv("INNEROS_PF_TARGETS"));
            if (targets < 0)
                return targets;
            added += targets;
            n += (size_t)targets;
        }
        n -= (size_t)added;
        if (added || n != strlen(base_cmdline))
            boot_args.cmdline = cmdline_buf;
    }
    {
        unsigned long long files = 0;

        for (unsigned i = 0; i < LKL_BOOT_MAX_DISKS; i++)
            if (config.disk[i].flags & LKL_BOOT_F_DISK_STRIPED)
                files += config.disk[i].part_count;
        if (files > LKL_BOOT_STRIPE_MAX_FILES) {
            ps5wl_boot_disk_log("BOOT REFUSED: %llu striped part files, the limit is %u (Sony's BFS keeps map caches for 128 files; more stalls every host write)",
                files, (unsigned)LKL_BOOT_STRIPE_MAX_FILES);
            return -E2BIG;
        }
    }
    boot_args.ndisks = config.ndisks ? config.ndisks : 1;
    boot_args.root_disk = config.root_disk;
    for (unsigned i = 0; i < boot_args.ndisks; i++) {
        const char *img = config.disk[i].path;
        if (config.disk[i].flags & LKL_BOOT_F_DISK_STRIPED) {
            struct lkl_boot_disk *d = &boot_args.disks[i];

            d->flags = config.disk[i].flags;
            d->stripe_sets = config.disk[i].sets;
            d->stripe_set_count = config.disk[i].set_count;
            for (unsigned s = 0, base = 0; s < config.disk[i].set_count; s++) {
                const struct lkl_boot_stripe_set *set = &config.disk[i].sets[s];
                const lkl_u64 stripes = set->size / set->stripe_bytes;
                const lkl_u64 per_file = stripes / set->part_count;
                const unsigned extra = stripes % set->part_count;

                for (unsigned p = 0; p < set->part_count; p++) {
                    struct lkl_boot_disk part;
                    const lkl_u64 expected = (per_file + (p < extra)) * set->stripe_bytes;

                    e = open_image(&part, config.disk[i].parts[base + p],
                                   d->flags, 0);
                    if (e)
                        goto out;
                    if (part.size != expected) {
                        close(part.fd);
                        e = -EINVAL;
                        goto out;
                    }
                    config.disk[i].fds[base + p] = part.fd;
                }
                base += set->part_count;
                d->size += set->size;
            }
            d->fd = config.disk[i].fds[0];
        } else {
            if (i == boot_args.root_disk)
                img = env_str("PS5WL_LKL_ROOT_IMG", img ? img : "/data/lkl/root.img");
            e = open_image(&boot_args.disks[i], img, config.disk[i].flags,
                           i == boot_args.root_disk);
            if (e)
                goto out;
        }
        opened++;
    }
    if ((gpu_dir = open_dir(gpu_base, "")) < 0 ||
        (snd_dir = snd_base ? open_dir(snd_base, "") : open_dir(sock_base, "pulse")) < 0 ||
        (wl_dir = open_dir(wl_base, "")) < 0) {
        e = gpu_dir < 0 ? gpu_dir : snd_dir < 0 ? snd_dir : wl_dir;
        goto out;
    }
    boot_args.flags = LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS | LKL_BOOT_F_PAD_INPUT |
        LKL_BOOT_F_FASTCALL;
    if (!smp)
        boot_args.flags |= LKL_BOOT_F_FASTIDENT | LKL_BOOT_F_FASTFUTEX;
    if (all_cpus)
        boot_args.flags |= LKL_BOOT_F_PS5_CPUS_ALL;
    boot_args.lease_watchdog_ms = config.lease_watchdog_ms;
    boot_args.ram_bytes = ram_bytes;
    /* The 1 GiB virtio SHM region can fragment under sustained GL/Vulkan
     * buffer churn. This 4 GiB guest-visible range is not a PCI BAR: drm_mm
     * reserves VA only. It raises the core's SHM window ceiling to 4 GiB,
     * but imports wire bytes only on MAP_BLOB, under its PT/window guards;
     * direct-pool slots do not consume SHM wired-byte budget. */
    boot_args.gpu_region_mib = config.gpu_mib;
    ps5wl_boot_disk_log("guest GPU host-visible SHM region=%u MiB (sparse mapping)",
                        boot_args.gpu_region_mib);
    /* Match FreeBSD --no-oracle's single virtio GPU/sound card. VT_CONSOLE=y
     * mirrors boot printk on VT1; the LAST console keeps /dev/console on LKL.
     * m3bh's PS5 host-socket NIC gives the stock guest a NAT route and DHCP;
     * keep networkd-wait-online enabled so its dependency reflects that NIC. */
    boot_args.netdev = 1;
    boot_args.netdev_ipv4[0] = 10;
    boot_args.netdev_ipv4[1] = 0;
    boot_args.netdev_ipv4[2] = 2;
    boot_args.netdev_ipv4[3] = 15;
    boot_args.init_path = "/sbin/init";
    boot_args.root_fstype = config.fstype;
    boot_args.root_part = env_uint("PS5WL_LKL_PART", config.root_part);
    boot_args.newroot = config.newroot;
    boot_args.nxmounts = config.nxmounts;
    if (config.nxmounts) boot_args.xmounts = config.xmount;
    const char *opts = env_str("PS5WL_LKL_ROOT_OPTS", config.opts);
    if (opts != NULL && *opts != 0) {
        if (strlen(opts) >= sizeof(root_opts_buf)) {
            e = -ENAMETOOLONG;
            goto out;
        }
        strcpy(root_opts_buf, opts);
        boot_args.root_opts = root_opts_buf;
    }
    /* virtio-gpu (Venus over the vtest server) with the KMS scanout of the PS5 screen; the scanout brings the virtio-input keyboard and tablet */
    boot_args.gpu_dirfd = gpu_dir;
    if ((e = copy_name(boot_args.gpu_name, sizeof(boot_args.gpu_name), gpu_name)) != 0)
        goto out;
    /* Native app selection only: stock Linux sees a real virgl renderer when
     * gpud has initialized Zink over PS5 RADV. Venus remains available. */
    if (ps5wl_session_virgl_enabled())
        boot_args.gpu_flags |= LKL_BOOT_GPU_F_VIRGL;
    boot_args.gpu_scanout_w = env_uint("PS5WL_SCANOUT_W", 1920);
    boot_args.gpu_scanout_h = env_uint("PS5WL_SCANOUT_H", 1080);
    boot_args.gpu_scanout_hz = 60;
    boot_args.gpu_wl_dirfd = wl_dir;
    if ((e = copy_name(boot_args.gpu_wl_name, sizeof(boot_args.gpu_wl_name), wl_name)) != 0)
        goto out;
    /* virtio-snd over PulseAudio's native socket */
    boot_args.snd_dirfd = snd_dir;
    if ((e = copy_name(boot_args.snd_name, sizeof(boot_args.snd_name), snd_name)) != 0)
        goto out;
    e = ps5wl_core_ctl(LKL_CTL_BOOT, &boot_args);
    if (e != 0)
        goto out;

    /* the guest's Wayland clients reach ps5wl through the bridge (the scanout window above is the core's own client of the same socket) */
    memset(&bridge_args, 0, sizeof(bridge_args));
    bridge_args.size = sizeof(bridge_args);
    bridge_args.action = LKL_BRIDGE_A_ADD;
    bridge_args.kind = LKL_BRIDGE_KIND_STREAM_ABI;
    bridge_args.dirfd = wl_dir;
    bridge_args.mode = 0666;
    bridge_args.max_conn = 16;
    if ((e = copy_name(bridge_args.host_name, sizeof(bridge_args.host_name), wl_name)) != 0 ||
        (e = copy_name(bridge_args.guest_path, sizeof(bridge_args.guest_path), RECIPE_WAYLAND_GUEST)) != 0)
        goto out;
    e = ps5wl_core_ctl(LKL_CTL_BRIDGE, &bridge_args);
out:
    /* BOOT / ADD finstall'ed their own references: the app's descriptors are closed either way */
    if (gpu_dir >= 0) close(gpu_dir);
    if (snd_dir >= 0) close(snd_dir);
    if (wl_dir >= 0) close(wl_dir);
    for (unsigned i = 0; i < boot_args.ndisks; i++)
        for (unsigned p = 0; p < config.disk[i].part_count; p++)
            if (config.disk[i].fds[p] >= 0)
                close(config.disk[i].fds[p]);
    while (opened) {
        --opened;
        if (!(config.disk[opened].flags & LKL_BOOT_F_DISK_STRIPED))
            close(boot_args.disks[opened].fd);
    }
    return e;
}
