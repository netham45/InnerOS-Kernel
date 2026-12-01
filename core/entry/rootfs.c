/*
 * rootfs.c - BOOT's root filesystem step.
 *
 * LKL does not mount a "real" root: arch/lkl/kernel/setup.c fs_setup() leaves the ramfs the kernel booted with.  This
 * is the job a boot loader does, performed with Linux syscalls (asm-generic numbers, as K1's test ops) on the guarded
 * BOOT stack, after lkl_start_kernel and BEFORE PID 1 and the launcher exist, so both inherit the result through
 * normal Linux fork semantics (copy_fs_struct):
 *
 *   1. mount sysfs at /sysfs (device numbers of the virtio-blk disks come from sysfs);
 *   2. for every disk used: mknod /dev/vdX, in the ramfs;
 *   3. mount the root disk at /root;
 *   4. mount each extra filesystem at /root<path> (the directory must already exist: the root may be read-only);
 *   4a. for OSTree select the default BLS entry and resolve its bootlink to the real deployment before the xmounts;
 *   4b. each source-string mount (LKL_BOOT_XMOUNT: bind, overlay, erofs from a file ...), in order, at its ABSOLUTE path (B14: the root assembly an
 *       initramfs does for ostree / SteamOS);
 *   5. chdir to the new root ("/root", or lkl_ctl_boot_args.newroot, symlinks followed); move that mount onto /; chroot .; chdir /.
 *   6. for OSTree publish /run/ostree-booted with the backing deployment directory's device and inode.
 *
 * The device nodes stay in the old ramfs (the new root may be read-only).  Moving the root mount, rather than only
 * chrooting into /root, makes paths from an old mount namespace resolve without that bootstrap prefix after unshare.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include <stddef.h>
#include "lkl_rootfs.h"

extern long lkl_syscall(long no, long *params);

#define NR_mknodat   33
#define NR_mkdirat   34
#define NR_ioctl     29
#define NR_mount     40
#define NR_openat    56
#define NR_close     57
#define NR_read      63
#define NR_pread64   67
#define NR_pwrite64  68
#define NR_fsync     82
#define NR_swapon    224
#define NR_chdir     49
#define NR_chroot    51
#define AT_FDCWD_    (-100L)
#define NR_getdents64 61
#define NR_write 64
#define NR_readlinkat 78
#define NR_newfstatat 79
#define NR_symlinkat 36
#define O_RDONLY_ 0
#define O_CREAT_ 0100
#define O_TRUNC_ 01000
#define O_DIRECTORY_ 0200000
#define AT_STATX_SYNC_AS_STAT_ 0
#define MS_RDONLY_   1L
#define MS_MOVE_     8192L
#define MS_BIND_     4096L
#define MS_REC_      16384L
#define MS_PRIVATE_  (1L << 18)
#define MS_REMOUNT_  32L
#define S_IFBLK_     0060000L
#define O_RDWR_      2L
#define BLKGETSIZE64_       0x80081272UL  /* _IOR(0x12, 114, size_t) */
#define EXT4_IOC_RESIZE_FS_ 0x40086610UL  /* _IOW('f', 16, __u64) */

static long sys(long no, long a, long b, long c, long d, long e, long f)
{
    long p[6] = { a, b, c, d, e, f };

    return lkl_syscall(no, p);
}

static char zero_page[4096];

static long mkdir_(const char *p)
{
    long r = sys(NR_mkdirat, AT_FDCWD_, (long)p, 0700, 0, 0, 0);

    return r == -17 ? 0 : r;            /* EEXIST */
}

static unsigned put_dec(char *out, unsigned n, lkl_u32 v)
{
    char t[10];
    unsigned k = 0;

    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) out[n++] = t[--k];
    return n;
}

static unsigned put_text(char *out, unsigned n, const char *s)
{
    while (*s)
        out[n++] = *s++;
    return n;
}

static int fail_at(const char *step, const char *target, const char *fstype, const char *source, long r)
{
    char line[384];                    /* xmount: path[128], fstype[16], source[160]; other targets fit in dir[200] */
    long e = -r;
    unsigned n = put_text(line, 0, "core: rootfs ");

    n = put_text(line, n, step);
    line[n++] = ' ';
    n = put_text(line, n, target);
    if (fstype) {
        n = put_text(line, n, " type=");
        n = put_text(line, n, fstype);
        n = put_text(line, n, " source=");
        n = put_text(line, n, source);
    }
    n = put_text(line, n, " failed errno=");
    n = put_dec(line, n, (unsigned)e);
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
    return (e <= 0 || e == 11 || e > 34) ? LKL_EIO : (int)e;
}

