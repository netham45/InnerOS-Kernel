/*
 * ps5_hostfs.c - the PS5 backend of the host file tree and of host programs (docs/HOST_FS.md "PS5").  Position independent, no libc.  Nothing here has run on the console.
 *
 * File tree: path based and stateless like the FreeBSD backend, on Sony's own entries (firmware IDs ps5.func.hostfs_*, resolved on 10.60 and 13.60 by tools/ps5-fw-gate.py):
 *   stat       kern_statat(td, AT_SYMLINK_NOFOLLOW, AT_FDCWD, path, UIO_SYSSPACE, &sb, NULL), struct stat of FreeBSD 11 (120 bytes; vn_stat 0x6cb5f0 stores ino +4, mode +8, nlink +0xa,
 *              uid +0xc, gid +0x10, rdev +0x14, atim +0x18, mtim +0x28, ctim +0x38, size +0x48, blocks +0x50, blksize +0x58 on 10.60)
 *   readdir    kern_openat(O_DIRECTORY) + kern_getdirentries(..., UIO_SYSSPACE), struct dirent of FreeBSD 11 (fileno u32, reclen u16 at +4, type, namlen, name at +8)
 *   open/read/write/truncate   kern_openat + kern_preadv / kern_pwritev + kern_close; truncate = kern_ftruncate on the descriptor (the shmkq adapter's import)
 *   mkdir / rmdir / unlink / rename   kern_mkdirat / kern_rmdirat / kern_unlinkat / kern_renameat: Sony keeps the pathseg argument (it reaches NDINIT_ALL's segflg), so kernel
 *              paths work.  The sys_* handlers are one-instruction stubs that tail-jump to them (found by that shape)
 *   readlink   Sony inlined kern_readlinkat into sys_readlink, so it is re-done here from the same pieces the handler uses: NDINIT_ALL (loader.NDINIT) / namei / NDFREE (loader.NDFREE),
 *              the vnode's v_type compared with VLNK, VOP_READLINK_APV on vp->v_op with a vop_readlink_args {a_desc = &vop_readlink_desc, a_vp, a_uio, a_cred = td_ucred} and a kernel-space
 *              uio, then vput; every fact is read from sys_readlink's own code by a recipe
 *   symlink    NOT provided: Sony's kern_symlinkat copies the target text with copyinstr (user space only; its 5th argument is not a segment) and its NDINIT_ALL segflg is the constant 0
 *              (disassembly of 0x8fd9a0 on 10.60), so a kernel string cannot be passed
 * Calls run on the calling thread, but with the user's view of the tree (ps5_hostview.c): the bound controller's (the compositor's) root and jail root vnodes and credentials, so /user and
 * the other per-user mounts show as a user process sees them, not as the "lkl" kproc / endpoint of the SYSTEM area (the kernel's empty view) does.
 *
 * Host programs, through elfldr (ps5-payload-dev/elfldr socksrv.c on 127.0.0.1:9021): a `file:/path?args=...` line makes elfldr read the file itself and spawn it with argv[0] = the
 * file's name and argv[1..] = the decoded, space-split `args` (backslash escapes, at most 255); without `pipe=0` it dup2s the connection onto the program's stdout AND stderr (one merged
 * stream) and closes its own end, so the program's output arrives on our socket and its end is EOF.  What elfldr does not give: the environment (elfldr_spawn has no envp), argv[0],
 * empty arguments, stdin, a pid, and the EXIT STATUS (elfldr ignores SIGCHLD, so nothing reaps or reports it; EVFILT_PROC NOTE_EXIT carries it only if registered before the exit, a race
 * for short programs, and the core's kq adapter has no such filter).  Status is therefore reported as 0, stdout and stderr arrive merged as stdout, and a program that closes its stdout
 * early looks ended.  The request line is limited to 1023 bytes by socksrv.c (payload_readuri); a longer one is E2BIG.  Nothing can kill a running program from here: closing the handle
 * only drops our end of the socket.
 * Nothing waits inside the host for elfldr: the connection is non-blocking and start hands over only what the socket takes, so a loader that is stuck leaves the
 * guest's execve in a killable wait with a no-progress limit (binfmt_host).
 * A payload that is the guest's own file (not on the host's tree; binfmt_host recognises it by its Sony `*.sprx` DT_NEEDED entries) has no host path: its bytes are sent as elfldr's raw
 * ELF format instead (LKL_HEXEC_CAP_IMAGE).  elfldr then uses argv[0] "payload.elf" and no arguments; output and end are relayed the same way.
 */
#include <stddef.h>
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_host_backend.h"
#include "lkl_host_fs.h"
#include "lkl_host_exec.h"
#include "hf_dirstream.h"
#include "lkl_blk_gate.h"
#include "lkl_hexec_probe.h"
#include "ps5_fw.h"
#include "ps5_hostfs.h"
#include "ps5_hostview.h"

typedef lkl_u8 u8;
typedef lkl_u16 u16;
typedef lkl_u32 u32;
typedef lkl_u64 u64;
typedef lkl_s64 s64;

/* FreeBSD errno numbers (identical on the console). */
#define E_NOENT   2
#define E_IO      5
#define E_2BIG    7
#define E_NOMEM   12
#define E_INVAL   22
#define E_AGAIN   35
#define E_NOSYS   78

