/*
 * host_fs.c - the guest's host file tree and host programs (docs/HOST_FS.md) over the host backend (core/include/lkl_host_backend.h `fs` / `exec`).
 *
 * Two doors into one body, like host_ctl.c:
 *   - the guest kernel's host ops `host_fs` / `host_exec` (kernel/arch/lkl/kernel/hostfs.c, fs/innerhostfs, fs/binfmt_host.c): KERNEL pointers, results are negative
 *     LINUX errnos;
 *   - the control ops 0x180-0x1ff (LKL_CTL_HOST_FS_* / LKL_CTL_HOST_EXEC_*): the controller's view of the same backend, the confinement root of the guest's view, and
 *     the declaration of the loader family active this boot.
 *
 * What the core adds to the backend's members: the confinement (every path is absolute, has no ".." component and lies under the root the controller set; default
 * the whole host tree), errno translation, per-operation statistics, and the one-loader-family-per-boot rule of host programs.  Nothing here allocates or sleeps by
 * itself; a backend member runs on the calling thread and may sleep.
 */
#include <stddef.h>
#include "lkl_host.h"
#include "lkl_host_backend.h"
#include "lkl_host_fs.h"
#include "lkl_host_exec.h"
#include "uapi/asm/host_ops.h"
#include "host_fs.h"

/* FreeBSD (host) errno -> Linux errno, the table of core/dev/dev_errno.c kept here so this file has no link dependency on the device layer. */
static int hf_errno(int e)
{
    if (e < 0)
        return 4;                       /* ERESTART / EJUSTRETURN */
    if (e <= 34)
        return e == 11 ? 35 : e;        /* EDEADLK differs */
    switch (e) {
    case 35: return 11;                 /* EAGAIN */
    case 36: return 115;                /* EINPROGRESS */
    case 37: return 114;                /* EALREADY */
    case 38: return 88;                 /* ENOTSOCK */
    case 40: return 90;                 /* EMSGSIZE */
    case 45: return 95;                 /* EOPNOTSUPP */
    case 55: return 105;                /* ENOBUFS */
    case 60: return 110;                /* ETIMEDOUT */
    case 62: return 40;                 /* ELOOP */
    case 63: return 36;                 /* ENAMETOOLONG */
    case 66: return 39;                 /* ENOTEMPTY */
    case 69: return 122;                /* EDQUOT */
    case 70: return 116;                /* ESTALE */
    case 77: return 37;                 /* ENOLCK */
    case 78: return 38;                 /* ENOSYS */
    case 84: return 75;                 /* EOVERFLOW */
    case 85: return 125;                /* ECANCELED */
    case 86: return 84;                 /* EILSEQ */
    case 89: return 74;                 /* EBADMSG */
    case 93:
    case 94: return 1;                  /* ENOTCAPABLE / ECAPMODE */
    case 92: return 71;                 /* EPROTO */
    case 57: return 107;                /* ENOTCONN */
    case 61: return 111;                /* ECONNREFUSED */
    case 24: return 24;
    default: return 5;                  /* EIO */
    }
}

/* A host without the layer's own thread accessor (the unit tests of the entry layer) has no calling thread: NULL. */
__attribute__((weak)) void *lkl_host_curthread(void) { return NULL; }

#define HF_L_EPERM   1
#define HF_L_ENOENT  2
#define HF_L_EACCES  13
#define HF_L_EFAULT  14
#define HF_L_EBUSY   16
#define HF_L_EINVAL  22
#define HF_L_ENOSYS  38
#define HF_L_ENAMETOOLONG 36
#define HF_IMAGE_MAX (64ul << 20)   /* the largest program image a guest may hand over (binfmt_host reads the whole file) */
#define HF_PATH_MAX  1024u

_Static_assert(sizeof(struct lkl_hfs_stat) == sizeof(struct lkl_host_fs_stat), "stat record");
_Static_assert(__builtin_offsetof(struct lkl_hfs_stat, mode) == __builtin_offsetof(struct lkl_host_fs_stat, mode), "stat record");
_Static_assert(__builtin_offsetof(struct lkl_hfs_stat, mtime_sec) == __builtin_offsetof(struct lkl_host_fs_stat, mtime_sec), "stat record");
_Static_assert(__builtin_offsetof(struct lkl_hfs_stat, ctime_nsec) == __builtin_offsetof(struct lkl_host_fs_stat, ctime_nsec), "stat record");
_Static_assert(sizeof(struct lkl_hfs_dirent) == sizeof(struct lkl_host_fs_dirent), "dirent record");
_Static_assert(sizeof(struct lkl_hfs_iovec) == sizeof(struct lkl_host_iovec), "iovec");
_Static_assert(LKL_HFS_O_CREAT == LKL_HOST_FS_O_CREAT && LKL_HFS_O_EXCL == LKL_HOST_FS_O_EXCL && LKL_HFS_O_TRUNC == LKL_HOST_FS_O_TRUNC &&
               LKL_HFS_O_APPEND == LKL_HOST_FS_O_APPEND && LKL_HFS_O_RDWR == LKL_HOST_FS_O_RDWR, "open flags");

