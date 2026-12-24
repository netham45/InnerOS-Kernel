/*
 * core_host_fs_host.c - the host file tree and host program layer of the core (core/host/host_fs.c) against a real temporary directory.
 *
 * The backend under the core here is a libc one (the test double of the platform backends): the file operations really happen in a mkdtemp directory, so what is
 * checked is the core's half end to end: the confinement of paths, errno translation, the vector transfers, resumable directory reads, the read-only backend, the
 * ctl ops, and for host programs the ELF recognition of both platforms (the very probe functions the FreeBSD and PS5 backends call), the program life cycle
 * (start, output, end, close) and the one-loader-family-per-boot rule.
 * Output: one JSON summary line; exit status 0 = every check passed.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_host_backend.h"
#include "lkl_host_fs.h"
#include "lkl_host_exec.h"
#include "lkl_hexec_probe.h"
#include "host_fs.h"

typedef lkl_u8 u8;
typedef lkl_u16 u16;
typedef lkl_u32 u32;
typedef lkl_u64 u64;
#include "../kernel/fs/innerhostfs/hostx_elfscan.h"
#include "hostx_real_ps5.inc"

struct lkl_host_operations lkl_core_host_ops;

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; fprintf(stderr, "FAIL %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

/* ---- the test backend: libc over the real directory ------------------------------------------------------------------------------------------------------ */
static int be_err(void) { return errno; }

static int t_stat(void *td, const char *path, struct lkl_hfs_stat *o)
{
    struct stat sb;

    (void)td;
    if (lstat(path, &sb) != 0)
        return be_err();
    memset(o, 0, sizeof(*o));
    o->ino = sb.st_ino; o->size = sb.st_size; o->blocks = sb.st_blocks; o->dev = sb.st_dev; o->rdev = sb.st_rdev;
    o->mode = sb.st_mode; o->nlink = sb.st_nlink; o->uid = sb.st_uid; o->gid = sb.st_gid; o->blksize = sb.st_blksize;
    o->mtime_sec = sb.st_mtim.tv_sec; o->mtime_nsec = sb.st_mtim.tv_nsec;
    return 0;
}

static int cmp_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int t_readdir(void *td, const char *path, lkl_u64 first, void *out, lkl_u32 len, lkl_u32 *count, lkl_u32 *used, lkl_u32 *eof)
{
    DIR *d = opendir(path);
    struct dirent *e;
    char **names = NULL;
    size_t n = 0, i;
    lkl_u32 off = 0, c = 0;

    (void)td;
    *count = *used = *eof = 0;
    if (!d)
        return be_err();
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        names = realloc(names, (n + 1) * sizeof(*names));
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof(*names), cmp_names);       /* a stable order for the resumable numbering */
    for (i = first; i < n; i++) {
        struct lkl_hfs_dirent *o = (struct lkl_hfs_dirent *)((char *)out + off);
        size_t nl = strlen(names[i]);
        lkl_u32 rec = (lkl_u32)((sizeof(*o) + nl + 1 + 7) & ~7u);

        if (off + rec > len)
            break;
        o->ino = i + 1; o->reclen = rec; o->type = 8; o->namlen = (lkl_u8)nl; o->pad = 0;
        memcpy(o->name, names[i], nl + 1);
        off += rec; c++;
    }
    *eof = i >= n;
    *count = c; *used = off;
    for (i = 0; i < n; i++)
        free(names[i]);
    free(names);
    return c == 0 && !*eof ? EINVAL : 0;
}

static int t_open(void *td, const char *path, lkl_u32 flags, lkl_u32 mode)
{
    int fl = (flags & 3) == 2 ? O_RDWR : (flags & 3) == 1 ? O_WRONLY : O_RDONLY, fd;

    (void)td;
    if (flags & LKL_HFS_O_CREAT) fl |= O_CREAT;
    if (flags & LKL_HFS_O_EXCL) fl |= O_EXCL;
    if (flags & LKL_HFS_O_TRUNC) fl |= O_TRUNC;
    fd = open(path, fl, mode);
    if (fd < 0)
        return be_err();
    close(fd);
    return 0;
}

static int t_xfer(const char *path, lkl_u64 off, const struct lkl_hfs_iovec *iov, lkl_u32 cnt, lkl_u64 *done, int write)
{
    int fd = open(path, write ? O_WRONLY : O_RDONLY), e = 0;
    lkl_u32 i;

    *done = 0;
    if (fd < 0)
        return be_err();
    for (i = 0; i < cnt; i++) {
        ssize_t r = write ? pwrite(fd, iov[i].base, iov[i].len, off + *done) : pread(fd, iov[i].base, iov[i].len, off + *done);

        if (r < 0) { e = be_err(); break; }
        *done += r;
        if ((size_t)r < iov[i].len)
            break;
    }
    close(fd);
    return e;
}

static int t_read(void *td, const char *p, lkl_u64 o, const struct lkl_hfs_iovec *v, lkl_u32 n, lkl_u64 *d) { (void)td; return t_xfer(p, o, v, n, d, 0); }
static int t_write(void *td, const char *p, lkl_u64 o, const struct lkl_hfs_iovec *v, lkl_u32 n, lkl_u64 *d) { (void)td; return t_xfer(p, o, v, n, d, 1); }
static int t_truncate(void *td, const char *p, lkl_u64 l) { (void)td; return truncate(p, l) ? be_err() : 0; }
static int t_mkdir(void *td, const char *p, lkl_u32 m) { (void)td; return mkdir(p, m) ? be_err() : 0; }
static int t_rmdir(void *td, const char *p) { (void)td; return rmdir(p) ? be_err() : 0; }
static int t_unlink(void *td, const char *p) { (void)td; return unlink(p) ? be_err() : 0; }
static int t_rename(void *td, const char *a, const char *b) { (void)td; return rename(a, b) ? be_err() : 0; }
static int t_symlink(void *td, const char *target, const char *p) { (void)td; return symlink(target, p) ? be_err() : 0; }
static int t_readlink(void *td, const char *p, char *buf, lkl_u32 len, lkl_u32 *out)
{
    ssize_t r = readlink(p, buf, len);

    (void)td;
    if (r < 0)
        return be_err();
    *out = (lkl_u32)r;
    return 0;
}

static int fsynced;
static int t_fsync(void *td, const char *p)
{
    int fd = open(p, O_RDONLY), e;

    (void)td;
    if (fd < 0)
        return be_err();
    e = fsync(fd) ? be_err() : 0;
    close(fd);
    fsynced++;
    return e;
}