#define FB_AT_FDCWD       (-100)
#define FB_AT_SYMLINK_NOFOLLOW 0x200
#define FB_UIO_USER       0
#define FB_UIO_SYS        1
#define FB_UIO_READ       0
#define FB_UIO_WRITE      1
#define FB_O_RDONLY       0x0
#define FB_O_WRONLY       0x1
#define FB_O_RDWR         0x2
#define FB_O_APPEND       0x8
#define FB_O_CREAT        0x200
#define FB_O_TRUNC        0x400
#define FB_O_EXCL         0x800
#define FB_O_DIRECTORY    0x20000
#define FB_O_DIRECT       0x10000
#define FB_SOCK_NONBLOCK  0x20000000
#define FB_ENOTCONN       57
#define FB_EINPROGRESS    36
#define FB_NDF_ONLY_PNBUF 0xffffffdfu            /* ~NDF_NO_FREE_PNBUF: sys_readlink's NDFREE argument (esi = 0xffffffdf) */
#define FB_MSG_DONTWAIT   0x80
#define FB_MSG_NOSIGNAL   0x20000
#define FB_AF_INET        2
#define FB_SOCK_STREAM    1
#define M_WAITOK_FLAG     0x2
#define UIO_BYTES         160
#define IOV_MAX_HF        32
#define ND_BYTES          0x200                  /* sys_readlink's nameidata lives in 0xe8 bytes of its frame; ours has headroom */

/* ---- raw Sony entries ------------------------------------------------------------------------------------------------------------------------------------- */
struct ps5_hfs_raw {
    int (*statat)(void *td, int flag, int fd, const char *path, int seg, void *sb, void *hook);
    int (*getdirentries)(void *td, int fd, char *buf, u32 count, long *basep, long *resid, int seg);
    int (*mkdirat)(void *td, int fd, const char *path, int seg, int mode);
    int (*unlinkat)(void *td, int fd, const char *path, int seg, u64 oldinum);
    int (*rmdirat)(void *td, int fd, const char *path, int seg);
    int (*renameat)(void *td, int oldfd, const char *old, int newfd, const char *new, int seg);
    void (*ndinit_all)(void *nd, int op, long flags, int seg, const char *path, int dirfd, void *startdir, void *rights, void *td);
    int (*namei)(void *nd);
    void (*ndfree)(void *nd, u32 flags);
    void (*vput)(void *vp);
    int (*vop_readlink_apv)(void *vop, void *args);
    void *readlink_desc;
    u32 off_vtype, off_vop, off_nivp, nd_flags, vlnk;
};
static struct ps5_hfs_raw raw;

static u64 hf_text;                                  /* the kernel text base, for printing a vnode operations vector as an offset */

void ps5_hostfs_bind(const struct ps5_bases *b)
{
    hf_text = b->text;
    raw.statat = (int (*)(void *, int, int, const char *, int, void *, void *))ps5_fw_text(PS5_FW_PS5_FUNC_HOSTFS_KERN_STATAT, b);
    raw.getdirentries = (int (*)(void *, int, char *, u32, long *, long *, int))ps5_fw_text(PS5_FW_PS5_FUNC_HOSTFS_KERN_GETDIRENTRIES, b);
    raw.mkdirat = (int (*)(void *, int, const char *, int, int))ps5_fw_text(PS5_FW_PS5_FUNC_HOSTFS_KERN_MKDIRAT, b);
    raw.unlinkat = (int (*)(void *, int, const char *, int, u64))ps5_fw_text(PS5_FW_PS5_FUNC_HOSTFS_KERN_UNLINKAT, b);
    raw.rmdirat = (int (*)(void *, int, const char *, int))ps5_fw_text(PS5_FW_PS5_FUNC_HOSTFS_KERN_RMDIRAT, b);
    raw.renameat = (int (*)(void *, int, const char *, int, const char *, int))ps5_fw_text(PS5_FW_PS5_FUNC_HOSTFS_KERN_RENAMEAT, b);
    raw.ndinit_all = (void (*)(void *, int, long, int, const char *, int, void *, void *, void *))ps5_fw_text(PS5_FW_LOADER_NDINIT, b);
    raw.namei = (int (*)(void *))ps5_fw_text(PS5_FW_PS5_FUNC_HOSTFS_NAMEI, b);
    raw.ndfree = (void (*)(void *, u32))ps5_fw_text(PS5_FW_LOADER_NDFREE, b);
    raw.vput = (void (*)(void *))ps5_fw_text(PS5_FW_PS5_FUNC_VN_VPUT_HOSTFS, b);
    raw.vop_readlink_apv = (int (*)(void *, void *))ps5_fw_text(PS5_FW_PS5_FUNC_HOSTFS_VOP_READLINK_APV, b);
    raw.readlink_desc = (void *)ps5_fw_text(PS5_FW_PS5_DATA_HOSTFS_VOP_READLINK_DESC, b);
    raw.off_vtype = (u32)ps5_fw(PS5_FW_INLINE_STRUCT_VNODE_V_TYPE);
    raw.off_vop = (u32)ps5_fw(PS5_FW_HELPERS_VNODE_V_OP);
    raw.off_nivp = (u32)ps5_fw(PS5_FW_INLINE_STRUCT_NAMEIDATA_NI_VP);
    raw.nd_flags = (u32)ps5_fw(PS5_FW_PS5_CONST_HOSTFS_READLINK_ND_FLAGS);
    raw.vlnk = (u32)ps5_fw(PS5_FW_PS5_CONST_HOSTFS_VLNK);
}

static long td_rv0(void *td) { return *(volatile long *)((char *)td + kab->thread_td_retval); }