/* ---- statistics ---------------------------------------------------------------------------------------------------------------------------------------- */
static struct {
    lkl_u64 calls, errors, bytes_read, bytes_written;
    lkl_u64 xstarts, xrefused, xfailed, xexits;
} st;
static lkl_u32 active_family;           /* the loader family of this boot (atomic) */

#define ADD(p, v) __atomic_fetch_add(&(p), (v), __ATOMIC_RELAXED)
#define LOAD(p)   __atomic_load_n(&(p), __ATOMIC_RELAXED)

/* ---- confinement --------------------------------------------------------------------------------------------------------------------------------------- */
static char root_path[LKL_HOST_FS_ROOT_MAX] = "/";
static lkl_u32 root_len = 1;
static lkl_u32 root_lock;

static void root_enter(void) { while (__atomic_exchange_n(&root_lock, 1, __ATOMIC_ACQUIRE)) ; }
static void root_leave(void) { __atomic_store_n(&root_lock, 0, __ATOMIC_RELEASE); }

static lkl_u32 hf_strlen(const char *s) { lkl_u32 n = 0; while (s[n]) n++; return n; }

/* An absolute path with no "." / ".." / empty component other than a trailing one is what the guest sends; anything else is refused. */
static int path_shape_ok(const char *p, lkl_u32 *lenp)
{
    lkl_u32 i = 0, comp = 0;

    if (p == NULL || p[0] != '/')
        return HF_L_EINVAL;
    for (;; i++) {
        char c = p[i];

        if (i >= HF_PATH_MAX)
            return HF_L_ENAMETOOLONG;
        if (c == '/' || c == 0) {
            lkl_u32 start = i - comp;

            if (comp == 2 && p[start] == '.' && p[start + 1] == '.')
                return HF_L_EACCES;
            if (c == 0)
                break;
            comp = 0;
        } else
            comp++;
    }
    *lenp = i;
    return 0;
}

static int path_ok(const char *p)
{
    lkl_u32 n, k;
    int e = path_shape_ok(p, &n);

    if (e)
        return e;
    root_enter();
    if (root_len > 1) {
        e = 0;
        if (n < root_len)
            e = HF_L_EACCES;
        else {
            for (k = 0; k < root_len; k++)
                if (p[k] != root_path[k]) {
                    e = HF_L_EACCES;
                    break;
                }
            if (e == 0 && n > root_len && p[root_len] != '/')
                e = HF_L_EACCES;
        }
    }
    root_leave();
    return e;
}

/* ---- the file tree ------------------------------------------------------------------------------------------------------------------------------------- */
static int hf_ret(int bsd)
{
    if (bsd == 0)
        return 0;
    ADD(st.errors, 1);
    return -hf_errno(bsd);
}

static int hf_fail(int linux_errno)
{
    ADD(st.errors, 1);
    return -linux_errno;
}

static const struct lkl_host_fs_ops *fs_ops(void)
{
    const struct lkl_host_backend *be = lkl_host_backend();

    return be != NULL ? be->fs : NULL;
}