static int fail(const char *step, const char *target, long r)
{
    return fail_at(step, target, NULL, NULL, r);
}

static int node_fail(const struct lkl_rootfs_cfg *c, lkl_u32 id, const char *step, const char *node, long r)
{
    if (c->swap_last_page[id])
        return lkl_core_swap_error(id, "node", (unsigned)-r);
    return fail(step, node, r);
}

/* /sysfs/devices/virtio-mmio-cmdline/virtio-mmio.N/virtioN/block/vdX[/vdXP]/dev -> userspace dev_t (P = partition number, 0 = the whole disk) */
static long disk_devnum(lkl_u32 id, lkl_u32 part, unsigned *dev)
{
    char path[160], buf[16];
    static const char pre[] = "/sysfs/devices/virtio-mmio-cmdline/virtio-mmio.";
    static const char mid1[] = "/virtio", mid2[] = "/block/vd", tail[] = "/dev";
    unsigned n = 0, i;
    long fd, r;
    unsigned major = 0, minor = 0;

    if (id > 7 || part > 255)
        return -22;
    for (i = 0; i + 1 < sizeof(pre); i++) path[n++] = pre[i];
    path[n++] = (char)('0' + id);
    for (i = 0; i + 1 < sizeof(mid1); i++) path[n++] = mid1[i];
    path[n++] = (char)('0' + id);
    for (i = 0; i + 1 < sizeof(mid2); i++) path[n++] = mid2[i];
    path[n++] = (char)('a' + id);
    if (part) {
        path[n++] = '/'; path[n++] = 'v'; path[n++] = 'd'; path[n++] = (char)('a' + id);
        n = put_dec(path, n, part);
    }
    for (i = 0; i + 1 < sizeof(tail); i++) path[n++] = tail[i];
    path[n] = 0;
    fd = sys(NR_openat, AT_FDCWD_, (long)path, 0, 0, 0, 0);
    if (fd < 0)
        return fd;
    lkl_zero(buf, sizeof(buf));
    r = sys(NR_read, fd, (long)buf, sizeof(buf) - 1, 0, 0, 0);
    sys(NR_close, fd, 0, 0, 0, 0, 0);
    if (r <= 0)
        return r < 0 ? r : -22;
    for (i = 0; buf[i] >= '0' && buf[i] <= '9'; i++) major = major * 10 + (unsigned)(buf[i] - '0');
    if (buf[i] != ':')
        return -22;
    for (i++; buf[i] >= '0' && buf[i] <= '9'; i++) minor = minor * 10 + (unsigned)(buf[i] - '0');
    *dev = (minor & 0xff) | (major << 8) | ((minor & ~0xffu) << 12);      /* new_encode_dev() */
    return 0;
}

static void devnode(char *out, lkl_u32 id, lkl_u32 part)
{
    static const char p[] = "/dev/vd";
    unsigned i;

    for (i = 0; i + 1 < sizeof(p); i++) out[i] = p[i];
    out[i++] = (char)('a' + id);
    if (part)
        i = put_dec(out, i, part);
    out[i] = 0;
}

static int make_node(struct lkl_rootfs_cfg *c, lkl_u32 id, lkl_u32 part, char *node)
{
    unsigned dev;
    long r = disk_devnum(id, part, &dev);

    devnode(node, id, part);
    if (r < 0)
        return node_fail(c, id, part ? "partition devnum" : "devnum", node, r);
    r = mkdir_("/dev");
    if (r < 0)
        return node_fail(c, id, "mkdir /dev for node", node, r);
    r = sys(NR_mknodat, AT_FDCWD_, (long)node, S_IFBLK_ | 0600, (long)dev, 0, 0);
    if (r < 0 && r != -17)
        return node_fail(c, id, "mknod", node, r);
    return 0;
}

int lkl_core_swap_error(lkl_u32 disk, const char *step, unsigned error)
{
    char line[96], node[24];
    const char *parts[] = { "core: swap ", node, " failed step=", step, " errno=" };
    unsigned n = 0;

    devnode(node, disk, 0);
    for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        n = put_text(line, n, parts[i]);
    n = put_dec(line, n, error);
    line[n++] = '\n';
    lkl_host_log_write(line, (int)n);
    return LKL_BOOT_ERR_SWAP;
}