/* A failing call of the file tree, to the core log (read by the collector as "ps5: hostfs: ..."): the stage, Sony's errno (or the value that made it fail) and the kernel path, so the
 * first failure of each kind is attributable.  Not found (2) is routine and silent; each (stage, value, path) is written once and at most NOTE_MAX lines in all, so a listing that fails
 * repeatedly cannot flood the ring.  No lock of the core or of Sony's is held by the calls that reach it (the host call runs sleepable on the caller's thread). */
extern int lkl_printf(const char *fmt, ...);
#define NOTE_MAX 48
static u64 note_seen[NOTE_MAX];
static u32 note_n, note_lock;

static int hf_fresh(const char *stage, int e, const char *path)
{
    u64 h = 14695981039346656037ull ^ (u64)(unsigned)e;
    u32 i;
    int fresh = 1;

    if (e == E_NOENT)
        return 0;
    for (i = 0; stage[i]; i++)
        h = (h ^ (u8)stage[i]) * 1099511628211ull;
    for (i = 0; path[i]; i++)
        h = (h ^ (u8)path[i]) * 1099511628211ull;
    while (__atomic_exchange_n(&note_lock, 1, __ATOMIC_ACQUIRE))
        ;
    for (i = 0; i < note_n; i++)
        if (note_seen[i] == h)
            fresh = 0;
    if (fresh && note_n < NOTE_MAX)
        note_seen[note_n++] = h;
    else
        fresh = 0;
    __atomic_store_n(&note_lock, 0, __ATOMIC_RELEASE);
    return fresh;
}

static void hf_note(const char *stage, int e, const char *path)
{
    if (hf_fresh(stage, e, path))
        lkl_printf("ps5: hostfs: %s: %d, path %s\n", stage, e, path);
}

/* ---- the file tree ---------------------------------------------------------------------------------------------------------------------------------------- */

struct fb_stat11 {                              /* struct stat of FreeBSD 11 / Sony's kernel, 120 bytes */
    u32 st_dev, st_ino;
    u16 st_mode, st_nlink;
    u32 st_uid, st_gid, st_rdev;
    s64 atim[2], mtim[2], ctim[2];
    s64 st_size, st_blocks;
    u32 st_blksize, st_flags, st_gen;
    int st_lspare;
    s64 birthtim[2];
};
_Static_assert(sizeof(struct fb_stat11) == 120, "struct stat");
_Static_assert(__builtin_offsetof(struct fb_stat11, st_size) == 0x48 && __builtin_offsetof(struct fb_stat11, st_blksize) == 0x58 &&
               __builtin_offsetof(struct fb_stat11, mtim) == 0x28 && __builtin_offsetof(struct fb_stat11, st_rdev) == 0x14, "vn_stat stores");

static int hf_stat(void *td, const char *path, struct lkl_hfs_stat *o)
{
    struct fb_stat11 sb;
    int e;

    if (raw.statat == NULL)
        return E_NOSYS;
    lkl_zero(&sb, sizeof(sb));
    e = raw.statat(td, FB_AT_SYMLINK_NOFOLLOW, FB_AT_FDCWD, path, FB_UIO_SYS, &sb, NULL);
    if (e) {
        hf_note("statat", e, path);
        return e;
    }
    lkl_zero(o, sizeof(*o));
    o->ino = sb.st_ino;
    o->size = (u64)sb.st_size;
    o->blocks = (u64)sb.st_blocks;
    o->rdev = sb.st_rdev;
    o->dev = sb.st_dev;
    o->mode = sb.st_mode;
    o->nlink = sb.st_nlink;
    o->uid = sb.st_uid;
    o->gid = sb.st_gid;
    o->blksize = sb.st_blksize;
    o->atime_sec = sb.atim[0];
    o->atime_nsec = (u32)sb.atim[1];
    o->mtime_sec = sb.mtim[0];
    o->mtime_nsec = (u32)sb.mtim[1];
    o->ctime_sec = sb.ctim[0];
    o->ctime_nsec = (u32)sb.ctim[1];
    return 0;
}

static int hf_oflags(u32 f)
{
    int fl;

    switch (f & LKL_HFS_O_ACCMODE) {
    case LKL_HFS_O_WRONLY: fl = FB_O_WRONLY; break;
    case LKL_HFS_O_RDWR: fl = FB_O_RDWR; break;
    default: fl = FB_O_RDONLY; break;
    }
    if (f & LKL_HFS_O_CREAT) fl |= FB_O_CREAT;
    if (f & LKL_HFS_O_EXCL) fl |= FB_O_EXCL;
    if (f & LKL_HFS_O_TRUNC) fl |= FB_O_TRUNC;
    if (f & LKL_HFS_O_APPEND) fl |= FB_O_APPEND;
    return fl;
}

static int hf_open_fd(void *td, const char *path, int fl, int mode, int *fdp)
{
    int e = lki->kern_openat(td, FB_AT_FDCWD, path, FB_UIO_SYS, fl, mode);

    if (e)
        hf_note("openat", e, path);

    if (e == 0)
        *fdp = (int)td_rv0(td);
    return e;
}

static int hf_open(void *td, const char *path, u32 flags, u32 mode)
{
    int fd, e = hf_open_fd(td, path, hf_oflags(flags), (int)(mode & 07777), &fd);

    if (e == 0)
        (void)lki->kern_close(td, fd);
    return e;
}