int lkl_host_fs_op(void *opaque, int op, struct lkl_host_fs_request *r)
{
    const struct lkl_host_fs_ops *f = fs_ops();
    void *td;
    int e;

    (void)opaque;
    if (op == LKL_HOST_FS_QUERY) {
        r->result_flags = f == NULL ? 0 : (LKL_HOST_FS_CAP_PRESENT | ((f->caps & LKL_HFS_CAP_WRITE) ? LKL_HOST_FS_CAP_WRITE : 0));
        return 0;
    }
    if (f == NULL)
        return -HF_L_ENOSYS;
    ADD(st.calls, 1);
    if (r->path == NULL)
        return hf_fail(HF_L_EFAULT);
    e = path_ok(r->path);
    if (e)
        return hf_fail(e);
    td = lkl_host_curthread();

    switch (op) {
    case LKL_HOST_FS_STAT:
        if (f->stat == NULL || r->buffer == NULL)
            return hf_fail(HF_L_ENOSYS);
        return hf_ret(f->stat(td, r->path, (struct lkl_hfs_stat *)r->buffer));
    case LKL_HOST_FS_READDIR: {
        lkl_u32 count = 0, used = 0, eof = 0;

        if (f->readdir == NULL || r->buffer == NULL || r->length < 16)
            return hf_fail(f->readdir == NULL ? HF_L_ENOSYS : HF_L_EINVAL);
        e = f->readdir(td, r->path, r->offset, r->buffer, (lkl_u32)(r->length > 0x100000 ? 0x100000 : r->length), &count, &used, &eof);
        if (e)
            return hf_ret(e);
        r->count = count;
        r->length = used;
        r->result_flags = eof ? LKL_HOST_FS_EOF : 0;
        return 0;
    }
    case LKL_HOST_FS_OPEN:
        if (f->open == NULL)
            return hf_fail(HF_L_ENOSYS);
        if (((r->flags & LKL_HFS_O_ACCMODE) != LKL_HFS_O_RDONLY || (r->flags & (LKL_HFS_O_CREAT | LKL_HFS_O_TRUNC))) && !(f->caps & LKL_HFS_CAP_WRITE))
            return hf_fail(HF_L_EPERM);
        return hf_ret(f->open(td, r->path, r->flags, r->mode));
    case LKL_HOST_FS_READ:
    case LKL_HOST_FS_WRITE: {
        struct lkl_hfs_iovec one;
        const struct lkl_hfs_iovec *iov;
        lkl_u32 cnt;
        lkl_u64 done = 0;
        int write = op == LKL_HOST_FS_WRITE;

        if (write ? (f->write == NULL || !(f->caps & LKL_HFS_CAP_WRITE)) : f->read == NULL)
            return hf_fail(write ? HF_L_EPERM : HF_L_ENOSYS);
        if (r->iov != NULL) {
            iov = (const struct lkl_hfs_iovec *)r->iov;
            cnt = r->iovcnt;
        } else {
            one.base = r->buffer;
            one.len = r->length;
            iov = &one;
            cnt = 1;
        }
        e = write ? f->write(td, r->path, r->offset, iov, cnt, &done) : f->read(td, r->path, r->offset, iov, cnt, &done);
        if (e && done == 0)
            return hf_ret(e);
        if (write)
            ADD(st.bytes_written, done);
        else
            ADD(st.bytes_read, done);
        r->length = (unsigned long)done;
        return 0;                       /* a transfer that moved bytes reports them; the error shows on the next call */
    }
    case LKL_HOST_FS_TRUNCATE:
        if (f->truncate == NULL || !(f->caps & LKL_HFS_CAP_WRITE))
            return hf_fail(HF_L_EPERM);
        return hf_ret(f->truncate(td, r->path, r->offset));
    case LKL_HOST_FS_MKDIR:
        if (f->mkdir == NULL || !(f->caps & LKL_HFS_CAP_WRITE))
            return hf_fail(HF_L_EPERM);
        return hf_ret(f->mkdir(td, r->path, r->mode));
    case LKL_HOST_FS_RMDIR:
        if (f->rmdir == NULL || !(f->caps & LKL_HFS_CAP_WRITE))
            return hf_fail(HF_L_EPERM);
        return hf_ret(f->rmdir(td, r->path));
    case LKL_HOST_FS_UNLINK:
        if (f->unlink == NULL || !(f->caps & LKL_HFS_CAP_WRITE))
            return hf_fail(HF_L_EPERM);
        return hf_ret(f->unlink(td, r->path));
    case LKL_HOST_FS_RENAME:
        if (f->rename == NULL || !(f->caps & LKL_HFS_CAP_WRITE))
            return hf_fail(HF_L_EPERM);
        e = path_ok(r->path2);
        if (e)
            return hf_fail(e);
        return hf_ret(f->rename(td, r->path, r->path2));
    case LKL_HOST_FS_SYMLINK:
        if (f->symlink == NULL || !(f->caps & LKL_HFS_CAP_WRITE))
            return hf_fail(HF_L_EPERM);
        if (r->path2 == NULL || hf_strlen(r->path2) >= HF_PATH_MAX)
            return hf_fail(HF_L_EINVAL);
        return hf_ret(f->symlink(td, r->path2, r->path));
    case LKL_HOST_FS_FSYNC:
        if (f->fsync == NULL)
            return hf_fail(HF_L_ENOSYS);
        return hf_ret(f->fsync(td, r->path));
    case LKL_HOST_FS_READLINK: {
        lkl_u32 out = 0;

        if (f->readlink == NULL || r->buffer == NULL)
            return hf_fail(HF_L_ENOSYS);
        e = f->readlink(td, r->path, (char *)r->buffer, (lkl_u32)(r->length > HF_PATH_MAX ? HF_PATH_MAX : r->length), &out);
        if (e)
            return hf_ret(e);
        r->length = out;
        return 0;
    }
    default:
        return hf_fail(HF_L_EINVAL);
    }
}