static struct lkl_host_fs_ops fs_rw = {
    .caps = LKL_HFS_CAP_WRITE, .stat = t_stat, .readdir = t_readdir, .open = t_open, .read = t_read, .write = t_write, .truncate = t_truncate,
    .mkdir = t_mkdir, .rmdir = t_rmdir, .unlink = t_unlink, .rename = t_rename, .symlink = t_symlink, .readlink = t_readlink,
    .fsync = t_fsync,
};
static struct lkl_host_fs_ops fs_ro = { .caps = 0, .stat = t_stat, .readdir = t_readdir, .open = t_open, .read = t_read, .readlink = t_readlink };

/* A program backend: "starts" a program that writes "out\n" to stdout, "err\n" to stderr, then exits with 3 (or reports the ending only). */
struct prog { int step; int alive; };
static struct prog progs[4];
static int started, closed;

static int x_probe_bsd(const lkl_u8 *h, lkl_u32 l) { return lkl_hexec_probe_freebsd(h, l); }
static int x_probe_ps5(const lkl_u8 *h, lkl_u32 l) { return lkl_hexec_probe_ps5(h, l); }
static int stuck;                       /* the loader takes nothing: start answers EINPROGRESS with a handle and the bytes so far */
static int x_start(void *td, const struct lkl_hexec_start *s, lkl_u64 *h, lkl_u64 *progress)
{
    int i;

    (void)td;
    if (stuck) {
        CHECK(*h == 0 || *h == 77);
        *h = 77;
        *progress = 5;
        return 36;                      /* FreeBSD EINPROGRESS */
    }
    if (!strcmp(s->path, "/nonexistent"))
        return ENOENT;
    CHECK(s->argc == 2 && s->args_len == 9 && !memcmp(s->args, "prog\0one\0", 9) && s->envc == 1 && s->env_len == 4 && !strcmp(s->env, "A=b"));
    for (i = 0; i < 4; i++)
        if (!progs[i].alive) {
            progs[i].alive = 1; progs[i].step = 0; *h = 100 + i; started++;
            return 0;
        }
    return EMFILE;
}
static int x_poll(void *td, lkl_u64 h, struct lkl_hexec_poll *p)
{
    struct prog *g = &progs[h - 100];

    (void)td;
    p->out_len = 0; p->state = LKL_HEXEC_ST_RUNNING;
    if (g->step == 0 && p->cap >= 4) { memcpy(p->out, "out\n", 4); p->out_len = 4; p->stream = LKL_HEXEC_STREAM_OUT; g->step++; }
    else if (g->step == 1 && p->cap >= 4) { memcpy(p->out, "err\n", 4); p->out_len = 4; p->stream = LKL_HEXEC_STREAM_ERR; g->step++; }
    else if (g->step == 2) { p->state = LKL_HEXEC_ST_EXITED; p->status = 3 << 8; }
    return 0;
}
static int x_close(void *td, lkl_u64 h) { (void)td; progs[h - 100].alive = 0; closed++; return 0; }

static struct lkl_host_exec_ops ex_bsd = { .caps = LKL_HEXEC_CAP_OUTPUT | LKL_HEXEC_CAP_STATUS, .family = LKL_HEXEC_FAMILY_SPAWN,
                                           .probe = x_probe_bsd, .start = x_start, .poll = x_poll, .close = x_close };
static struct lkl_host_exec_ops ex_ps5 = { .caps = LKL_HEXEC_CAP_OUTPUT, .family = LKL_HEXEC_FAMILY_ELFLDR,
                                           .probe = x_probe_ps5, .start = x_start, .poll = x_poll, .close = x_close };

static struct lkl_host_backend be = { .size = sizeof(be), .version = LKL_HOST_BACKEND_VERSION, .name = "mock" };
const struct lkl_host_backend *lkl_host_backend(void) { return &be; }
void *lkl_host_curthread(void) { return (void *)0x1000; }

/* ---- helpers --------------------------------------------------------------------------------------------------------------------------------------------- */
static char root[128];

static const char *P(const char *rel)
{
    static char b[8][1100];
    static int i;
    char *s = b[i++ & 7];

    snprintf(s, 1100, "%s%s", root, rel);
    return s;
}

static int fs(int op, const char *path, struct lkl_host_fs_request *r)
{
    r->path = path;
    return lkl_host_fs_op(NULL, op, r);
}

static int in_copy(void *d, const void *s, unsigned long n) { memcpy(d, s, n); return 0; }
static int ctl(unsigned op, void *arg) { return lkl_hostfs_ctl(op, arg, LKL_CALL_KERNEL, in_copy, in_copy); }