/* A struct uio over kernel iovecs through the kabi layout (core/dev/dev_blk_file.c does the same). */
static void uio_build(u8 *uio, struct lkl_hfs_iovec *iov, u32 cnt, u64 off, u64 resid, int rw, void *td)
{
    lkl_zero(uio, UIO_BYTES);
    *(void **)(uio + kab->uio_uio_iov) = iov;
    *(int *)(uio + kab->uio_uio_iovcnt) = (int)cnt;
    *(s64 *)(uio + kab->uio_uio_offset) = (s64)off;
    *(s64 *)(uio + kab->uio_uio_resid) = (s64)resid;
    *(int *)(uio + kab->uio_uio_segflg) = FB_UIO_SYS;
    *(int *)(uio + kab->uio_uio_rw) = rw;
    *(void **)(uio + kab->uio_uio_td) = td;
}

static int hf_xfer(void *td, const char *path, u64 off, const struct lkl_hfs_iovec *iov, u32 cnt, u64 *done, int write)
{
    struct lkl_hfs_iovec v[IOV_MAX_HF];
    u8 uio[UIO_BYTES];
    struct lkl_blk_gate_io io;
    u64 want = 0;
    u32 i;
    int fd, e;

    *done = 0;
    if (cnt == 0 || cnt > IOV_MAX_HF)
        return E_INVAL;
    for (i = 0; i < cnt; i++) {
        v[i] = iov[i];
        want += iov[i].len;
    }
    /* O_DIRECT, or BFS keeps every block read here in its buffer cache.  The transfer goes through the disk gate, which bounds what host I/O may wire at once. */
    e = hf_open_fd(td, path, (write ? FB_O_WRONLY : FB_O_RDONLY) | FB_O_DIRECT, 0, &fd);
    if (e)
        return e;
    uio_build(uio, v, cnt, off, want, write ? FB_UIO_WRITE : FB_UIO_READ, td);
    lkl_blk_gate_io_begin(&io, off, want, write);
    e = write ? lki->kern_pwritev(td, fd, uio, (s64)off) : lki->kern_preadv(td, fd, uio, (s64)off);
    lkl_blk_gate_io_end(&io);
    *done = want - (u64)*(s64 *)(uio + kab->uio_uio_resid);
    (void)lki->kern_close(td, fd);
    return e;
}

static int hf_read(void *td, const char *p, u64 o, const struct lkl_hfs_iovec *v, u32 n, u64 *d) { return hf_xfer(td, p, o, v, n, d, 0); }
static int hf_write(void *td, const char *p, u64 o, const struct lkl_hfs_iovec *v, u32 n, u64 *d) { return hf_xfer(td, p, o, v, n, d, 1); }

static int hf_truncate(void *td, const char *path, u64 len)
{
    int fd, e;

    if (lki->kern_ftruncate == NULL)
        return E_NOSYS;
    e = hf_open_fd(td, path, FB_O_WRONLY, 0, &fd);
    if (e)
        return e;
    e = lki->kern_ftruncate(td, fd, (s64)len);
    (void)lki->kern_close(td, fd);
    return e;
}

/* A file or directory: BFS has a write's data on the SSD when pwritev returns, but not necessarily the new size or name. */
static int hf_fsync(void *td, const char *path)
{
    int fd, e;

    e = hf_open_fd(td, path, FB_O_RDONLY, 0, &fd);
    if (e)
        return e;
    e = lki->kern_fsync(td, fd, 1);
    (void)lki->kern_close(td, fd);
    return e;
}

static int hf_mkdir(void *td, const char *p, u32 mode)
{
    return raw.mkdirat == NULL ? E_NOSYS : raw.mkdirat(td, FB_AT_FDCWD, p, FB_UIO_SYS, (int)(mode & 07777));
}
static int hf_rmdir(void *td, const char *p) { return raw.rmdirat == NULL ? E_NOSYS : raw.rmdirat(td, FB_AT_FDCWD, p, FB_UIO_SYS); }
static int hf_unlink(void *td, const char *p) { return raw.unlinkat == NULL ? E_NOSYS : raw.unlinkat(td, FB_AT_FDCWD, p, FB_UIO_SYS, 0); }
static int hf_rename(void *td, const char *a, const char *b)
{
    return raw.renameat == NULL ? E_NOSYS : raw.renameat(td, FB_AT_FDCWD, a, FB_AT_FDCWD, b, FB_UIO_SYS);
}

/* Sony's BFS (the filesystem of /user and the console's data, sys/fs/bfs) refuses a directory read of less than 64 KiB: its VOP_READDIR (0x76def0 on 10.60, vector at the BFS
 * vnops table) answers EINVAL when uio_resid < 0x10000 (and when the offset is negative; with a_ncookies set it is EOPNOTSUPP), whatever the directory holds.  The read therefore
 * asks for 64 KiB first.  Other filesystems take it too; a filesystem that answers EINVAL to that is asked for less in turn (UFS-family readdir takes any multiple of its block). */
#define HF_DIRBUF 65536

/* The request sizes tried in turn when a filesystem's readdir answers EINVAL to the larger one; the buffer is HF_DIRBUF. */
static const u32 hf_dircounts[] = { HF_DIRBUF, 16384, 4096, 512 };
#define HF_NCOUNTS (sizeof(hf_dircounts) / sizeof(hf_dircounts[0]))

/* A refused getdirentries: the request size that was refused (the retry below asks for less) and what the descriptor is, read from its struct file / vnode / mount (struct file's
 * f_type, f_flag, f_offset and f_vnode; the vnode's v_type, v_op, v_mount; the mount's mnt_flag), so the filesystem that refuses is identifiable: v_op is printed as an offset into
 * the kernel text (the vnode operations vector of that filesystem is a fixed object of the image). */