static int enable_swap(struct lkl_rootfs_cfg *c)
{
    lkl_u8 page[LKL_SWAP_PAGE_BYTES];
    char node[24];

    for (lkl_u32 i = 0; i < LKL_BOOT_MAX_DISKS; i++) {
        lkl_u32 last = c->swap_last_page[i];
        const char *step = "write";
        long fd, r;

        if (!last)
            continue;
        r = make_node(c, i, 0, node);
        if (r)
            return (int)r;
        fd = sys(NR_openat, AT_FDCWD_, (long)node, O_RDWR_, 0, 0, 0);
        if (fd < 0)
            return lkl_core_swap_error(i, "open", (unsigned)-fd);
        lkl_zero(page, sizeof(page));
        /* Linux swap_header, version 1. On-disk fields are little-endian. */
        page[1024] = 1;
        for (unsigned b = 0; b < 4; b++)
            page[1028 + b] = (lkl_u8)(last >> (8 * b));
        lkl_copy(page + sizeof(page) - 10, "SWAPSPACE2", 10);
        r = sys(NR_pwrite64, fd, (long)page, sizeof(page), 0, 0, 0);
        if (r == sizeof(page)) {
            step = "fsync";
            r = sys(NR_fsync, fd, 0, 0, 0, 0, 0);
        } else if (r >= 0) {
            r = -5; /* short write */
        }
        sys(NR_close, fd, 0, 0, 0, 0, 0);
        if (r < 0)
            return lkl_core_swap_error(i, step, (unsigned)-r);
        r = sys(NR_swapon, (long)node, 0, 0, 0, 0, 0);
        if (r < 0)
            return lkl_core_swap_error(i, "swapon", (unsigned)-r);
    }
    return 0;
}

static lkl_u32 read_le32(const lkl_u8 *p)
{
    return (lkl_u32)p[0] | ((lkl_u32)p[1] << 8) | ((lkl_u32)p[2] << 16) | ((lkl_u32)p[3] << 24);
}

static int grow_ext4_root(const char *node)
{
    lkl_u8 sb[1024];
    lkl_u64 capacity, current, target;
    unsigned shift;
    long r, fd = sys(NR_openat, AT_FDCWD_, (long)node, 0, 0, 0, 0);
    const char *step = "grow capacity";

    if (fd < 0)
        return fail("grow open", node, fd);
    /* Query the mounted device, not the backing disk: the root can be a partition. */
    r = sys(NR_ioctl, fd, BLKGETSIZE64_, (long)&capacity, 0, 0, 0);
    if (!r) {
        step = "grow read superblock";
        r = sys(NR_pread64, fd, (long)sb, sizeof(sb), 1024, 0, 0);
        if (r >= 0 && r != sizeof(sb))
            r = -5;
    }
    sys(NR_close, fd, 0, 0, 0, 0, 0);
    if (r < 0)
        return fail(step, node, r);
    /* statfs(2) subtracts ext4 metadata overhead; use the actual block count. */
    shift = read_le32(sb + 0x18);
    if (sb[0x38] != 0x53 || sb[0x39] != 0xef || shift > 6)
        return fail("grow ext4 geometry", node, -22);
    current = read_le32(sb + 4);
    if (read_le32(sb + 0x60) & 0x80) /* EXT4_FEATURE_INCOMPAT_64BIT */
        current |= (lkl_u64)read_le32(sb + 0x150) << 32;
    target = capacity >> (10 + shift);
    if (target <= current)
        return 0;
    fd = sys(NR_openat, AT_FDCWD_, (long)"/root", 0, 0, 0, 0);
    if (fd < 0)
        return fail("grow open", "/root", fd);
    r = sys(NR_ioctl, fd, EXT4_IOC_RESIZE_FS_, (long)&target, 0, 0, 0);
    sys(NR_close, fd, 0, 0, 0, 0, 0);
    return r < 0 ? fail("grow resize ext4", "/root", r) : 0;
}

/* mkdir -p base/path (base "" or "/root"); a component that exists is fine. */
static long mkdir_p(const char *base, const char *path)
{
    char dir[200];
    unsigned n = 0, i;
    long r;

    for (i = 0; base[i] && n + 1 < sizeof(dir); i++)
        dir[n++] = base[i];
    for (i = 0; path[i] && n + 1 < sizeof(dir); i++) {
        if (path[i] == '/' && n > 0 && dir[n - 1] != '/' && i > 0) {
            dir[n] = 0;
            r = mkdir_(dir);
            if (r < 0)
                return r;
        }
        dir[n++] = path[i];
    }
    dir[n] = 0;
    return mkdir_(dir);
}

static long do_mount(const char *src, const char *dir, const char *fstype, lkl_u32 flags, const char *options)
{
    return sys(NR_mount, (long)src, (long)dir, (long)fstype, (long)(flags & 0xf), (long)(options && options[0] ? options : zero_page), 0);
}