static void test_files(void)
{
    struct lkl_host_fs_request r;
    struct lkl_host_fs_stat st;
    char buf[64], page[2][8];
    struct lkl_host_iovec iov[2];
    int e, i;

    fs_rw.caps = LKL_HFS_CAP_WRITE;
    be.fs = &fs_rw;

    r = (struct lkl_host_fs_request){ };
    CHECK_EQ(lkl_host_fs_op(NULL, LKL_HOST_FS_QUERY, &r), 0);
    CHECK_EQ(r.result_flags, LKL_HOST_FS_CAP_PRESENT | LKL_HOST_FS_CAP_WRITE);

    /* mkdir, create, stat, write, read, rename, symlink */
    r = (struct lkl_host_fs_request){ .mode = 0755 };
    CHECK_EQ(fs(LKL_HOST_FS_MKDIR, P("/d"), &r), 0);
    r = (struct lkl_host_fs_request){ .mode = 0755 };
    CHECK_EQ(fs(LKL_HOST_FS_MKDIR, P("/d"), &r), -17);                       /* EEXIST: same number */
    r = (struct lkl_host_fs_request){ .flags = LKL_HFS_O_RDWR | LKL_HFS_O_CREAT | LKL_HFS_O_EXCL, .mode = 0644 };
    CHECK_EQ(fs(LKL_HOST_FS_OPEN, P("/d/f"), &r), 0);
    r = (struct lkl_host_fs_request){ .flags = LKL_HFS_O_RDWR | LKL_HFS_O_CREAT | LKL_HFS_O_EXCL, .mode = 0644 };
    CHECK_EQ(fs(LKL_HOST_FS_OPEN, P("/d/f"), &r), -17);

    memset(&st, 0, sizeof(st));
    r = (struct lkl_host_fs_request){ .buffer = &st, .length = sizeof(st) };
    CHECK_EQ(fs(LKL_HOST_FS_STAT, P("/d/f"), &r), 0);
    CHECK_EQ(st.mode & 07777, 0644 & ~022);                                 /* the test's umask applies to creation; the mode is shown as the host has it */
    CHECK_EQ(st.mode & 0170000, 0100000);
    CHECK_EQ(st.size, 0);
    r = (struct lkl_host_fs_request){ .buffer = &st, .length = sizeof(st) };
    CHECK_EQ(fs(LKL_HOST_FS_STAT, P("/d/none"), &r), -2);                    /* ENOENT */

    iov[0] = (struct lkl_host_iovec){ "hello ", 6 };
    iov[1] = (struct lkl_host_iovec){ "world", 5 };
    r = (struct lkl_host_fs_request){ .offset = 0, .iov = iov, .iovcnt = 2, .length = 11 };
    CHECK_EQ(fs(LKL_HOST_FS_WRITE, P("/d/f"), &r), 0);
    CHECK_EQ(r.length, 11);
    memset(buf, 0, sizeof(buf));
    r = (struct lkl_host_fs_request){ .offset = 3, .buffer = buf, .length = 32 };
    CHECK_EQ(fs(LKL_HOST_FS_READ, P("/d/f"), &r), 0);
    CHECK_EQ(r.length, 8);                                                  /* short read at the end of the file */
    CHECK(!memcmp(buf, "lo world", 8));
    iov[0] = (struct lkl_host_iovec){ page[0], 8 };
    iov[1] = (struct lkl_host_iovec){ page[1], 8 };
    r = (struct lkl_host_fs_request){ .offset = 4, .iov = iov, .iovcnt = 2, .length = 16 };
    CHECK_EQ(fs(LKL_HOST_FS_READ, P("/d/f"), &r), 0);                       /* a vector read: 7 bytes in two buffers */
    CHECK_EQ(r.length, 7);
    CHECK(!memcmp(page[0], "o world", 7) || !memcmp(page[0], "o wo", 4));
    r = (struct lkl_host_fs_request){ .offset = 100, .buffer = buf, .length = 8 };
    CHECK_EQ(fs(LKL_HOST_FS_READ, P("/d/f"), &r), 0);
    CHECK_EQ(r.length, 0);                                                  /* past the end: 0 bytes, not an error */
    r = (struct lkl_host_fs_request){ .offset = 5 };
    CHECK_EQ(fs(LKL_HOST_FS_TRUNCATE, P("/d/f"), &r), 0);
    r = (struct lkl_host_fs_request){ .buffer = &st, .length = sizeof(st) };
    CHECK_EQ(fs(LKL_HOST_FS_STAT, P("/d/f"), &r), 0);
    CHECK_EQ(st.size, 5);

    r = (struct lkl_host_fs_request){ .path2 = P("/d/g") };
    CHECK_EQ(fs(LKL_HOST_FS_RENAME, P("/d/f"), &r), 0);
    r = (struct lkl_host_fs_request){ .path2 = "g" };
    CHECK_EQ(fs(LKL_HOST_FS_SYMLINK, P("/d/l"), &r), 0);
    memset(buf, 0, sizeof(buf));
    r = (struct lkl_host_fs_request){ .buffer = buf, .length = sizeof(buf) };
    CHECK_EQ(fs(LKL_HOST_FS_READLINK, P("/d/l"), &r), 0);
    {
        struct lkl_host_fs_request y = { };

        CHECK_EQ(fs(LKL_HOST_FS_FSYNC, P("/d/g"), &y), 0);           /* a file and a directory both reach the backend */
        CHECK_EQ(fs(LKL_HOST_FS_FSYNC, P("/d"), &y), 0);
        CHECK_EQ(fsynced, 2);
        CHECK_EQ(fs(LKL_HOST_FS_FSYNC, P("/d/absent"), &y), -2);
    }
    CHECK_EQ(r.length, 1);
    CHECK_EQ(buf[0], 'g');
    r = (struct lkl_host_fs_request){ .buffer = &st, .length = sizeof(st) };
    CHECK_EQ(fs(LKL_HOST_FS_STAT, P("/d/l"), &r), 0);
    CHECK_EQ(st.mode & 0170000, 0120000);                                   /* lstat: the link, not its target */

    /* readdir: 100 more entries, resumed through a buffer that holds few of them */
    for (i = 0; i < 100; i++) {
        char n[32];

        snprintf(n, sizeof(n), "/d/e%03d", i);
        r = (struct lkl_host_fs_request){ .flags = LKL_HFS_O_WRONLY | LKL_HFS_O_CREAT, .mode = 0600 };
        CHECK_EQ(fs(LKL_HOST_FS_OPEN, P(n), &r), 0);
    }
    {
        char dbuf[512];
        lkl_u64 idx = 0;
        int seen = 0, calls = 0;

        for (;;) {
            struct lkl_host_fs_dirent *d = (struct lkl_host_fs_dirent *)dbuf;
            unsigned j;

            r = (struct lkl_host_fs_request){ .offset = idx, .buffer = dbuf, .length = sizeof(dbuf) };
            e = fs(LKL_HOST_FS_READDIR, P("/d"), &r);
            CHECK_EQ(e, 0);
            if (e)
                break;
            calls++;
            for (j = 0; j < r.count; j++) {
                CHECK(strcmp(d->name, ".") && strcmp(d->name, ".."));
                CHECK_EQ(d->namlen, strlen(d->name));
                d = (struct lkl_host_fs_dirent *)((char *)d + d->reclen);
                seen++;
            }
            idx += r.count;
            if (r.result_flags & LKL_HOST_FS_EOF)
                break;
            if (calls > 100)
                break;
        }
        CHECK_EQ(seen, 102);                                                /* 100 + g + l */
        CHECK(calls > 3);
    }
    r = (struct lkl_host_fs_request){ .buffer = buf, .length = 8 };          /* too small for one record */
    CHECK_EQ(fs(LKL_HOST_FS_READDIR, P("/d"), &r), -22);

    /* errors translated from the host's numbering: ENOTEMPTY is 66 on FreeBSD, 39 on Linux; the test backend speaks Linux numbers, so only same-numbered errors are exact here */
    r = (struct lkl_host_fs_request){ };
    CHECK(fs(LKL_HOST_FS_RMDIR, P("/d"), &r) < 0);                           /* not empty */
    for (i = 0; i < 100; i++) {
        char n[32];

        snprintf(n, sizeof(n), "/d/e%03d", i);
        r = (struct lkl_host_fs_request){ };
        CHECK_EQ(fs(LKL_HOST_FS_UNLINK, P(n), &r), 0);
    }
    r = (struct lkl_host_fs_request){ };
    CHECK_EQ(fs(LKL_HOST_FS_UNLINK, P("/d/l"), &r), 0);
    CHECK_EQ(fs(LKL_HOST_FS_UNLINK, P("/d/g"), &r), 0);
    CHECK_EQ(fs(LKL_HOST_FS_RMDIR, P("/d"), &r), 0);
}