/* ---- host programs ------------------------------------------------------------------------------------------------------------------------------------- */
static const struct lkl_host_exec_ops *exec_ops(void)
{
    const struct lkl_host_backend *be = lkl_host_backend();

    return be != NULL ? be->exec : NULL;
}

/* The first start of a boot claims the backend's family; another family already active (claimed by an earlier start, or declared by the controller) refuses. */
static int family_claim(lkl_u32 family)
{
    lkl_u32 prev = 0;

    if (family == LKL_HEXEC_FAMILY_NONE)
        return 0;
    if (__atomic_compare_exchange_n(&active_family, &prev, family, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        return 0;
    return prev == family ? 0 : HF_L_EBUSY;
}

int lkl_host_exec_op(void *opaque, int op, struct lkl_host_exec_request *r)
{
    const struct lkl_host_exec_ops *x = exec_ops();
    void *td;
    int e;

    (void)opaque;
    if (op == LKL_HOST_EXEC_QUERY) {
        r->result = x == NULL ? 0 : (LKL_HOST_EXEC_CAP_PRESENT | ((x->caps & LKL_HEXEC_CAP_OUTPUT) ? LKL_HOST_EXEC_CAP_OUTPUT : 0) |
                                      ((x->caps & LKL_HEXEC_CAP_STATUS) ? LKL_HOST_EXEC_CAP_STATUS : 0) |
                                      ((x->caps & LKL_HEXEC_CAP_IMAGE) ? LKL_HOST_EXEC_CAP_IMAGE : 0));
        return 0;
    }
    if (x == NULL)
        return -HF_L_ENOSYS;
    td = lkl_host_curthread();
    switch (op) {
    case LKL_HOST_EXEC_PROBE:
        if (x->probe == NULL || r->buffer == NULL)
            return -HF_L_ENOSYS;
        r->result = x->probe((const lkl_u8 *)r->buffer, (lkl_u32)(r->length > 64 ? 64 : r->length)) ? 1 : 0;
        return 0;
    case LKL_HOST_EXEC_PROBE_DYN:
        if (x->probe_dyn == NULL || r->buffer == NULL || (x->caps & LKL_HEXEC_CAP_IMAGE) == 0)
            return -HF_L_ENOSYS;
        r->result = x->probe_dyn((const lkl_u8 *)r->buffer, (lkl_u32)(r->length > 64 ? 64 : r->length), r->needed, r->needed_len) ? 1 : 0;
        return 0;
    case LKL_HOST_EXEC_START: {
        struct lkl_hexec_start s;
        lkl_u64 handle = r->handle, progress = 0;

        if (x->start == NULL)
            return -HF_L_ENOSYS;
        if (r->path == NULL && r->image != NULL && r->image_len != 0) {
            e = (x->caps & LKL_HEXEC_CAP_IMAGE) == 0 ? HF_L_ENOSYS : (r->image_len > HF_IMAGE_MAX ? HF_L_EINVAL : 0);
        } else {
            e = r->path == NULL ? HF_L_EFAULT : path_ok(r->path);
        }
        if (e)
            return -e;
        e = family_claim(x->family);
        if (e) {
            ADD(st.xrefused, 1);
            return -e;
        }
        s.path = r->path;                        /* NULL with an image */
        s.args = r->args;
        s.args_len = r->args_len;
        s.argc = r->argc;
        s.env = r->env;
        s.env_len = r->env_len;
        s.envc = r->envc;
        s.flags = 0;
        s.pad = 0;
        s.image = r->path == NULL ? r->image : NULL;
        s.image_len = r->path == NULL ? r->image_len : 0;
        e = x->start(td, &s, &handle, &progress);
        if (e == 36) {                           /* EINPROGRESS */
            r->handle = handle;
            r->result = (lkl_u32)progress;
            return -hf_errno(e);
        }
        if (e) {
            ADD(st.xfailed, 1);
            return -hf_errno(e);
        }
        ADD(st.xstarts, 1);
        r->handle = handle;
        return 0;
    }
    case LKL_HOST_EXEC_POLL: {
        struct lkl_hexec_poll p;

        if (x->poll == NULL)
            return -HF_L_ENOSYS;
        p.timeout_ms = r->timeout_ms;
        p.cap = (lkl_u32)(r->length > 0x10000 ? 0x10000 : r->length);
        p.out = r->buffer;
        p.out_len = p.stream = p.state = 0;
        p.status = 0;
        e = x->poll(td, r->handle, &p);
        if (e)
            return -hf_errno(e);
        r->length = p.out_len;
        r->stream = p.stream;
        r->state = p.state == LKL_HEXEC_ST_EXITED ? LKL_HOST_EXEC_ST_EXITED : LKL_HOST_EXEC_ST_RUNNING;
        r->status = p.status;
        if (p.state == LKL_HEXEC_ST_EXITED)
            ADD(st.xexits, 1);
        return 0;
    }
    case LKL_HOST_EXEC_CLOSE:
        if (x->close == NULL)
            return -HF_L_ENOSYS;
        e = x->close(td, r->handle);
        return e ? -hf_errno(e) : 0;
    default:
        return -HF_L_EINVAL;
    }
}

static void hf_copy(void *dst, const void *src, unsigned long n)
{
    char *d = dst;
    const char *s = src;

    while (n--)
        *d++ = *s++;
}

/* ---- control ops --------------------------------------------------------------------------------------------------------------------------------------- */
static int c_in(unsigned cf, lkl_host_copy_fn cin, void *kdst, const void *src, unsigned long n)
{
    if (src == NULL)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (cf == LKL_CALL_KERNEL) {
        hf_copy(kdst, src, n);
        return 0;
    }
    return cin(kdst, src, n);
}

static int c_out(unsigned cf, lkl_host_copy_fn cout, void *dst, const void *ksrc, unsigned long n)
{
    if (dst == NULL)
        return cf == LKL_CALL_KERNEL ? LKL_EINVAL : LKL_EFAULT;
    if (cf == LKL_CALL_KERNEL) {
        hf_copy(dst, ksrc, n);
        return 0;
    }
    return cout(dst, ksrc, n);
}

/* Copy an arg struct in: its first word is the caller's size (>= ours), its second `flags` (0). */
static int c_args(unsigned cf, lkl_host_copy_fn cin, void *arg, void *kbuf, unsigned long sz)
{
    lkl_u32 have = 0;
    int e = c_in(cf, cin, &have, arg, sizeof(have));

    if (e)
        return e;
    if (have < sz)
        return LKL_EINVAL;
    e = c_in(cf, cin, kbuf, arg, sz);
    if (e)
        return e;
    return ((lkl_u32 *)kbuf)[1] != 0 ? LKL_EINVAL : 0;
}

static void c_name(char *dst, lkl_u32 n, const char *src)
{
    lkl_u32 i = 0;

    for (; i + 1 < n; i++) {
        dst[i] = src != NULL ? src[i] : 0;
        if (dst[i] == 0)
            break;
    }
    for (; i < n; i++)
        dst[i] = 0;
}

static int ctl_fs_info(unsigned cf, lkl_host_copy_fn cin, lkl_host_copy_fn cout, void *arg)
{
    struct lkl_ctl_host_fs_info_args a;
    const struct lkl_host_backend *be = lkl_host_backend();
    const struct lkl_host_fs_ops *f = fs_ops();
    int e = c_args(cf, cin, arg, &a, sizeof(a));

    if (e)
        return e;
    a.present = f != NULL;
    a.caps = f != NULL ? f->caps : 0;
    a.calls = LOAD(st.calls);
    a.errors = LOAD(st.errors);
    a.bytes_read = LOAD(st.bytes_read);
    a.bytes_written = LOAD(st.bytes_written);
    c_name(a.backend, sizeof(a.backend), be != NULL ? be->name : NULL);
    root_enter();
    c_name(a.root, sizeof(a.root), root_path);
    root_leave();
    return c_out(cf, cout, arg, &a, sizeof(a));
}

static int ctl_fs_root(unsigned cf, lkl_host_copy_fn cin, void *arg)
{
    struct lkl_ctl_host_fs_root_args a;
    lkl_u32 n, i;
    int e = c_args(cf, cin, arg, &a, sizeof(a));

    if (e)
        return e;
    a.root[sizeof(a.root) - 1] = 0;
    if (a.root[0] == 0 || (a.root[0] == '/' && a.root[1] == 0)) {
        root_enter();
        root_path[0] = '/';
        root_path[1] = 0;
        root_len = 1;
        root_leave();
        return 0;
    }
    if (path_shape_ok(a.root, &n) != 0)
        return LKL_EINVAL;
    while (n > 1 && a.root[n - 1] == '/')
        a.root[--n] = 0;                /* a trailing slash is not part of the root */
    root_enter();
    for (i = 0; i <= n; i++)
        root_path[i] = a.root[i];
    root_len = n;
    root_leave();
    return 0;
}

static int ctl_exec_info(unsigned cf, lkl_host_copy_fn cin, lkl_host_copy_fn cout, void *arg)
{
    struct lkl_ctl_host_exec_info_args a;
    const struct lkl_host_exec_ops *x = exec_ops();
    int e = c_args(cf, cin, arg, &a, sizeof(a));

    if (e)
        return e;
    a.present = x != NULL;
    a.caps = x != NULL ? x->caps : 0;
    a.family = x != NULL ? x->family : 0;
    a.active_family = __atomic_load_n(&active_family, __ATOMIC_SEQ_CST);
    a.starts = LOAD(st.xstarts);
    a.refused = LOAD(st.xrefused);
    a.failed = LOAD(st.xfailed);
    a.exits = LOAD(st.xexits);
    return c_out(cf, cout, arg, &a, sizeof(a));
}

static int ctl_exec_probe(unsigned cf, lkl_host_copy_fn cin, lkl_host_copy_fn cout, void *arg)
{
    struct lkl_ctl_host_exec_probe_args a;
    const struct lkl_host_exec_ops *x = exec_ops();
    int e = c_args(cf, cin, arg, &a, sizeof(a));

    if (e)
        return e;
    if (x == NULL || x->probe == NULL)
        return LKL_ENOSYS;
    if (a.len > sizeof(a.hdr))
        return LKL_EINVAL;
    a.result = x->probe(a.hdr, a.len) ? 1 : 0;
    return c_out(cf, cout, arg, &a, sizeof(a));
}

static int ctl_exec_loader(unsigned cf, lkl_host_copy_fn cin, lkl_host_copy_fn cout, void *arg)
{
    struct lkl_ctl_host_exec_loader_args a;
    lkl_u32 prev = 0;
    int e = c_args(cf, cin, arg, &a, sizeof(a));

    if (e)
        return e;
    if (a.family == LKL_HEXEC_FAMILY_NONE || a.family > LKL_HEXEC_FAMILY_OTHER)
        return LKL_EINVAL;
    if (!__atomic_compare_exchange_n(&active_family, &prev, a.family, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) && prev != a.family)
        return LKL_EBUSY;
    a.prev = prev;
    return c_out(cf, cout, arg, &a, sizeof(a));
}

int lkl_hostfs_ctl(unsigned op, void *arg, unsigned cf, lkl_host_copy_fn cin, lkl_host_copy_fn cout)
{
    if (cf != LKL_CALL_KERNEL && (cin == NULL || cout == NULL))
        return LKL_ENXIO;
    switch (op) {
    case LKL_CTL_HOST_FS_INFO:     return ctl_fs_info(cf, cin, cout, arg);
    case LKL_CTL_HOST_FS_ROOT:     return ctl_fs_root(cf, cin, arg);
    case LKL_CTL_HOST_EXEC_INFO:   return ctl_exec_info(cf, cin, cout, arg);
    case LKL_CTL_HOST_EXEC_PROBE:  return ctl_exec_probe(cf, cin, cout, arg);
    case LKL_CTL_HOST_EXEC_LOADER: return ctl_exec_loader(cf, cin, cout, arg);
    default:                       return LKL_ENOSYS;
    }
}

/* Called once by BOOT before the guest starts (next to lkl_host_view_install). */
void lkl_hostfs_install(void)
{
    lkl_core_host_ops.host_fs = lkl_host_fs_op;
    lkl_core_host_ops.host_exec = lkl_host_exec_op;
}
