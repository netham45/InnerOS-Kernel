/*
 * ps5wl_boot_core.c - the in-app BOOT recipe (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2 session sequence step 4, linked into ps5wl with -Dsession_boot_c=<this file>).
 *
 * Runs in the FOREGROUND APP after ml_attach (stage 5 CONTROL | ATTACH | BIND) on a core that the plain payload INIT'd and PREPAREd (`core:2:prepare`): the kproc "lkl" already exists, so BOOT only
 * adopts the host layer and creates kthreads inside it; every Linux process is forked later by the kproc's spawn kthread, never by the app (user rule 2026-11-20).  Nothing here forks, execs or
 * creates a thread.
 *
 *   1. open the root disk image (a GPT/ext4 distribution image), read its size, filesystem and open flags without changing it;
 *   2. open the app's socket directories: the vtest (Venus) server's, PulseAudio's, ps5wl's own Wayland socket's;
 *   3. LKL_CTL_BOOT with MOUNT_ROOT | EARLY_MOUNTS | PAD_INPUT | FASTIDENT | FASTCALL | FASTFUTEX, virtio-gpu over the vtest server
 *      with optional GPU_VIRGL in gpu_flags (not the global BOOT flags), and a KMS scanout of the PS5 screen
 *      (so the virtio-input keyboard/tablet exist: Quit's KEY_POWER needs the keyboard),
 *      virtio-snd over PulseAudio, the scanout shown as a fullscreen window of ps5wl's Wayland socket (gpu_wl_*), the
 *      host-socket NIC, RAM from the accepted donation (or native-app default);
 *   4. LKL_CTL_BRIDGE ADD of ps5wl's Wayland socket into the guest (/run/lkl-bridge/wayland-0): bridges are added AFTER BOOT returns (the guest FS exists then), exactly like the
 *      desktop scripts (scripts/core-desktop.py).
 *
 * Configuration: the native app's environment and ACTUAL accepted donation, not guest-Linux settings. PS5WL_LKL_ROOT_IMG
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
 * PS5WL_SSH_FORWARD=1 (native-app only) explicitly forwards PS5 TCP 2222 to
 * the guest's stock sshd TCP 22; the LAN listener is off by default.
 * Returns 0 or -errno (the BOOT/BRIDGE errno, -ENOENT for a missing image/socket directory).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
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

/* Single source of truth for both BOOT's guest memory and the pre-BOOT
 * RAMMAP self-test/range guard. A native-app override may make the guest
 * smaller than the donated extent; exposing the remainder would be unsafe. */
int ps5wl_session_guest_ram_bytes(unsigned donated_mib, uint64_t *ram_bytes)
{
    if (!ram_bytes) return -EINVAL;
    const unsigned reserve_mib =
#if defined(PS5WL_BOOT_RESERVE_MIB)
        PS5WL_BOOT_RESERVE_MIB;
#else
        0;
#endif
    if (donated_mib != 0 && donated_mib <= reserve_mib + 16)
        return -ENOMEM;
    unsigned ram_mib = env_uint("PS5WL_LKL_RAM_MIB",
                               donated_mib ? donated_mib - reserve_mib :
                               PS5WL_BOOT_DEFAULT_RAM_MIB);
    if (ram_mib < 16 || (donated_mib != 0 && ram_mib > donated_mib - reserve_mib))
        return -EINVAL;
    *ram_bytes = (uint64_t)ram_mib << 20;
    return 0;
}