static void test_confinement(void)
{
    struct lkl_host_fs_request r = { };
    struct lkl_host_fs_stat st;
    struct lkl_ctl_host_fs_root_args ra = { .size = sizeof(ra) };
    struct lkl_ctl_host_fs_info_args ia = { .size = sizeof(ia) };
    char sub[160];

    be.fs = &fs_rw;
    r = (struct lkl_host_fs_request){ .buffer = &st, .length = sizeof(st) };
    CHECK_EQ(fs(LKL_HOST_FS_STAT, "relative/path", &r), -22);
    CHECK_EQ(fs(LKL_HOST_FS_STAT, P("/../etc"), &r), -13);                   /* EACCES: a ".." component */
    CHECK_EQ(fs(LKL_HOST_FS_STAT, P("/a/../b"), &r), -13);
    CHECK_EQ(fs(LKL_HOST_FS_STAT, "", &r), -22);

    snprintf(sub, sizeof(sub), "%s/sub", root);
    CHECK_EQ(mkdir(sub, 0755), 0);
    snprintf(ra.root, sizeof(ra.root), "%s/", sub);                          /* the trailing slash is not part of the root */
    CHECK_EQ(ctl(LKL_CTL_HOST_FS_ROOT, &ra), 0);
    CHECK_EQ(fs(LKL_HOST_FS_STAT, sub, &r), 0);                              /* the root itself */
    CHECK_EQ(fs(LKL_HOST_FS_STAT, P("/sub"), &r), 0);
    CHECK_EQ(fs(LKL_HOST_FS_STAT, root, &r), -13);                           /* its parent: outside */
    snprintf(sub, sizeof(sub), "%s/subway", root);                           /* a sibling that shares the prefix */
    CHECK_EQ(fs(LKL_HOST_FS_STAT, sub, &r), -13);
    CHECK_EQ(fs(LKL_HOST_FS_STAT, "/", &r), -13);
    r = (struct lkl_host_fs_request){ .path2 = P("/x") };
    CHECK_EQ(fs(LKL_HOST_FS_RENAME, P("/sub/a"), &r), -13);                  /* the target is checked too */
    CHECK_EQ(ctl(LKL_CTL_HOST_FS_INFO, &ia), 0);
    CHECK(!strncmp(ia.root, root, strlen(root)) && !strcmp(ia.root + strlen(root), "/sub"));
    CHECK_EQ(ia.present, 1);
    CHECK(ia.calls > 20 && ia.errors > 5 && ia.bytes_written == 11 && ia.bytes_read >= 8 + 7);
    CHECK(!strcmp(ia.backend, "mock"));

    memset(ra.root, 0, sizeof(ra.root));                                     /* back to no confinement */
    CHECK_EQ(ctl(LKL_CTL_HOST_FS_ROOT, &ra), 0);
    r = (struct lkl_host_fs_request){ .buffer = &st, .length = sizeof(st) };
    CHECK_EQ(fs(LKL_HOST_FS_STAT, root, &r), 0);
    memcpy(ra.root, "relative", 9);
    CHECK_EQ(ctl(LKL_CTL_HOST_FS_ROOT, &ra), LKL_EINVAL);
    memcpy(ra.root, "/a/../b", 8);
    CHECK_EQ(ctl(LKL_CTL_HOST_FS_ROOT, &ra), LKL_EINVAL);
    ra.flags = 1;
    CHECK_EQ(ctl(LKL_CTL_HOST_FS_ROOT, &ra), LKL_EINVAL);
    rmdir(P("/sub"));
}

static void test_readonly(void)
{
    struct lkl_host_fs_request r = { };
    struct lkl_host_fs_stat st;

    be.fs = &fs_ro;
    CHECK_EQ(lkl_host_fs_op(NULL, LKL_HOST_FS_QUERY, &r), 0);
    CHECK_EQ(r.result_flags, LKL_HOST_FS_CAP_PRESENT);                       /* present, not writable */
    r = (struct lkl_host_fs_request){ .buffer = &st, .length = sizeof(st) };
    CHECK_EQ(fs(LKL_HOST_FS_STAT, root, &r), 0);
    r = (struct lkl_host_fs_request){ .mode = 0755 };
    CHECK_EQ(fs(LKL_HOST_FS_MKDIR, P("/ro"), &r), -1);                       /* EPERM */
    CHECK_EQ(fs(LKL_HOST_FS_UNLINK, P("/x"), &r), -1);
    CHECK_EQ(fs(LKL_HOST_FS_RMDIR, P("/x"), &r), -1);
    r = (struct lkl_host_fs_request){ .flags = LKL_HFS_O_RDWR };
    CHECK_EQ(fs(LKL_HOST_FS_OPEN, root, &r), -1);
    r = (struct lkl_host_fs_request){ .flags = LKL_HFS_O_RDONLY | LKL_HFS_O_TRUNC };
    CHECK_EQ(fs(LKL_HOST_FS_OPEN, root, &r), -1);
    r = (struct lkl_host_fs_request){ .flags = LKL_HFS_O_RDONLY };
    CHECK_EQ(fs(LKL_HOST_FS_OPEN, root, &r), 0);                             /* a read-only open is fine */
    CHECK_EQ(access(P("/ro"), F_OK), -1);                                    /* nothing was created */

    be.fs = NULL;                                                            /* no file tree at all */
    r = (struct lkl_host_fs_request){ };
    CHECK_EQ(lkl_host_fs_op(NULL, LKL_HOST_FS_QUERY, &r), 0);
    CHECK_EQ(r.result_flags, 0);
    r = (struct lkl_host_fs_request){ .buffer = &st, .length = sizeof(st) };
    CHECK_EQ(fs(LKL_HOST_FS_STAT, root, &r), -38);                           /* ENOSYS */
    {
        struct lkl_ctl_host_fs_info_args ia = { .size = sizeof(ia) };

        CHECK_EQ(ctl(LKL_CTL_HOST_FS_INFO, &ia), 0);
        CHECK_EQ(ia.present, 0);
    }
}