static void hf_note_fd(void *td, int fd, const char *path, u32 count)
{
    u64 rights[8];
    void *fp = NULL, *vp, *mp = NULL;
    u64 vop = 0, mflag = 0;
    u32 vtype = 0;

    if (!hf_fresh("readdir: getdirentries refused, count", (int)count, path))
        return;
    if (lki->cap_rights_init_ == NULL || lki->fget == NULL || lki->fdrop == NULL) {
        lkl_printf("ps5: hostfs: readdir: getdirentries refused: count %u (no fget), path %s\n", count, path);
        return;
    }
    (void)lki->cap_rights_init_(0, rights, 0ull);
    if (lki->fget(td, fd, rights, &fp) != 0 || fp == NULL) {
        lkl_printf("ps5: hostfs: readdir: getdirentries refused: count %u, descriptor %d not found, path %s\n", count, fd, path);
        return;
    }
    vp = *(void **)((char *)fp + ps5_fw(PS5_FW_PS5_OFF_FILE_F_VNODE));
    if ((u64)vp >= 0xffff800000000000ull) {
        vtype = *(u32 *)((char *)vp + raw.off_vtype);
        vop = *(u64 *)((char *)vp + raw.off_vop);
        mp = *(void **)((char *)vp + ps5_fw(PS5_FW_PS5_OFF_VNODE_V_MOUNT));
        if ((u64)mp >= 0xffff800000000000ull)
            mflag = *(u64 *)((char *)mp + ps5_fw(PS5_FW_PS5_OFF_MOUNT_MNT_FLAG));
    }
    lkl_printf("ps5: hostfs: readdir: getdirentries refused: count %u, f_type %u, f_flag %x, f_offset %lld, f_vnode %p, v_type %u, v_op text+%llx, v_mount %p, mnt_flag %llx, path %s\n",
               count, (u32)*(u16 *)((char *)fp + ps5_fw(PS5_FW_PS5_OFF_FILE_F_TYPE)), *(u32 *)((char *)fp + ps5_fw(PS5_FW_PS5_OFF_FILE_F_FLAG)),
               *(s64 *)((char *)fp + ps5_fw(PS5_FW_PS5_OFF_FILE_F_OFFSET)), vp, vtype, vop - hf_text, mp, mflag, path);
    (void)lki->fdrop(fp, td);
}

/* One read of the open directory: the next chunk of dirents.  The descriptor's offset is the stream position (getdirentries advances it by the filesystem's own cookies, so entries are
 * neither repeated nor skipped however large the directory). */
static int hfd_open(void *td, const char *path, int *fd)
{
    if (raw.getdirentries == NULL)
        return E_NOSYS;
    return hf_open_fd(td, path, FB_O_RDONLY | FB_O_DIRECTORY, 0, fd);
}

static int hfd_read(void *td, const char *path, int fd, char *buf, int *got, lkl_s64 *at)
{
    u32 ci = 0;

    for (;;) {
        long base = 0;
        int e = raw.getdirentries(td, fd, buf, hf_dircounts[ci], &base, NULL, FB_UIO_SYS);

        if (e == E_INVAL && ci + 1 < HF_NCOUNTS) {      /* a filesystem's readdir may refuse the big request: ask for less (the descriptor's offset did not move) */
            hf_note_fd(td, fd, path, hf_dircounts[ci]);
            ci++;
            continue;
        }
        if (e) {
            hf_note_fd(td, fd, path, hf_dircounts[ci]);
            return e;
        }
        *got = (int)td_rv0(td);
        *at = base;
        return 0;
    }
}

/* The position of a directory stream is its descriptor's offset (the filesystem's own cookie, which getdirentries gave as the chunk's base). */
static int hfd_seek(void *td, int fd, lkl_s64 off)
{
    void *fp = NULL;
    int e = lki->fget(td, fd, NULL, &fp);

    if (e)
        return e;
    *(s64 *)((char *)fp + ps5_fw(PS5_FW_PS5_OFF_FILE_F_OFFSET)) = off;
    (void)lki->fdrop(fp, td);
    return 0;
}

static void hfd_close(void *td, int fd) { (void)lki->kern_close(td, fd); }
static void *hfd_alloc(u32 n) { return lki->malloc(n, lki->m_lkl, M_WAITOK_FLAG); }
static void hfd_release(void *p) { lki->free(p, lki->m_lkl); }

static const struct hfds_ops hf_dirops = { hfd_open, hfd_read, hfd_seek, hfd_close, hfd_alloc, hfd_release };
static struct hfds hf_dirs;

static int hf_readdir(void *td, const char *path, u64 first, void *out, u32 len, u32 *count, u32 *used, u32 *eof)
{
    int e = hfds_readdir(&hf_dirs, &hf_dirops, td, path, first, out, len, count, used, eof);

    if (e)
        hf_note("readdir", e, path);
    return e;
}