/* The mount point of an API filesystem exists in any sane root, or is creatable (devtmpfs, sysfs); an existing or
 * unwritable directory is not an error, a failing mount is. */
static int early_mount(const char *src, const char *dir, const char *fstype, const char *options)
{
    long r = mkdir_(dir);

    if (r < 0 && r != -30 && r != -1 && r != -13)           /* EROFS, EPERM, EACCES: nothing to create there */
        return fail("mkdir early", dir, r);
    r = do_mount(src, dir, fstype, 0, options);
    if (r < 0)
        return fail("mount early", dir, r);
    return 0;
}

/* OSTree's bootloader entries, not the installation result, determine the
 * deployment. All paths below are on the mounted sysroot, before switch_root. */
static unsigned text_len(const char *s)
{
    unsigned n = 0;
    while (s[n]) n++;
    return n;
}

static int text_eq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int text_prefix(const char *s, const char *prefix)
{
    while (*prefix && *s == *prefix) { s++; prefix++; }
    return !*prefix;
}

static int copy_text(char *dst, unsigned cap, const char *src)
{
    unsigned n = text_len(src);
    if (n >= cap) return -1;
    lkl_copy(dst, src, n + 1);
    return 0;
}

static int read_file(const char *path, char *buf, unsigned cap)
{
    long fd = sys(NR_openat, AT_FDCWD_, (long)path, O_RDONLY_, 0, 0, 0);
    long n;
    if (fd < 0) return -1;
    n = sys(NR_read, fd, (long)buf, cap - 1, 0, 0, 0);
    (void)sys(NR_close, fd, 0, 0, 0, 0, 0);
    if (n < 0 || (unsigned)n == cap - 1) return -1;
    buf[n] = 0;
    return (int)n;
}

static int bls_field(const char *buf, const char *key, char *out, unsigned cap)
{
    unsigned k = text_len(key);
    while (*buf) {
        const char *line = buf, *end;
        unsigned n;
        while (*buf && *buf != '\n') buf++;
        end = buf;
        if (*buf) buf++;
        while (line < end && (*line == ' ' || *line == '\t')) line++;
        if ((unsigned)(end - line) <= k || !text_prefix(line, key) ||
            (line[k] != ' ' && line[k] != '\t')) continue;
        line += k;
        while (line < end && (*line == ' ' || *line == '\t')) line++;
        while (end > line && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) end--;
        n = (unsigned)(end - line);
        if (!n || n >= cap) return -1;
        lkl_copy(out, line, n); out[n] = 0;
        return 0;
    }
    return -1;
}

/* BLS compares versions naturally (e.g. 10 > 9), descending; an explicit
 * loader.conf default overrides version ordering, including rollback. */
static int version_cmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            const char *ae, *be;
            while (*a == '0') a++;
            while (*b == '0') b++;
            ae = a; be = b;
            while (*ae >= '0' && *ae <= '9') ae++;
            while (*be >= '0' && *be <= '9') be++;
            if (ae - a != be - b) return ae > a + (be - b) ? 1 : -1;
            while (a < ae && *a == *b) { a++; b++; }
            if (a < ae) return (unsigned char)*a > (unsigned char)*b ? 1 : -1;
            a = ae; b = be;
        } else {
            if (*a != *b) return (unsigned char)*a > (unsigned char)*b ? 1 : -1;
            a++; b++;
        }
    }
    return *a ? 1 : *b ? -1 : 0;
}

static int default_match(const char *name, const char *pattern)
{
    unsigned i = 0, suffix;
    while (pattern[i] && pattern[i] != '*') {
        if (name[i] != pattern[i]) return 0;
        i++;
    }
    if (!pattern[i]) return !name[i];
    suffix = text_len(pattern + i + 1);
    return text_len(name) >= i + suffix &&
        text_eq(name + text_len(name) - suffix, pattern + i + 1);
}

static int bls_ostree_arg(const char *options, char *out, unsigned cap)
{
    const char *p = options;
    while (*p) {
        const char *begin;
        unsigned n;
        while (*p == ' ' || *p == '\t') p++;
        begin = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        n = (unsigned)(p - begin);
        if (n > 7 && text_prefix(begin, "ostree=")) {
            if (n - 7 >= cap) return -1;
            lkl_copy(out, begin + 7, n - 7); out[n - 7] = 0;
            return 0;
        }
    }
    return -1;
}