/* ---- host programs --------------------------------------------------------------------------------------------------------------------------------------- */
static void elf_hdr(lkl_u8 *h, unsigned osabi, unsigned type, unsigned machine, unsigned cls, unsigned data)
{
    memset(h, 0, 64);
    memcpy(h, "\177ELF", 4);
    h[4] = (lkl_u8)cls; h[5] = (lkl_u8)data; h[6] = 1; h[7] = (lkl_u8)osabi;
    h[16] = type & 0xff; h[17] = type >> 8; h[18] = machine & 0xff; h[19] = machine >> 8;
}

static int probe_ctl(const lkl_u8 *hdr, unsigned len)
{
    struct lkl_ctl_host_exec_probe_args a = { .size = sizeof(a), .len = len };

    memcpy(a.hdr, hdr, len);
    if (ctl(LKL_CTL_HOST_EXEC_PROBE, &a) != 0)
        return -1;
    return (int)a.result;
}

static void test_probe(void)
{
    lkl_u8 h[64];
    struct lkl_host_exec_request r;

    /* FreeBSD backend: native FreeBSD ELFs only */
    be.exec = &ex_bsd;
    elf_hdr(h, 9, 2, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 1);                /* FreeBSD ET_EXEC */
    elf_hdr(h, 9, 3, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 1);                /* FreeBSD ET_DYN (PIE) */
    elf_hdr(h, 0, 2, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 0);                /* a Linux program (SYSV) */
    elf_hdr(h, 3, 3, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 0);                /* a Linux program (GNU) */
    elf_hdr(h, 9, 0xfe10, 62, 2, 1); CHECK_EQ(probe_ctl(h, 64), 0);            /* an SCE type is not FreeBSD's */
    elf_hdr(h, 9, 1, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 0);                /* a relocatable object */
    elf_hdr(h, 9, 2, 183, 2, 1); CHECK_EQ(probe_ctl(h, 64), 0);                /* aarch64 */
    elf_hdr(h, 9, 2, 62, 1, 1);  CHECK_EQ(probe_ctl(h, 64), 0);                /* ELF32 */
    elf_hdr(h, 9, 2, 62, 2, 2);  CHECK_EQ(probe_ctl(h, 64), 0);                /* big endian */
    CHECK_EQ(probe_ctl(h, 10), 0);                                             /* a truncated header */
    memset(h, 0, 64); CHECK_EQ(probe_ctl(h, 64), 0);
    memcpy(h, "#!/bin/sh\n", 10); CHECK_EQ(probe_ctl(h, 64), 0);

    /* PS5 backend: ET_SCE_* types and the FreeBSD OS/ABI */
    be.exec = &ex_ps5;
    elf_hdr(h, 9, 0xfe00, 62, 2, 1); CHECK_EQ(probe_ctl(h, 64), 1);            /* ET_SCE_EXEC */
    elf_hdr(h, 9, 0xfe10, 62, 2, 1); CHECK_EQ(probe_ctl(h, 64), 1);            /* ET_SCE_EXEC_ASLR */
    elf_hdr(h, 9, 0xfe18, 62, 2, 1); CHECK_EQ(probe_ctl(h, 64), 1);            /* ET_SCE_DYNAMIC */
    elf_hdr(h, 0, 0xfe10, 62, 2, 1); CHECK_EQ(probe_ctl(h, 64), 1);            /* the type alone is enough */
    elf_hdr(h, 9, 2, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 1);                /* the FreeBSD ABI the console's kernel speaks */
    elf_hdr(h, 9, 3, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 1);
    elf_hdr(h, 0, 2, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 0);                /* Linux */
    elf_hdr(h, 3, 3, 62, 2, 1);  CHECK_EQ(probe_ctl(h, 64), 0);
    elf_hdr(h, 0, 0xff00, 62, 2, 1); CHECK_EQ(probe_ctl(h, 64), 0);            /* outside the SCE range */
    elf_hdr(h, 9, 0xfe10, 183, 2, 1); CHECK_EQ(probe_ctl(h, 64), 0);           /* wrong machine */

    /* the guest's door gives the same answers */
    elf_hdr(h, 9, 0xfe18, 62, 2, 1);
    r = (struct lkl_host_exec_request){ .buffer = h, .length = 64 };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_PROBE, &r), 0);
    CHECK_EQ(r.result, 1);
    elf_hdr(h, 3, 2, 62, 2, 1);
    r = (struct lkl_host_exec_request){ .buffer = h, .length = 64 };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_PROBE, &r), 0);
    CHECK_EQ(r.result, 0);
}

/* ---- the recognizer for PS5 payloads on the guest's own disk (kernel/fs/innerhostfs/hostx_elfscan.h + lkl_hexec_probe.h) ----------------------------------------------------- */
struct mem { const u8 *p; u64 n; };
static int mem_rd(void *c, u64 off, void *buf, u32 len)
{
    struct mem *m = c;

    if (off > m->n || len > m->n - off)
        return -1;
    memcpy(buf, m->p + off, len);
    return 0;
}

static unsigned judge_probe_calls;
static int j_bsd_probe(void *c, const u8 *h, u32 l) { (void)c; judge_probe_calls++; return lkl_hexec_probe_freebsd(h, l); }
static int j_ps5_probe(void *c, const u8 *h, u32 l) { (void)c; judge_probe_calls++; return lkl_hexec_probe_ps5(h, l); }
static int j_ps5_dyn(void *c, const u8 *h, u32 l, const char *n, u32 nl) { (void)c; return lkl_hexec_probe_ps5_dyn(h, l, n, nl); }
static const struct hostx_judge jbsd = { .probe = j_bsd_probe };                       /* the FreeBSD backend: no program bytes, no dyn probe */
static const struct hostx_judge jps5 = { .probe = j_ps5_probe, .probe_dyn = j_ps5_dyn };

struct espec {
    unsigned osabi, type, machine, cls, data;
    int interp, dynamic;
    unsigned nneeded;
    const char *needed[6];
    unsigned phentsize, phnum_override;
    int bad_strtab;                         /* DT_STRTAB outside every PT_LOAD */
};
#define IMG 0x6000u