static int hf_readlink(void *td, const char *path, char *buf, u32 len, u32 *outlen)
{
    u64 nd_storage[ND_BYTES / 8];
    char *nd = (char *)nd_storage;
    struct lkl_hfs_iovec iov;
    u8 uio[UIO_BYTES];
    u64 args[4];
    void *vp;
    int e;

    if (raw.ndinit_all == NULL || raw.namei == NULL || raw.ndfree == NULL || raw.vput == NULL || raw.vop_readlink_apv == NULL || raw.readlink_desc == NULL)
        return E_NOSYS;
    if (len == 0)
        return E_INVAL;
    lkl_zero(nd, ND_BYTES);
    raw.ndinit_all(nd, 0 /* LOOKUP */, (long)raw.nd_flags, FB_UIO_SYS, path, FB_AT_FDCWD, NULL, NULL, td);
    e = raw.namei(nd);
    if (e) {
        hf_note("readlink: namei", e, path);
        return e;                               /* namei released everything on failure, as in sys_readlink */
    }
    raw.ndfree(nd, FB_NDF_ONLY_PNBUF);
    vp = *(void **)(nd + raw.off_nivp);
    if (*(u32 *)((char *)vp + raw.off_vtype) != raw.vlnk) {
        hf_note("readlink: not a symlink, v_type", (int)*(u32 *)((char *)vp + raw.off_vtype), path);
        e = E_INVAL;
    } else {
        iov.base = buf;
        iov.len = len;
        uio_build(uio, &iov, 1, 0, len, FB_UIO_READ, td);
        args[0] = (u64)raw.readlink_desc;                                   /* a_gen.a_desc */
        args[1] = (u64)vp;                                                  /* a_vp */
        args[2] = (u64)uio;                                                 /* a_uio */
        args[3] = *(u64 *)((char *)td + kab->thread_td_ucred);              /* a_cred = td->td_ucred */
        e = raw.vop_readlink_apv(*(void **)((char *)vp + raw.off_vop), args);
        if (e == 0)
            *outlen = (u32)(len - (u64)*(s64 *)(uio + kab->uio_uio_resid));
    }
    raw.vput(vp);
    return e;
}

/* Every operation of the table runs between enter and leave of the user's view.  EAGAIN when Sony's list lock was busy (innerhostfs waits and retries). */
#define VIEWED(name, params, args)                                                                                                                      \
    static int v_##name params                                                                                                                          \
    {                                                                                                                                                   \
        struct ps5_hv_token t;                                                                                                                          \
        int e = ps5_hostview_enter(td, &t);                                                                                                             \
                                                                                                                                                        \
        if (e)                                                                                                                                          \
            return e;                                                                                                                                   \
        e = hf_##name args;                                                                                                                             \
        ps5_hostview_leave(td, &t);                                                                                                                     \
        return e;                                                                                                                                       \
    }

VIEWED(stat, (void *td, const char *p, struct lkl_hfs_stat *o), (td, p, o))
VIEWED(readdir, (void *td, const char *p, u64 first, void *out, u32 len, u32 *count, u32 *used, u32 *eof), (td, p, first, out, len, count, used, eof))
VIEWED(open, (void *td, const char *p, u32 flags, u32 mode), (td, p, flags, mode))
VIEWED(read, (void *td, const char *p, u64 o, const struct lkl_hfs_iovec *v, u32 n, u64 *d), (td, p, o, v, n, d))
VIEWED(write, (void *td, const char *p, u64 o, const struct lkl_hfs_iovec *v, u32 n, u64 *d), (td, p, o, v, n, d))
VIEWED(truncate, (void *td, const char *p, u64 len), (td, p, len))
VIEWED(mkdir, (void *td, const char *p, u32 mode), (td, p, mode))
VIEWED(rmdir, (void *td, const char *p), (td, p))
VIEWED(unlink, (void *td, const char *p), (td, p))
VIEWED(rename, (void *td, const char *a, const char *b), (td, a, b))
VIEWED(readlink, (void *td, const char *p, char *buf, u32 len, u32 *outlen), (td, p, buf, len, outlen))
VIEWED(fsync, (void *td, const char *p), (td, p))

const struct lkl_host_fs_ops lkl_ps5_host_fs_ops = {
    .caps = LKL_HFS_CAP_WRITE,
    .stat = v_stat,
    .readdir = v_readdir,
    .open = v_open,
    .read = v_read,
    .write = v_write,
    .truncate = v_truncate,
    .mkdir = v_mkdir,
    .rmdir = v_rmdir,
    .unlink = v_unlink,
    .rename = v_rename,
    .symlink = NULL,                    /* see the header comment: Sony's kern_symlinkat takes user-space strings only */
    .readlink = v_readlink,
    .fsync = v_fsync,
};

/* ---- host programs ---------------------------------------------------------------------------------------------------------------------------------------- */

#define ELFLDR_PORT   9021
#define URI_MAX       1023u                 /* socksrv.c payload_readuri reads at most PATH_MAX (1024) bytes up to the newline */
#define MAX_ARGS      255u
#define MAX_PROGS     8
#define IMAGE_CHUNK   (256u * 1024u)

struct fb_sockaddr_in { u8 len, family; u16 port; u32 addr; u8 zero[8]; };
struct fb_iovec { void *base; unsigned long len; };
_Static_assert(sizeof(struct fb_sockaddr_in) == 16, "FreeBSD struct sockaddr_in");

struct prog {
    u64 handle;                         /* nonzero while in use */
    void *fp;                           /* our reference on the socket's struct file (the descriptor is closed) */
    void *so;                           /* its socket */
    u64 sent;                           /* bytes of the request or image the socket has taken */
    int ended;
};
static struct prog progs[MAX_PROGS];
static u32 prog_gen;
static u32 prog_lock;

static void plock(void) { while (__atomic_exchange_n(&prog_lock, 1, __ATOMIC_ACQUIRE)) ; }
static void punlock(void) { __atomic_store_n(&prog_lock, 0, __ATOMIC_RELEASE); }