static int bls_select(char *ostree, unsigned cap)
{
    char conf[1024], preferred[128] = "", best[128] = "", best_version[128] = "";
    char entry[2048], version[128], options[1024], chosen[256] = "";
    char dents[4096];
    long fd, nr;
    int have = 0, chosen_default = 0;
    if (read_file("/root/boot/loader/loader.conf", conf, sizeof(conf)) >= 0)
        (void)bls_field(conf, "default", preferred, sizeof(preferred));
    fd = sys(NR_openat, AT_FDCWD_, (long)"/root/boot/loader/entries",
             O_RDONLY_ | O_DIRECTORY_, 0, 0, 0);
    if (fd < 0) return -1;
    while ((nr = sys(NR_getdents64, fd, (long)dents, sizeof(dents), 0, 0, 0)) > 0) {
        unsigned off = 0;
        while (off < (unsigned)nr) {
            /* linux_dirent64: ino[8], off[8], reclen[2], type[1], name[] */
            const char *name = dents + off + 19;
            unsigned reclen = (unsigned)(unsigned char)dents[off + 16] |
                              ((unsigned)(unsigned char)dents[off + 17] << 8);
            unsigned len = text_len(name);
            char path[256], arg[256];
            int is_default;
            if (reclen < 20 || off + reclen > (unsigned)nr || len >= reclen - 19) {
                (void)sys(NR_close, fd, 0, 0, 0, 0, 0); return -1;
            }
            off += reclen;
            if (!text_prefix(name, "ostree-") || len < 12 ||
                !text_eq(name + len - 5, ".conf") || len > 100) continue;
            lkl_copy(path, "/root/boot/loader/entries/", 26);
            lkl_copy(path + 26, name, len + 1);
            if (read_file(path, entry, sizeof(entry)) < 0 ||
                bls_field(entry, "options", options, sizeof(options)) ||
                bls_field(entry, "version", version, sizeof(version)) ||
                bls_ostree_arg(options, arg, sizeof(arg))) continue;
            is_default = preferred[0] && default_match(name, preferred);
            if (!have || (is_default && !chosen_default) ||
                (is_default == chosen_default && version_cmp(version, best_version) > 0) ||
                (is_default == chosen_default && text_eq(version, best_version) &&
                 version_cmp(best, name) > 0)) {
                if (copy_text(best, sizeof(best), name) ||
                    copy_text(best_version, sizeof(best_version), version) ||
                    copy_text(chosen, sizeof(chosen), arg)) {
                    (void)sys(NR_close, fd, 0, 0, 0, 0, 0); return -1;
                }
                have = 1; chosen_default = is_default;
            }
        }
    }
    (void)sys(NR_close, fd, 0, 0, 0, 0, 0);
    if (nr < 0 || !have) return -1;
    return copy_text(ostree, cap, chosen);
}

/* Resolve the bootlink's relative symlink to the real deployment directory.
 * No user-controlled path may escape /root/ostree/deploy. */
static int deployment_path(const char *bootlink, char *out, unsigned cap)
{
    char source[256], path[512], *parts[32];
    unsigned n, count = 0, i, used;
    long r;
    if (!text_prefix(bootlink, "/ostree/boot.") || text_len(bootlink) >= 200) return -1;
    n = text_len("/root") + text_len(bootlink);
    if (n >= sizeof(path)) return -1;
    lkl_copy(path, "/root", 5);
    lkl_copy(path + 5, bootlink, text_len(bootlink) + 1);
    r = sys(NR_readlinkat, AT_FDCWD_, (long)path, (long)source, sizeof(source) - 1, 0, 0);
    if (r < 0 || (unsigned)r >= sizeof(source) - 1) return -1;
    source[r] = 0;
    while (n && path[n - 1] != '/') n--;
    if (n + (unsigned)r >= sizeof(path)) return -1;
    lkl_copy(path + n, source, (unsigned)r + 1);
    /* Normalize components without following additional symlinks. */
    for (i = 0; path[i]; ) {
        char *component;
        while (path[i] == '/') i++;
        if (!path[i]) break;
        component = path + i;
        while (path[i] && path[i] != '/') i++;
        if (path[i]) path[i++] = 0;
        if (text_eq(component, ".")) continue;
        if (text_eq(component, "..")) { if (!count) return -1; count--; continue; }
        if (count == 32) return -1;
        parts[count++] = component;
    }
    used = 0;
    for (i = 0; i < count; i++) {
        n = text_len(parts[i]);
        if (used + n + 1 >= cap) return -1;
        out[used++] = '/';
        lkl_copy(out + used, parts[i], n);
        used += n;
    }
    out[used] = 0;
    return text_prefix(out, "/root/ostree/deploy/") && text_len(out) > 25 ? 0 : -1;
}