/* An ELF laid out like the SDK's: ELF header, program headers, one PT_LOAD (file offset 0x1000 = vaddr 0, so the string table at file 0x2000 is vaddr 0x1000), PT_DYNAMIC at 0x5000. */
static void build_elf(u8 *img, const struct espec *s)
{
    u8 *ph = img + 64;
    unsigned n = 0, i, strsz = 1, dn = 0;
    u8 *dyn = img + 0x5000;
    u8 *str = img + 0x2000;
    unsigned noff[6];

    memset(img, 0, IMG);
    elf_hdr(img, s->osabi, s->type, s->machine, s->cls, s->data);
    *(lkl_u64 *)(img + 32) = 64;
    *(lkl_u16 *)(img + 54) = (lkl_u16)(s->phentsize ? s->phentsize : 56);
#define PH(t, off, va, fsz) do { u8 *p_ = ph + n++ * 56; *(lkl_u32 *)p_ = (t); *(lkl_u64 *)(p_ + 8) = (off); *(lkl_u64 *)(p_ + 16) = (va); *(lkl_u64 *)(p_ + 32) = (fsz); *(lkl_u64 *)(p_ + 40) = (fsz); } while (0)
    if (s->interp)
        PH(3, 0x1000, 0, 28);
    PH(1, 0x1000, 0, 0x4000);
    if (s->dynamic)
        PH(2, 0x5000, 0x4000, 16 * (s->nneeded + 3));
    PH(0x6474e551, 0, 0, 0);
#undef PH
    *(lkl_u16 *)(img + 56) = (lkl_u16)(s->phnum_override ? s->phnum_override : n);
    if (s->interp)
        memcpy(img + 0x1000, "/libexec/ld-elf.so.1", 21);
    for (i = 0; i < s->nneeded; i++) {
        noff[i] = strsz;
        strcpy((char *)str + strsz, s->needed[i]);
        strsz += (unsigned)strlen(s->needed[i]) + 1;
    }
    for (i = 0; i < s->nneeded; i++) {
        *(lkl_u64 *)(dyn + 16 * dn) = 1;                    /* DT_NEEDED */
        *(lkl_u64 *)(dyn + 16 * dn++ + 8) = noff[i];
    }
    *(lkl_u64 *)(dyn + 16 * dn) = 5;                        /* DT_STRTAB */
    *(lkl_u64 *)(dyn + 16 * dn++ + 8) = s->bad_strtab ? 0x9000 : 0x1000;
    *(lkl_u64 *)(dyn + 16 * dn) = 10;                       /* DT_STRSZ */
    *(lkl_u64 *)(dyn + 16 * dn++ + 8) = strsz;
}

/* (PS5 backend, FreeBSD backend) answers for the ELF of @s. */
static void decide_pair(const struct espec *s, u64 size, int want_ps5, int want_bsd, int line)
{
    static u8 img[IMG];
    static struct hostx_elfinfo info;
    struct mem m;
    int g;

    build_elf(img, s);
    m.p = img;
    m.n = size ? size : IMG;
    g = hostx_decide(mem_rd, &m, m.n, img, &jps5, &info);
    checks++;
    if (g != want_ps5) { fails++; fprintf(stderr, "FAIL line %d: PS5 judge %d, want %d\n", line, g, want_ps5); }
    g = hostx_decide(mem_rd, &m, m.n, img, &jbsd, NULL);
    checks++;
    if (g != want_bsd) { fails++; fprintf(stderr, "FAIL line %d: FreeBSD judge %d, want %d\n", line, g, want_bsd); }
}
#define DP(s, size, p, b) decide_pair(&(s), (size), (p), (b), __LINE__)

static int fd_rd(void *cx, u64 off, void *buf, u32 len)
{
    return pread(*(int *)cx, buf, len, (off_t)off) == (ssize_t)len ? 0 : -1;
}

static int decide_file(const char *path, const struct hostx_judge *j, int *known)
{
    static struct hostx_elfinfo info;
    u8 h[256] = { 0 };
    struct stat sb;
    int fd = open(path, O_RDONLY), g;

    *known = 0;
    if (fd < 0 || fstat(fd, &sb) != 0 || pread(fd, h, sizeof(h), 0) < 64) {
        if (fd >= 0) close(fd);
        return 0;
    }
    *known = 1;
    g = hostx_decide(fd_rd, &fd, (u64)sb.st_size, h, j, &info);
    close(fd);
    return g;
}