int ps5wl_session_boot_core(unsigned donated_mib)
{
    const char *img = env_str("PS5WL_LKL_ROOT_IMG", "/data/lkl/root.img");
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
    const char *legacy_dir = getenv("PS5WL_SOCK_DIR");
    const char *gpu_base, *snd_base, *wl_base;
    const char *gpu_name, *snd_name, *wl_name;
    const char *opts = getenv("PS5WL_LKL_ROOT_OPTS");
    uint64_t guest_ram_bytes = 0;
    unsigned ram_mib;
    int disk = -1, gpu_dir = -1, snd_dir = -1, wl_dir = -1, e;
    struct stat st;
    /* A direct-memory donor can retain fewer aligned GiB than its compiled
     * upper bound; use what RAM_DONATE actually accepted, not the target.
     * Never let the native-app override consume the hosted PT reserve. */
    e = ps5wl_session_guest_ram_bytes(donated_mib, &guest_ram_bytes);
    if (e) return e;
    ram_mib = (unsigned)(guest_ram_bytes >> 20);

    if (legacy_dir != NULL && *legacy_dir == 0)
        legacy_dir = NULL;
    gpu_base = env_str("PS5WL_GPU_DIR", legacy_dir ? legacy_dir : "/system_tmp");
    snd_base = env_str("PS5WL_SND_DIR", legacy_dir ? legacy_dir : "/system_tmp/pulse");
    wl_base = env_str("PS5WL_WL_DIR", legacy_dir ? legacy_dir : "/system_tmp");
    gpu_name = env_str("PS5WL_GPU_NAME", legacy_dir ? RECIPE_LEGACY_VTEST_NAME : RECIPE_VTEST_NAME);
    snd_name = env_str("PS5WL_SND_NAME", legacy_dir ? RECIPE_LEGACY_PULSE_NAME : RECIPE_PULSE_NAME);
    wl_name = env_str("PS5WL_WL_NAME", RECIPE_WAYLAND_NAME);

    memset(&boot_args, 0, sizeof(boot_args));
    boot_args.size = sizeof(boot_args);
    disk = open(img, O_RDWR);
    if (disk < 0)
        disk = open(img, O_RDONLY);
    if (disk < 0)
        return -errno;
    if (fstat(disk, &st) != 0) {
        e = -errno;
        goto out;
    }
    if (st.st_size <= 0 || (st.st_size & 511) != 0) {
        e = -EINVAL;
        goto out;
    }
    if (env_uint("PS5WL_LKL_TRY_UNDERLYING", 0) == 1) {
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
    if ((gpu_dir = open_dir(gpu_base, "")) < 0 ||
        (snd_dir = open_dir(snd_base, "")) < 0 ||
        (wl_dir = open_dir(wl_base, "")) < 0) {
        e = gpu_dir < 0 ? gpu_dir : snd_dir < 0 ? snd_dir : wl_dir;
        goto out;
    }
    boot_args.flags = LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS | LKL_BOOT_F_PAD_INPUT |
        LKL_BOOT_F_FASTIDENT | LKL_BOOT_F_FASTCALL | LKL_BOOT_F_FASTFUTEX;
    boot_args.ram_bytes = (lkl_u64)ram_mib << 20;
    /* The 1 GiB virtio SHM region can fragment under sustained GL/Vulkan
     * buffer churn. This 4 GiB guest-visible range is not a PCI BAR: drm_mm
     * reserves VA only. It raises the core's SHM window ceiling to 4 GiB,
     * but imports wire bytes only on MAP_BLOB, under its PT/window guards;
     * direct-pool slots do not consume SHM wired-byte budget. */
    boot_args.gpu_region_mib = 4096;
    ps5wl_boot_disk_log("guest GPU host-visible SHM region=%u MiB (sparse mapping)",
                        boot_args.gpu_region_mib);
    /* Match FreeBSD --no-oracle's single virtio GPU/sound card. VT_CONSOLE=y
     * mirrors boot printk on VT1; the LAST console keeps /dev/console on LKL.
     * m3bh's PS5 host-socket NIC gives the stock guest a NAT route and DHCP;
     * keep networkd-wait-online enabled so its dependency reflects that NIC. */
    boot_args.cmdline = "loglevel=7 printk.devkmsg=on vkms.disable=1 snd_aloop.enable=0 console=tty0 console=ttyLKL0";
    boot_args.netdev = 1;
    boot_args.netdev_ipv4[0] = 10;
    boot_args.netdev_ipv4[1] = 0;
    boot_args.netdev_ipv4[2] = 2;
    boot_args.netdev_ipv4[3] = 15;
    /* The host listener is visible to the LAN: expose the guest's unchanged
     * sshd only when this native app run explicitly opts in. */
    if (strcmp(env_str("PS5WL_SSH_FORWARD", "0"), "1") == 0) {
        boot_args.nfwd = 1;
        boot_args.fwd[0] = (struct lkl_boot_fwd){
            .proto = 6, .host_port = 2222, .guest_port = 22,
        };
    }
    ps5wl_boot_disk_log("guest SSH TCP2222 forward=%s",
        boot_args.nfwd ? "enabled by native opt-in" : "disabled (default)");
    boot_args.init_path = "/sbin/init";
    boot_args.ndisks = 1;
    boot_args.disks[0].fd = disk;
    boot_args.disks[0].size = (lkl_u64)st.st_size;
    boot_args.root_disk = 0;
    boot_args.root_part = env_uint("PS5WL_LKL_PART", 0);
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
    if (disk >= 0) close(disk);
    return e;
}
