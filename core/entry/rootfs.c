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
 *   4b. each source-string mount (LKL_BOOT_XMOUNT: bind, overlay, erofs from a file ...), in order, at its ABSOLUTE path (B14: the root assembly an
 *       initramfs does for ostree / SteamOS);
 *   5. chdir to the new root ("/root", or lkl_ctl_boot_args.newroot, symlinks followed); move that mount onto /; chroot .; chdir /.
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
    return 0;
}