static int ph_probe(const lkl_u8 *hdr, lkl_u32 len) { return lkl_hexec_probe_ps5(hdr, len); }
static int ph_probe_dyn(const lkl_u8 *hdr, lkl_u32 len, const char *needed, lkl_u32 needed_len) { return lkl_hexec_probe_ps5_dyn(hdr, len, needed, needed_len); }

/* Append @n bytes of @s to the request, percent-encoded (everything but A-Za-z0-9-._~ and, for a path, '/'); returns 0 or E_2BIG. */
static int put_enc(char *out, u32 *pos, u32 cap, const char *s, u32 n, int keep_slash)
{
    static const char hex[] = "0123456789ABCDEF";
    u32 i;

    for (i = 0; i < n; i++) {
        u8 c = (u8)s[i];
        int plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~' || (keep_slash && c == '/');

        if (plain) {
            if (*pos + 1 > cap)
                return E_2BIG;
            out[(*pos)++] = (char)c;
        } else {
            if (*pos + 3 > cap)
                return E_2BIG;
            out[(*pos)++] = '%';
            out[(*pos)++] = hex[c >> 4];
            out[(*pos)++] = hex[c & 15];
        }
    }
    return 0;
}

/* "file:" PATH "?args=" a1 SP a2 ... "\n".  An argument's space and backslash are backslash-escaped for socksrv's args_split, then the whole value is percent-encoded
 * for uri_decode.  argv[0] is not sent: elfldr makes it the file's name.  Empty arguments cannot be represented (args_split drops them). */
static int build_request(char *out, u32 *lenp, const struct lkl_hexec_start *s)
{
    u32 pos = 0, a, i;
    int e;
    const char *p = s->args;
    const char *end = s->args + s->args_len;
    u32 sent = 0;

    static const char scheme[] = "file:";
    for (i = 0; i + 1 < sizeof(scheme); i++)
        out[pos++] = scheme[i];
    for (i = 0; s->path[i]; i++)
        ;
    e = put_enc(out, &pos, URI_MAX, s->path, i, 1);
    if (e)
        return e;
    for (a = 0; a < s->argc && p < end; a++) {
        u32 n = 0;
        const char *q;

        while (p + n < end && p[n])
            n++;
        q = p;
        p += n + 1;
        if (a == 0 || n == 0)
            continue;                           /* argv[0]; an empty argument */
        if (sent == MAX_ARGS)
            return E_2BIG;
        if (sent == 0) {
            static const char key[] = "?args=";
            for (i = 0; i + 1 < sizeof(key); i++) {
                if (pos >= URI_MAX)
                    return E_2BIG;
                out[pos++] = key[i];
            }
        } else {
            e = put_enc(out, &pos, URI_MAX, " ", 1, 0);                 /* the separator, encoded as %20 */
            if (e)
                return e;
        }
        for (i = 0; i < n; i++) {
            char c = q[i];

            if (c == ' ' || c == '\\') {
                e = put_enc(out, &pos, URI_MAX, "\\", 1, 0);
                if (e)
                    return e;
            }
            e = put_enc(out, &pos, URI_MAX, &c, 1, 0);
            if (e)
                return e;
        }
        sent++;
    }
    if (pos + 1 > URI_MAX + 1)
        return E_2BIG;
    out[pos++] = '\n';
    *lenp = pos;
    return 0;
}

/* The uio of a one-buffer socket transfer. */
static void sock_uio(u8 *uio, struct fb_iovec *iov, u64 n, int rw, void *td)
{
    lkl_zero(uio, UIO_BYTES);
    *(void **)(uio + kab->uio_uio_iov) = iov;
    *(int *)(uio + kab->uio_uio_iovcnt) = 1;
    *(s64 *)(uio + kab->uio_uio_resid) = (s64)n;
    *(int *)(uio + kab->uio_uio_segflg) = FB_UIO_SYS;
    *(int *)(uio + kab->uio_uio_rw) = rw;
    *(void **)(uio + kab->uio_uio_td) = td;
}

static struct prog *find(u64 handle)
{
    struct prog *p;

    if ((handle & 0xff) == 0 || (handle & 0xff) > MAX_PROGS)
        return NULL;
    p = &progs[(handle & 0xff) - 1];
    return p->handle == handle ? p : NULL;
}

/* Non-blocking: what elfldr's program has written so far, or its end (the socket's EOF). */
static int ph_poll(void *td, lkl_u64 handle, struct lkl_hexec_poll *pl)
{
    struct prog *p;
    struct fb_iovec iov;
    u8 uio[UIO_BYTES];
    int flags = FB_MSG_DONTWAIT, e;
    u64 resid;

    pl->out_len = 0;
    pl->state = LKL_HEXEC_ST_RUNNING;
    pl->status = 0;
    p = find(handle);
    if (p == NULL)
        return E_INVAL;
    if (p->ended || pl->cap == 0) {
        pl->state = p->ended ? LKL_HEXEC_ST_EXITED : LKL_HEXEC_ST_RUNNING;
        return 0;
    }
    iov.base = pl->out;
    iov.len = pl->cap;
    sock_uio(uio, &iov, pl->cap, FB_UIO_READ, td);
    e = lki->soreceive(p->so, NULL, uio, NULL, NULL, &flags);
    if (e == E_AGAIN)
        return 0;                               /* EWOULDBLOCK: nothing yet */
    if (e)
        return e;
    resid = (u64)*(s64 *)(uio + kab->uio_uio_resid);
    if (resid == pl->cap) {                     /* a read of nothing from a stream socket: the program's end */
        p->ended = 1;
        pl->state = LKL_HEXEC_ST_EXITED;
        return 0;
    }
    pl->out_len = (u32)(pl->cap - resid);
    pl->stream = LKL_HEXEC_STREAM_OUT;          /* elfldr dup2s one socket onto stdout and stderr */
    return 0;
}