static void test_recognizer(void)
{
    static u8 real[REAL_PS5_SIZE];
    static struct hostx_elfinfo info;
    struct mem m;
    unsigned i;
    const char *e;
    struct espec sdk = { .osabi = 0, .type = 3, .machine = 62, .cls = 2, .data = 1, .dynamic = 1, .nneeded = 3,
                         .needed = { "libkernel_web.sprx", "libSceLibcInternal.sprx", "libSceNet.sprx" } };
    struct espec s;

    /* the real ftpsrv-ps5.elf (System V ET_DYN, 4 program headers, no PT_INTERP, three Sony modules) */
    for (i = 0; i < sizeof(real_ps5_ranges) / sizeof(real_ps5_ranges[0]); i++)
        memcpy(real + real_ps5_ranges[i].off, real_ps5_ranges[i].data, real_ps5_ranges[i].len);
    m.p = real;
    m.n = REAL_PS5_SIZE;
    CHECK_EQ(hostx_elf_scan(mem_rd, &m, m.n, real, &info), 0);
    CHECK_EQ(info.type, 3);
    CHECK_EQ(info.osabi, 0);
    CHECK_EQ(info.has_interp, 0);
    CHECK_EQ(info.has_dynamic, 1);
    CHECK_EQ(info.needed_len, sizeof("libkernel_web.sprx\0libSceLibcInternal.sprx\0libSceNet.sprx") );
    CHECK(memcmp(info.needed, "libkernel_web.sprx\0libSceLibcInternal.sprx\0libSceNet.sprx", info.needed_len) == 0);
    CHECK_EQ(hostx_decide(mem_rd, &m, m.n, real, &jps5, &info), 1);          /* the PS5 claims it ... */
    CHECK_EQ(hostx_decide(mem_rd, &m, m.n, real, &jbsd, NULL), 0);           /* ... FreeBSD's backend and a Linux guest without one do not */
    judge_probe_calls = 0;
    CHECK_EQ(hostx_decide(mem_rd, &m, m.n, real, &jps5, &info), 1);
    CHECK_EQ(judge_probe_calls, 0);                                          /* a Linux-looking header costs no host call */

    /* the SDK's shape, synthesized */
    DP(sdk, 0, 1, 0);
    s = sdk; s.type = 2;                                   DP(s, 0, 1, 0);                  /* ET_EXEC */
    s = sdk; s.osabi = 3;                                  DP(s, 0, 1, 0);                  /* GNU OSABI with Sony modules: still a PS5 payload */
    s = sdk; s.nneeded = 1; s.needed[0] = "libkernel.sprx"; DP(s, 0, 1, 0);

    /* Linux programs: never claimed */
    s = (struct espec){ .osabi = 3, .type = 3, .machine = 62, .cls = 2, .data = 1, .interp = 1, .dynamic = 1, .nneeded = 2, .needed = { "libm.so.6", "libc.so.6" } };
    judge_probe_calls = 0;
    DP(s, 0, 0, 0);                                        /* dynamic, ld-linux */
    s.osabi = 0; DP(s, 0, 0, 0);
    s.nneeded = 1; s.needed[0] = "libfoo.sprx";            DP(s, 0, 0, 0);                  /* names an interpreter: not a candidate, whatever it needs */
    s = (struct espec){ .osabi = 0, .type = 3, .machine = 62, .cls = 2, .data = 1, .dynamic = 1 };          DP(s, 0, 0, 0);   /* static-pie, no needed */
    s.nneeded = 1; s.needed[0] = "libm.so.6";              DP(s, 0, 0, 0);                  /* static-pie with a needed library */
    s = (struct espec){ .osabi = 0, .type = 2, .machine = 62, .cls = 2, .data = 1 };                        DP(s, 0, 0, 0);   /* static, no dynamic section */
    s = (struct espec){ .osabi = 3, .type = 2, .machine = 62, .cls = 2, .data = 1 };                        DP(s, 0, 0, 0);
    s = sdk; s.nneeded = 4; s.needed[0] = "libx.sprx.so"; s.needed[1] = "sprx"; s.needed[2] = ".sprx"; s.needed[3] = "foo.SPRX"; DP(s, 0, 0, 0);   /* look-alikes */
    CHECK_EQ(judge_probe_calls, 0);                        /* none of those asked the host about its header */

    /* FreeBSD programs: by header, as always */
    s = (struct espec){ .osabi = 9, .type = 2, .machine = 62, .cls = 2, .data = 1, .interp = 1, .dynamic = 1, .nneeded = 1, .needed = { "libc.so.7" } };  DP(s, 0, 1, 1);
    s = (struct espec){ .osabi = 9, .type = 3, .machine = 62, .cls = 2, .data = 1 };                        DP(s, 0, 1, 1);                    /* static FreeBSD */
    s = (struct espec){ .osabi = 9, .type = 3, .machine = 62, .cls = 2, .data = 1, .dynamic = 1 };          DP(s, 0, 1, 1);
    s = (struct espec){ .osabi = 0, .type = 0xfe10, .machine = 62, .cls = 2, .data = 1 };                   DP(s, 0, 1, 0);                    /* Sony's own type space */
    s = (struct espec){ .osabi = 0, .type = 0xfe18, .machine = 62, .cls = 2, .data = 1, .dynamic = 1, .nneeded = 1, .needed = { "libc.so.6" } };   DP(s, 0, 1, 0);

    /* not x86-64 little-endian ELF64, or malformed: never claimed */
    s = sdk; s.machine = 183;                              DP(s, 0, 0, 0);
    s = sdk; s.cls = 1;                                    DP(s, 0, 0, 0);
    s = sdk; s.data = 2;                                   DP(s, 0, 0, 0);
    s = sdk; s.type = 1;                                   DP(s, 0, 0, 0);                  /* relocatable object */
    s = sdk; s.type = 4;                                   DP(s, 0, 0, 0);                  /* core */
    s = sdk; s.phentsize = 32;                             DP(s, 0, 0, 0);
    s = sdk; s.phnum_override = 25;                        DP(s, 0, 0, 0);                  /* more program headers than the scanner reads */
    s = sdk; s.phnum_override = 0;                         DP(s, 0, 1, 0);
    s = sdk; s.bad_strtab = 1;                             DP(s, 0, 0, 0);                  /* DT_STRTAB outside every PT_LOAD */
    s = sdk;                                               DP(s, 63, 0, 0);                 /* shorter than an ELF header */
    s = sdk;                                               DP(s, 0x5020, 0, 0);             /* file ends inside PT_DYNAMIC */
    s = sdk;                                               DP(s, 0x2000, 0, 0);             /* file ends before the string table */
    {
        static u8 junk[IMG];
        struct mem jm = { junk, 64 };

        memcpy(junk, "#!/bin/sh\n", 10);
        CHECK_EQ(hostx_decide(mem_rd, &jm, 64, junk, &jps5, &info), 0);
        memset(junk, 0xff, 64);
        CHECK_EQ(hostx_decide(mem_rd, &jm, 64, junk, &jps5, &info), 0);
    }

    /* real files: HOSTFS_PS5_ELFS (colon separated, each must be claimed), HOSTFS_LINUX_ELFS (each must not be) */
    {
        char *list;
        unsigned real_ps5 = 0, real_linux = 0;

        if ((e = getenv("HOSTFS_PS5_ELFS")) != NULL && (list = strdup(e)) != NULL) {
            char *sv, *p;

            for (p = strtok_r(list, ":", &sv); p; p = strtok_r(NULL, ":", &sv)) {
                int known, g = decide_file(p, &jps5, &known);

                CHECK(known);
                if (known) { CHECK_EQ(g, 1); real_ps5++; }
            }
            free(list);
        }
        if ((e = getenv("HOSTFS_LINUX_ELFS")) != NULL && (list = strdup(e)) != NULL) {
            char *sv, *p;

            for (p = strtok_r(list, ":", &sv); p; p = strtok_r(NULL, ":", &sv)) {
                int known, g = decide_file(p, &jps5, &known);

                CHECK(known);
                if (known) { CHECK_EQ(g, 0); real_linux++; }
            }
            free(list);
        }
        fprintf(stderr, "recognizer: %u real PS5 payload file(s) claimed, %u real Linux file(s) not claimed\n", real_ps5, real_linux);
    }
}

