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
#include <stddef.h>
#include "lkl_rootfs.h"

extern long lkl_syscall(long no, long *params);

#define NR_mknodat   33
#define NR_mkdirat   34
#define NR_mount     40
#define NR_openat    56
#define NR_close     57
#define NR_read      63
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

static long sys(long no, long a, long b, long c, long d, long e, long f)
{
    long p[6] = { a, b, c, d, e, f };

    return lkl_syscall(no, p);
}

static char zero_page[4096];

static int fail(struct lkl_rootfs_cfg *c, const char *step, long r)
{
    long e = -r;

    c->error_linux = r;
    c->error_step = step;
    return (e <= 0 || e == 11 || e > 34) ? LKL_EIO : (int)e;
}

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

    if (r < 0)
        return fail(c, part ? "partition devnum" : "devnum", r);
    devnode(node, id, part);
    r = mkdir_("/dev");
    if (r < 0)
        return fail(c, "mkdir /dev", r);
    r = sys(NR_mknodat, AT_FDCWD_, (long)node, S_IFBLK_ | 0600, (long)dev, 0, 0);
    if (r < 0 && r != -17)
        return fail(c, "mknod", r);
    return 0;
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
static int early_mount(struct lkl_rootfs_cfg *c, const char *src, const char *dir, const char *fstype, const char *options)
{
    long r = mkdir_(dir);

    if (r < 0 && r != -30 && r != -1 && r != -13)           /* EROFS, EPERM, EACCES: nothing to create there */
        return fail(c, "mkdir early", r);
    r = do_mount(src, dir, fstype, 0, options);
    if (r < 0)
        return fail(c, dir, r);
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
        return fail(c, "mkdir /sysfs", r);
    r = sys(NR_mount, (long)"none", (long)"/sysfs", (long)"sysfs", 0, (long)zero_page, 0);
    if (r < 0 && r != -16)              /* EBUSY: already mounted */
        return fail(c, "mount sysfs", r);

    r = make_node(c, c->root.disk, c->root.part, node);
    if (r)
        return (int)r;
    r = mkdir_("/root");
    if (r < 0)
        return fail(c, "mkdir /root", r);
    r = do_mount(node, "/root", c->root.fstype, c->root.flags, c->root.options);
    if (r < 0)
        return fail(c, "mount root", r);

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
                return fail(c, "mkdir -p mount point", r);
        }
        r = do_mount(node, dir, m->fstype, m->flags, m->options);
        if (r < 0)
            return fail(c, "mount extra", r);
    }
    for (i = 0; i < c->nxmounts; i++) {
        struct lkl_rootfs_xmount *x = &c->xmounts[i];
        long mf = (long)(x->flags & 0xf);
        const char *src = x->source[0] ? x->source : "none";

        if (x->flags & LKL_BOOT_XMOUNT_F_MKDIR) {
            r = mkdir_p("", x->path);
            if (r < 0)
                return fail(c, "xmount mkdir -p", r);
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
                return fail(c, "xmount bind", r);
            if (mf) {
                r = sys(NR_mount, 0, (long)x->path, 0, MS_BIND_ | MS_REMOUNT_ | mf, 0, 0);
                if (r < 0)
                    return fail(c, "xmount bind remount", r);
            }
        } else {
            r = sys(NR_mount, (long)src, (long)x->path, (long)(x->fstype[0] ? x->fstype : "none"), mf,
                    (long)(x->options[0] ? x->options : zero_page), 0);
            if (r < 0)
                return fail(c, "xmount", r);
        }
        if (x->flags & LKL_BOOT_XMOUNT_F_PRIVATE) {
            r = sys(NR_mount, 0, (long)x->path, 0, MS_PRIVATE_, 0, 0);
            if (r < 0)
                return fail(c, "xmount private", r);
        }
    }
    r = sys(NR_chdir, (long)(c->newroot[0] ? c->newroot : "/root"), 0, 0, 0, 0, 0);
    if (r < 0)
        return fail(c, "chdir newroot", r);
    r = sys(NR_mount, (long)".", (long)"/", 0, MS_MOVE_, 0, 0);
    if (r < 0)
        return fail(c, "move root mount", r);
    r = sys(NR_chroot, (long)".", 0, 0, 0, 0, 0);
    if (r < 0)
        return fail(c, "chroot", r);
    r = sys(NR_chdir, (long)"/", 0, 0, 0, 0, 0);
    if (r < 0)
        return fail(c, "chdir /", r);
    if (c->early) {
        int e;

        if ((e = early_mount(c, "proc", "/proc", "proc", NULL)) != 0 ||
            (e = early_mount(c, "sysfs", "/sys", "sysfs", NULL)) != 0 ||
            (e = early_mount(c, "devtmpfs", "/dev", "devtmpfs", NULL)) != 0 ||
            (e = early_mount(c, "devpts", "/dev/pts", "devpts", "newinstance,ptmxmode=0666,mode=0620")) != 0 ||
            (e = early_mount(c, "cgroup2", "/sys/fs/cgroup", "cgroup2", NULL)) != 0)
            return e;
    }
    return 0;
}