static int ph_close(void *td, lkl_u64 handle)
{
    struct prog *p;
    void *fp;

    plock();
    p = find(handle);
    if (p == NULL) {
        punlock();
        return E_INVAL;
    }
    fp = p->fp;
    p->fp = NULL;
    p->handle = 0;
    punlock();
    (void)lki->fdrop(fp, td);                   /* drops our end; elfldr's program is not killed (nothing here can) */
    return 0;
}

/* A new connection to elfldr in a free slot.  Nothing here waits: the socket is non-blocking and the descriptor is dropped at once, keeping the file. */
static int ph_connect(void *td, struct prog **out)
{
    struct fb_sockaddr_in sa;
    struct prog *p = NULL;
    void *fp = NULL;
    u32 i;
    int sock, e;

    plock();
    for (i = 0; i < MAX_PROGS; i++)
        if (progs[i].handle == 0) {
            p = &progs[i];
            p->handle = ~0ull;                  /* reserved */
            break;
        }
    punlock();
    if (p == NULL)
        return E_AGAIN;
    e = lki->kern_socket(td, FB_AF_INET, FB_SOCK_STREAM | FB_SOCK_NONBLOCK, 0);
    if (e)
        goto fail;
    sock = (int)td_rv0(td);
    lkl_zero(&sa, sizeof(sa));
    sa.len = sizeof(sa);
    sa.family = FB_AF_INET;
    sa.port = (u16)(((ELFLDR_PORT & 0xff) << 8) | (ELFLDR_PORT >> 8));
    sa.addr = 0x0100007fu;                      /* 127.0.0.1, network order on a little-endian host */
    e = lki->kern_connectat(td, FB_AT_FDCWD, sock, &sa);
    if (e == 0 || e == FB_EINPROGRESS)
        e = lki->fget(td, sock, NULL, &fp);     /* keep the file, drop the descriptor: any thread may use it */
    (void)lki->kern_close(td, sock);
    if (e)
        goto fail;
    p->fp = fp;
    p->so = *(void **)((char *)fp + kab->file_f_data);
    p->sent = 0;
    p->ended = 0;
    plock();
    p->handle = (u64)(p - progs + 1) | ((u64)(++prog_gen) << 8);
    punlock();
    *out = p;
    return 0;
fail:
    p->handle = 0;
    return e;
}

/* Hand elfldr what its socket takes now.  EINPROGRESS: the rest waits (the caller comes back with *handle and decides how long it is worth waiting). */
static int ph_start(void *td, const struct lkl_hexec_start *s, lkl_u64 *handle, lkl_u64 *progress)
{
    char req[URI_MAX + 2];
    const char *data;
    u64 total;
    struct prog *p;
    u32 len = 0;
    int e;

    if (lki->kern_socket == NULL || lki->kern_connectat == NULL || lki->sosend == NULL || lki->fget == NULL || lki->soreceive == NULL)
        return E_NOSYS;
    if (s->path != NULL) {
        e = build_request(req, &len, s);
        if (e)
            return e;
        data = req;
        total = len;
    } else {
        /* The program is the guest's own file: elfldr's raw ELF format (the connection starts with 0x7f 'E' 'L' 'F'); it reads the ELF header, takes the size from the
         * section headers and spawns with argv[0] "payload.elf" and no arguments.  Stdout / stderr come back on this connection exactly as for a file: request. */
        if (s->image == NULL || s->image_len < 64)
            return E_INVAL;
        data = s->image;
        total = s->image_len;
    }
    if (*handle == 0) {
        e = ph_connect(td, &p);
        if (e)
            return e;
        *handle = p->handle;
    } else {
        p = find(*handle);
        if (p == NULL)
            return E_INVAL;
    }
    while (p->sent < total) {
        u64 n = total - p->sent;
        struct fb_iovec iov;
        u8 uio[UIO_BYTES];

        if (n > IMAGE_CHUNK)
            n = IMAGE_CHUNK;
        iov.base = (void *)(unsigned long)(data + p->sent);
        iov.len = n;
        sock_uio(uio, &iov, n, FB_UIO_WRITE, td);
        e = lki->sosend(p->so, NULL, uio, NULL, NULL, FB_MSG_DONTWAIT | FB_MSG_NOSIGNAL, td);
        p->sent += n - (u64)*(s64 *)(uio + kab->uio_uio_resid);
        if (e == E_AGAIN || (e == FB_ENOTCONN && p->sent == 0)) {       /* the buffer is full, or the connect has not finished */
            *progress = p->sent;
            return FB_EINPROGRESS;
        }
        if (e) {
            (void)ph_close(td, *handle);
            *handle = 0;
            return e;
        }
    }
    return 0;
}

const struct lkl_host_exec_ops lkl_ps5_host_exec_ops = {
    .caps = LKL_HEXEC_CAP_OUTPUT | LKL_HEXEC_CAP_IMAGE,
    .family = LKL_HEXEC_FAMILY_ELFLDR,
    .probe = ph_probe,
    .probe_dyn = ph_probe_dyn,
    .start = ph_start,
    .poll = ph_poll,
    .close = ph_close,
};