static void put_le64(unsigned char *p, lkl_u64 value)
{
    for (unsigned i = 0; i < 8; i++) p[i] = (unsigned char)(value >> (i * 8));
}

/* GLib's normal-form a{sv}: 8-aligned dictionary entries, key's trailing
 * framing byte, then one-byte array offsets. Values match prepare-root:
 * backing-root-device-inode (tt), root.transient, root.transient-ro,
 * sysroot-ro, composefs and composefs.verity (b). */
static int ostree_marker(lkl_u64 device, lkl_u64 inode)
{
    static const char *keys[] = {
        "backing-root-device-inode", "root.transient", "root.transient-ro",
        "sysroot-ro", "composefs", "composefs.verity"
    };
    unsigned char data[256], offsets[6];
    unsigned n = 0, i;
    long fd, r;
    char block[64];
    long root_stat[32];
    lkl_u64 root_dev;
    lkl_u32 major, minor;
    unsigned len;
    for (i = 0; i < 6; i++) {
        unsigned k = text_len(keys[i]);
        while (n & 7) data[n++] = 0;
        lkl_copy(data + n, keys[i], k + 1); n += k + 1;
        while (n & 7) data[n++] = 0;
        if (!i) {
            put_le64(data + n, device); n += 8;
            put_le64(data + n, inode); n += 8;
            data[n++] = 0;
            lkl_copy(data + n, "(tt)", 4); n += 4;
        } else {
            data[n++] = i == 3 || i == 4 ? 1 : 0;
            data[n++] = 0;
            data[n++] = 'b';
        }
        data[n++] = (unsigned char)(k + 1);
        offsets[i] = (unsigned char)n;
    }
    for (i = 0; i < 6; i++) data[n++] = offsets[i];
    r = sys(NR_mkdirat, AT_FDCWD_, (long)"/run/ostree", 0755, 0, 0, 0);
    if (r < 0 && r != -17) return fail("mkdir ostree runtime", "/run/ostree", r);
    r = sys(NR_mkdirat, AT_FDCWD_, (long)"/run/ostree/.private", 0, 0, 0, 0);
    if (r < 0 && r != -17) return fail("mkdir ostree private", "/run/ostree/.private", r);
    /* /var is already mounted from the stateroot; the system generator
     * must not generate a second var.mount over it. */
    fd = sys(NR_openat, AT_FDCWD_, (long)"/run/ostree/initramfs-mount-var",
             O_CREAT_ | O_TRUNC_ | 1, 0644, 0, 0);
    if (fd < 0) return fail("open mounted-var marker", "/run/ostree/initramfs-mount-var", fd);
    (void)sys(NR_close, fd, 0, 0, 0, 0, 0);
    /* systemd uses this link to discover the physical disk behind an
     * overlay root; the path need not be resolvable until udev runs. */
    if (sys(NR_newfstatat, AT_FDCWD_, (long)"/sysroot", (long)root_stat, 0, 0, 0) == 0) {
        root_dev = (lkl_u64)(unsigned long)root_stat[0];
        major = (lkl_u32)(((root_dev >> 8) & 0xfff) | ((root_dev >> 32) & ~0xfffULL));
        minor = (lkl_u32)((root_dev & 0xff) | ((root_dev >> 12) & ~0xffULL));
        if (major) {
            len = put_text(block, 0, "/dev/block/");
            len = put_dec(block, len, major);
            block[len++] = ':';
            len = put_dec(block, len, minor);
            block[len] = 0;
            r = sys(NR_mkdirat, AT_FDCWD_, (long)"/run/systemd", 0755, 0, 0, 0);
            if (r == 0 || r == -17)
                (void)sys(NR_symlinkat, (long)block, AT_FDCWD_,
                          (long)"/run/systemd/volatile-root", 0, 0, 0);
        }
    }
    fd = sys(NR_openat, AT_FDCWD_, (long)"/run/ostree-booted",
             O_CREAT_ | O_TRUNC_ | 1, 0644, 0, 0);
    if (fd < 0) return fail("open marker", "/run/ostree-booted", fd);
    r = sys(NR_write, fd, (long)data, n, 0, 0, 0);
    (void)sys(NR_close, fd, 0, 0, 0, 0, 0);
    return r == (long)n ? 0 : fail("write marker", "/run/ostree-booted", r < 0 ? r : -5);
}

extern int lkl_select_ostree_boot(const char *bootlink);

