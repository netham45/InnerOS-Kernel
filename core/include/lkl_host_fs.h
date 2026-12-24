/*
 * lkl_host_fs.h - the host file tree member of the host backend (lkl_host_backend.h `fs`): what innerhostfs (the guest's `mount -t innerhostfs`) asks of the
 * platform.  Every member is PATH based and stateless: it opens what it needs, does the one operation and closes again, so no host descriptor outlives a call and any
 * guest thread may call (a descriptor belongs to the process of the thread that opened it).
 *
 * Calling convention (every member): `td` is the calling thread (curthread, sleepable, no core lock held); `path` is an absolute NUL-terminated host path in kernel
 * memory that the core already confined to the controller's allowed root; the result is 0 or a positive host errno (FreeBSD numbering).  A member may be NULL: the
 * guest gets ENOSYS for that operation (a backend without `write`, `mkdir`, ... is a read-only view).
 *
 * The records below are the backend-neutral ABI (S_IFMT bits are the POSIX values on FreeBSD and Linux alike; open flags are LKL_HFS_O_*, not native).  They mirror
 * kernel/arch/lkl/include/uapi/asm/host_ops.h (struct lkl_host_fs_stat / lkl_host_fs_dirent); core/host/host_fs.c asserts that.
 */
#ifndef LKL_HOST_FS_H
#define LKL_HOST_FS_H

#include "lkl_core_abi.h"

#define LKL_HFS_O_RDONLY  0x0u
#define LKL_HFS_O_WRONLY  0x1u
#define LKL_HFS_O_RDWR    0x2u
#define LKL_HFS_O_ACCMODE 0x3u
#define LKL_HFS_O_CREAT   0x10u
#define LKL_HFS_O_EXCL    0x20u
#define LKL_HFS_O_TRUNC   0x40u
#define LKL_HFS_O_APPEND  0x80u

struct lkl_hfs_stat {                 /* lstat() of a path */
    lkl_u64 ino, size, blocks, rdev, dev;      /* blocks in 512-byte units */
    lkl_u32 mode, nlink, uid, gid, blksize, pad;
    lkl_s64 atime_sec, mtime_sec, ctime_sec;
    lkl_u32 atime_nsec, mtime_nsec, ctime_nsec, pad2;
};

/* One directory entry in a READDIR buffer: records are packed back to back, reclen is a multiple of 8 and covers the name and its NUL.  type is a DT_* value
 * (the POSIX/Linux numbers: DT_FIFO 1, DT_CHR 2, DT_DIR 4, DT_BLK 6, DT_REG 8, DT_LNK 10, DT_SOCK 12, 0 unknown). */
struct lkl_hfs_dirent {
    lkl_u64 ino;
    lkl_u32 reclen;
    lkl_u8  type, namlen;
    lkl_u16 pad;
    char    name[];
};

struct lkl_hfs_iovec { void *base; unsigned long len; };    /* a kernel buffer (a guest page) */

#define LKL_HFS_CAP_WRITE   0x1u      /* write, truncate, create/mkdir/unlink/rmdir/rename/symlink exist */

struct lkl_host_fs_ops {
    lkl_u32 caps;                     /* LKL_HFS_CAP_* */
    lkl_u32 pad;

    /* lstat(path): does not follow a final symlink. */
    int (*stat)(void *td, const char *path, struct lkl_hfs_stat *st);

    /* The entries of the directory `path`, "." and ".." left out, in the host's order, numbered from 0: store the entries numbered first, first+1, ... into buf (up to
     * len bytes; at least one fits or EINVAL), *count = entries stored, *used = bytes, *eof = 1 when the entry after the last stored does not exist.  Stateless:
     * the numbering is by position, so a directory that changes between calls can repeat or skip an entry (like any resumed readdir). */
    int (*readdir)(void *td, const char *path, lkl_u64 first, void *buf, lkl_u32 len, lkl_u32 *count, lkl_u32 *used, lkl_u32 *eof);

    /* open(path, flags, mode) then close: creation (CREAT/EXCL), truncation (TRUNC) and the open-time permission check.  mode is the POSIX permission bits. */
    int (*open)(void *td, const char *path, lkl_u32 flags, lkl_u32 mode);

    /* Positioned transfers over a vector of kernel buffers; *done = bytes moved (short at end of file; 0 at EOF for read). */
    int (*read)(void *td, const char *path, lkl_u64 off, const struct lkl_hfs_iovec *iov, lkl_u32 cnt, lkl_u64 *done);
    int (*write)(void *td, const char *path, lkl_u64 off, const struct lkl_hfs_iovec *iov, lkl_u32 cnt, lkl_u64 *done);
    int (*truncate)(void *td, const char *path, lkl_u64 len);

    int (*mkdir)(void *td, const char *path, lkl_u32 mode);
    int (*rmdir)(void *td, const char *path);
    int (*unlink)(void *td, const char *path);
    int (*rename)(void *td, const char *from, const char *to);
    int (*symlink)(void *td, const char *target, const char *path);   /* `path` is the new link, `target` its text */
    /* The link text of `path` into buf (no NUL); *outlen = its length (<= len; len means possibly truncated). */
    int (*readlink)(void *td, const char *path, char *buf, lkl_u32 len, lkl_u32 *outlen);
    /* The data and size of the file or directory `path` are durable when this returns. */
    int (*fsync)(void *td, const char *path);
};

#endif /* LKL_HOST_FS_H */