static void test_exec(void)
{
    struct lkl_host_exec_request r;
    struct lkl_ctl_host_exec_info_args ia = { .size = sizeof(ia) };
    struct lkl_ctl_host_exec_loader_args la = { .size = sizeof(la) };
    char out[16];
    int polls = 0, got_out = 0, got_err = 0, ended = 0;
    static const char args[] = "prog\0one\0", env[] = "A=b";

    be.exec = &ex_bsd;
    r = (struct lkl_host_exec_request){ };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_QUERY, &r), 0);
    CHECK_EQ(r.result, LKL_HOST_EXEC_CAP_PRESENT | LKL_HOST_EXEC_CAP_OUTPUT | LKL_HOST_EXEC_CAP_STATUS);

    CHECK_EQ(ctl(LKL_CTL_HOST_EXEC_INFO, &ia), 0);
    CHECK_EQ(ia.present, 1);
    CHECK_EQ(ia.family, LKL_HEXEC_FAMILY_SPAWN);
    CHECK_EQ(ia.active_family, 0);

    /* a refused path never reaches the backend; a backend error comes back as a Linux errno */
    r = (struct lkl_host_exec_request){ .path = "relative", .args = args, .args_len = 9, .argc = 2, .env = env, .env_len = 4, .envc = 1 };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_START, &r), -22);
    r = (struct lkl_host_exec_request){ .path = "/nonexistent", .args = args, .args_len = 9, .argc = 2, .env = env, .env_len = 4, .envc = 1 };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_START, &r), -2);

    r = (struct lkl_host_exec_request){ .path = "/bin/prog", .args = args, .args_len = 9, .argc = 2, .env = env, .env_len = 4, .envc = 1 };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_START, &r), 0);
    CHECK(r.handle >= 100);
    {
        /* a loader that is not taking the program: -EINPROGRESS with the handle to continue with and the bytes handed over; not counted as a start */
        struct lkl_host_exec_request w = { .path = "/bin/prog", .args = args, .args_len = 9, .argc = 2, .env = env, .env_len = 4, .envc = 1 };

        stuck = 1;
        CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_START, &w), -115);
        CHECK(w.handle == 77 && w.result == 5);
        CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_START, &w), -115);
        stuck = 0;
    }
    for (;;) {
        struct lkl_host_exec_request p = { .handle = r.handle, .buffer = out, .length = sizeof(out) };

        CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_POLL, &p), 0);
        if (p.length) {
            CHECK_EQ(p.length, 4);
            if (p.stream == 1) { CHECK(!memcmp(out, "out\n", 4)); got_out++; CHECK_EQ(got_err, 0); }
            else { CHECK(!memcmp(out, "err\n", 4)); got_err++; CHECK_EQ(got_out, 1); }
        } else if (p.state == LKL_HOST_EXEC_ST_EXITED) {
            CHECK_EQ(p.status, 3 << 8);
            CHECK(got_out == 1 && got_err == 1);                             /* output is delivered before the end */
            ended = 1;
            break;
        }
        if (++polls > 10)
            break;
    }
    CHECK(ended);
    {
        struct lkl_host_exec_request c = { .handle = r.handle };

        CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_CLOSE, &c), 0);
    }
    CHECK_EQ(closed, 1);
    CHECK_EQ(ctl(LKL_CTL_HOST_EXEC_INFO, &ia), 0);
    CHECK_EQ(ia.active_family, LKL_HEXEC_FAMILY_SPAWN);                      /* the first start of the boot claimed the family */
    CHECK(ia.starts == 1 && ia.exits == 1 && ia.failed == 1 && ia.refused == 0);

    /* one loader family per boot: another family is refused with EBUSY and never reaches the backend */
    be.exec = &ex_ps5;
    r = (struct lkl_host_exec_request){ .path = "/bin/prog", .args = args, .args_len = 9, .argc = 2, .env = env, .env_len = 4, .envc = 1 };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_START, &r), -16);
    CHECK_EQ(started, 1);
    CHECK_EQ(ctl(LKL_CTL_HOST_EXEC_INFO, &ia), 0);
    CHECK_EQ(ia.refused, 1);
    be.exec = &ex_bsd;                                                       /* the same family again is fine */
    r = (struct lkl_host_exec_request){ .path = "/bin/prog", .args = args, .args_len = 9, .argc = 2, .env = env, .env_len = 4, .envc = 1 };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_START, &r), 0);
    {
        struct lkl_host_exec_request c = { .handle = r.handle };

        CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_CLOSE, &c), 0);        /* killed before it ended: close frees it */
    }

    /* the controller's declaration: the active family is fixed for the boot */
    la.family = LKL_HEXEC_FAMILY_SPAWN;
    CHECK_EQ(ctl(LKL_CTL_HOST_EXEC_LOADER, &la), 0);
    CHECK_EQ(la.prev, LKL_HEXEC_FAMILY_SPAWN);
    la.family = LKL_HEXEC_FAMILY_OTHER;
    CHECK_EQ(ctl(LKL_CTL_HOST_EXEC_LOADER, &la), LKL_EBUSY);
    la.family = 99;
    CHECK_EQ(ctl(LKL_CTL_HOST_EXEC_LOADER, &la), LKL_EINVAL);

    be.exec = NULL;                                                          /* a backend that cannot run programs */
    r = (struct lkl_host_exec_request){ };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_QUERY, &r), 0);
    CHECK_EQ(r.result, 0);
    r = (struct lkl_host_exec_request){ .path = "/bin/prog" };
    CHECK_EQ(lkl_host_exec_op(NULL, LKL_HOST_EXEC_START, &r), -38);
}

int main(void)
{
    char tmpl[] = "/tmp/lkl-hostfs-XXXXXX";

    if (!mkdtemp(tmpl)) {
        perror("mkdtemp");
        return 2;
    }
    {
        char rp[4096];

        if (!realpath(tmpl, rp) || strlen(rp) >= sizeof(root))
            return 2;
        strcpy(root, rp);
    }
    umask(022);
    test_files();
    test_confinement();
    test_readonly();
    test_probe();
    test_exec();
    test_recognizer();
    {
        char cmd[300];

        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
        if (system(cmd) != 0)
            fails++;
    }
    printf("{\"test\":\"core_host_fs_host\",\"checks\":%d,\"failed\":%d}\n", checks, fails);
    return fails ? 1 : 0;
}