static int ostree_boot_select(struct lkl_rootfs_cfg *c, lkl_u64 *dev, lkl_u64 *ino)
{
    char bootlink[256], deploy[160], marker_path[192];
    int selected;
    long st[32], r;
    unsigned replacement;
    if (bls_select(bootlink, sizeof(bootlink)) ||
        deployment_path(bootlink, deploy, sizeof(deploy)))
        return fail("select BLS deployment", "/root/boot/loader/entries", -22);
    r = sys(NR_newfstatat, AT_FDCWD_, (long)deploy, (long)st, AT_STATX_SYNC_AS_STAT_, 0, 0);
    if (r < 0) return fail("stat deployment", deploy, r);
    *dev = (lkl_u64)(unsigned long)st[0];
    *ino = (lkl_u64)(unsigned long)st[1];
    /* The recipe is only a template: apply the bootloader's selected root
     * consistently to composefs, deployment /etc and shared stateroot /var. */
    if (copy_text(c->xmounts[0].source, sizeof(c->xmounts[0].source), deploy) ||
        copy_text(c->xmounts[2].source, sizeof(c->xmounts[2].source), deploy))
        return fail("deployment path too long", deploy, -36);
    replacement = text_len(deploy);
    if (replacement + 13 >= sizeof(c->xmounts[0].source) ||
        replacement + 4 >= sizeof(c->xmounts[2].source)) return fail("deployment path too long", deploy, -36);
    lkl_copy(c->xmounts[0].source + replacement, "/.ostree.cfs", 13);
    lkl_copy(c->xmounts[2].source + replacement, "/etc", 5);
    /* Deployment lives at .../deploy/C.N; the stateroot var is ../../var. */
    if (copy_text(marker_path, sizeof(marker_path), deploy)) return LKL_EINVAL;
    while (replacement && marker_path[replacement - 1] != '/') replacement--;
    if (replacement < 8) return LKL_EINVAL;
    marker_path[replacement - 1] = 0;
    replacement--;
    while (replacement && marker_path[replacement - 1] != '/') replacement--;
    if (replacement < 8) return fail("invalid deployment stateroot", deploy, -22);
    marker_path[replacement - 1] = 0;
    if (replacement + 3 >= sizeof(c->xmounts[3].source) ||
        copy_text(c->xmounts[3].source, sizeof(c->xmounts[3].source), marker_path)) return LKL_EINVAL;
    replacement = text_len(c->xmounts[3].source);
    lkl_copy(c->xmounts[3].source + replacement, "/var", 5);
    /* /proc/cmdline is consumed by OSTree's generator and rpm-ostreed after
     * root assembly; its ostree= must reflect this BLS boot selection. */
    selected = lkl_select_ostree_boot(bootlink);
    return selected < 0 ? fail("select kernel cmdline", bootlink, selected) : 0;
}

int lkl_core_rootfs_body(void *arg)
{
    struct lkl_rootfs_cfg *c = arg;
    char node[24], dir[200];
    long r;
    lkl_u32 i, j, n;

    r = mkdir_("/sysfs");
    if (r < 0)
        return fail("mkdir", "/sysfs", r);
    r = sys(NR_mount, (long)"none", (long)"/sysfs", (long)"sysfs", 0, (long)zero_page, 0);
    if (r < 0 && r != -16)              /* EBUSY: already mounted */
        return fail("mount sysfs", "/sysfs", r);
    if (!c->mount_root)
        return enable_swap(c);

    r = make_node(c, c->root.disk, c->root.part, node);
    if (r)
        return (int)r;
    r = mkdir_("/root");
    if (r < 0)
        return fail("mkdir", "/root", r);
    r = do_mount(node, "/root", c->root.fstype, c->root.flags, c->root.options);
    if (r < 0)
        return fail("mount root", "/root", r);
    if (c->grow_root && (r = grow_ext4_root(node)) != 0)
        return (int)r;

    for (i = 0; i < c->nmounts; i++) {
        struct lkl_rootfs_mount *m = &c->mounts[i];

        if (m->flags & LKL_BOOT_MOUNT_F_TMPFS) {
            node[0] = 't'; node[1] = 'm'; node[2] = 'p'; node[3] = 'f'; node[4] = 's'; node[5] = 0;    /* source name only */
        } else {
            r = make_node(c, m->disk, m->part, node);
            if (r)
                return (int)r;
        }
        n = 0;
        dir[n++] = '/'; dir[n++] = 'r'; dir[n++] = 'o'; dir[n++] = 'o'; dir[n++] = 't';
        for (j = 0; m->path[j] && n + 1 < sizeof(dir); j++)
            dir[n++] = m->path[j];
        dir[n] = 0;
        if (m->flags & LKL_BOOT_MOUNT_F_MKDIR) {
            r = mkdir_p("/root", m->path);
            if (r < 0)
                return fail("mkdir -p mount point", dir, r);
        }
        r = do_mount(node, dir, m->fstype, m->flags, m->options);
        if (r < 0)
            return fail("mount extra", dir, r);
    }
    lkl_u64 boot_dev = 0, boot_ino = 0;
    int ostree = c->nxmounts >= 7 && text_eq(c->newroot, "/newroot") &&
                 text_eq(c->xmounts[0].fstype, "erofs") &&
                 text_eq(c->xmounts[1].fstype, "overlay") &&
                 text_eq(c->xmounts[6].path, "/newroot/run");
    if (ostree && (r = ostree_boot_select(c, &boot_dev, &boot_ino)) != 0)
        return (int)r;
    for (i = 0; i < c->nxmounts; i++) {
        struct lkl_rootfs_xmount *x = &c->xmounts[i];
        long mf = (long)(x->flags & 0xf);
        const char *src = x->source[0] ? x->source : "none";

        if (x->flags & LKL_BOOT_XMOUNT_F_MKDIR) {
            r = mkdir_p("", x->path);
            if (r < 0)
                return fail("xmount mkdir -p", x->path, r);
        }
        if (x->flags & LKL_BOOT_XMOUNT_F_DISK) {
            r = make_node(c, x->disk, x->part, node);
            if (r)
                return (int)r;
            src = node;
        }
        if (x->flags & LKL_BOOT_XMOUNT_F_BIND) {
            /* a bind mount ignores the read-only flag: remount it read-only afterwards */
            r = sys(NR_mount, (long)src, (long)x->path, 0, MS_BIND_ | ((x->flags & LKL_BOOT_XMOUNT_F_REC) ? MS_REC_ : 0), 0, 0);
            if (r < 0)
                return fail("xmount bind", x->path, r);
            if (mf) {
                r = sys(NR_mount, 0, (long)x->path, 0, MS_BIND_ | MS_REMOUNT_ | mf, 0, 0);
                if (r < 0)
                    return fail("xmount bind remount", x->path, r);
            }
        } else {
            const char *fstype = x->fstype[0] ? x->fstype : "none";

            r = sys(NR_mount, (long)src, (long)x->path, (long)fstype, mf,
                    (long)(x->options[0] ? x->options : zero_page), 0);
            if (r < 0)
                return fail_at("xmount", x->path, fstype, src, r);
        }
        if (x->flags & LKL_BOOT_XMOUNT_F_PRIVATE) {
            r = sys(NR_mount, 0, (long)x->path, 0, MS_PRIVATE_, 0, 0);
            if (r < 0)
                return fail("xmount private", x->path, r);
        }
    }
    r = enable_swap(c);
    if (r)
        return (int)r;
    const char *newroot = c->newroot[0] ? c->newroot : "/root";
    r = sys(NR_chdir, (long)newroot, 0, 0, 0, 0, 0);
    if (r < 0)
        return fail("chdir newroot", newroot, r);
    r = sys(NR_mount, (long)".", (long)"/", 0, MS_MOVE_, 0, 0);
    if (r < 0)
        return fail("move root mount", newroot, r);
    r = sys(NR_chroot, (long)".", 0, 0, 0, 0, 0);
    if (r < 0)
        return fail("chroot", newroot, r);
    r = sys(NR_chdir, (long)"/", 0, 0, 0, 0, 0);
    if (r < 0)
        return fail("chdir", "/", r);
    if (c->early) {
        int e;

        if ((e = early_mount("proc", "/proc", "proc", NULL)) != 0 ||
            (e = early_mount("sysfs", "/sys", "sysfs", NULL)) != 0 ||
            (e = early_mount("devtmpfs", "/dev", "devtmpfs", NULL)) != 0 ||
            (e = early_mount("devpts", "/dev/pts", "devpts", "newinstance,ptmxmode=0666,mode=0620")) != 0 ||
            (e = early_mount("cgroup2", "/sys/fs/cgroup", "cgroup2", NULL)) != 0)
            return e;
    }
#ifdef LKL_SMP
    /* CPU topology lives in sysfs even when the caller omits EARLY_MOUNTS. */
    if (!c->early) {
        int e = early_mount("sysfs", "/sys", "sysfs", NULL);

        if (e)
            return e;
    }
#endif
    if (ostree && (r = ostree_marker(boot_dev, boot_ino)) != 0)
        return (int)r;
    return 0;
}
