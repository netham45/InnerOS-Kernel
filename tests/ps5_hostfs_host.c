/*
 * ps5_hostfs_host.c - core/target/ps5/ps5_hostfs.c (compiled in whole) over a mock of the Sony entries it calls, backed by real files.  Checked:
 *   - a data transfer opens with O_DIRECT and runs between the disk gate's begin and end, at most 64 KiB, byte-exact;
 *   - fsync of a file and of a directory reaches kern_fsync;
 *   - a directory listing that is abandoned half way holds no descriptor and no memory, and listings stay complete;
 *   - a host program start never waits for elfldr: a loader that takes nothing answers EINPROGRESS, the image arrives whole once it does, and giving up frees the slot.
 * Output: one JSON line; exit status 0 = all checks passed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../core/target/ps5/ps5_hostfs.c"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;

/* The calling thread: td_retval, then the other fields the backend looks at. */
static struct { long rv; void *proc, *cred; } thread;

/* uio through the kabi offsets set in main(). */
struct muio { struct iovec *iov; int iovcnt; long off, resid; int seg, rw; void *td; };

/* ---- files and directories ---- */
#define NFD 16
#define DIRN 3000
struct mfile { int used, fd, dir, oflags; long off; void *data; };
static struct mfile files[NFD];
static long live_bufs, synced_dirs, synced_files, gate_depth, gate_calls;

static int fds_used(void)
{
    int i, n = 0;

    for (i = 0; i < NFD; i++)
        n += files[i].used;
    return n;
}

static int new_fd(void)
{
    int i;

    for (i = 0; i < NFD; i++)
        if (!files[i].used) {
            memset(&files[i], 0, sizeof(files[i]));
            files[i].used = 1;
            files[i].fd = -1;
            return i;
        }
    return -1;
}

static int m_openat(void *td, int dirfd, const char *path, int seg, int flags, int mode)
{
    int i = new_fd();

    (void)td; (void)dirfd; (void)seg; (void)mode;
    if (i < 0)
        return 24;
    files[i].oflags = flags;
    if (strcmp(path, "/bigdir") == 0) {
        files[i].dir = 1;
    } else {
        files[i].fd = open(path, (flags & 3) == 1 ? O_WRONLY : (flags & 3) == 2 ? O_RDWR : O_RDONLY);
        if (files[i].fd < 0) {
            files[i].used = 0;
            return errno;
        }
    }
    thread.rv = i;
    return 0;
}

static int m_close(void *td, int fd)
{
    (void)td;
    CHECK(files[fd].used);
    if (files[fd].fd >= 0)
        close(files[fd].fd);
    files[fd].used = 0;
    return 0;
}

static int xfer(int fd, struct muio *u, long off, int write)
{
    ssize_t n;

    CHECK(files[fd].used);
    CHECK(files[fd].oflags & 0x10000);          /* FreeBSD O_DIRECT */
    CHECK(gate_depth == 1);
    n = write ? pwritev(files[fd].fd, u->iov, u->iovcnt, off) : preadv(files[fd].fd, u->iov, u->iovcnt, off);
    if (n < 0)
        return errno;
    u->resid -= n;
    return 0;
}
static int m_preadv(void *td, int fd, void *uio, long long off) { (void)td; return xfer(fd, uio, off, 0); }
static int m_pwritev(void *td, int fd, void *uio, long long off) { (void)td; return xfer(fd, uio, off, 1); }

static int m_fsync(void *td, int fd, _Bool full)
{
    struct stat sb;

    (void)td; (void)full;
    CHECK(files[fd].used && fstat(files[fd].fd, &sb) == 0);
    if (S_ISDIR(sb.st_mode))
        synced_dirs++;
    else
        synced_files++;
    return fsync(files[fd].fd) ? errno : 0;
}

/* Entries "eNNNNNN"; the directory offset is the entry index. */
static int m_getdirentries(void *td, int fd, char *buf, u32 count, long *basep, long *resid, int seg)
{
    u32 pos = 0;

    (void)td; (void)resid; (void)seg;
    CHECK(files[fd].used && files[fd].dir);
    *basep = files[fd].off;
    while (files[fd].off < DIRN && pos + 24 <= count) {
        struct hfds_dirent11 *d = (struct hfds_dirent11 *)(buf + pos);

        d->d_fileno = 100 + (u32)files[fd].off;
        d->d_reclen = 24;
        d->d_type = 8;
        d->d_namlen = 7;
        snprintf(d->d_name, 8, "e%06ld", files[fd].off);
        files[fd].off++;
        pos += 24;
    }
    thread.rv = pos;
    return 0;
}

static void *m_malloc(unsigned long n, void *type, int flags) { (void)type; (void)flags; live_bufs++; return malloc(n); }
static void m_free(void *p, void *type) { (void)type; live_bufs--; free(p); }

void lkl_blk_gate_io_begin(struct lkl_blk_gate_io *io, unsigned long long off, unsigned long len, int write)
{
    (void)io; (void)off; (void)write;
    CHECK(len <= 65536);
    gate_depth++;
    gate_calls++;
}
void lkl_blk_gate_io_end(struct lkl_blk_gate_io *io) { (void)io; gate_depth--; }

/* ---- elfldr: a socket whose far end takes `room` more bytes ---- */
static long room, taken;
static int connecting;                          /* sends before the connect finishes */
static char received[2 << 20];
static int sock_nonblock;

static int m_socket(void *td, int domain, int type, int protocol)
{
    int i = new_fd();

    (void)td; (void)domain; (void)protocol;
    if (i < 0)
        return 24;
    sock_nonblock = (type & 0x20000000) != 0;
    files[i].data = &files[i];                  /* the struct socket behind it */
    thread.rv = i;
    return 0;
}

static int m_connectat(void *td, int dirfd, int fd, void *sa)
{
    (void)td; (void)dirfd; (void)fd; (void)sa;
    return sock_nonblock ? 36 : 0;              /* EINPROGRESS */
}

static int m_sosend(void *so, void *to, void *uio, void *top, void *control, int flags, void *td)
{
    struct muio *u = uio;
    long n = u->resid < room ? u->resid : room;

    (void)so; (void)to; (void)top; (void)control; (void)td;
    CHECK((flags & 0x80) && sock_nonblock);     /* never a send that could wait */
    if (connecting) {
        connecting--;
        return 57;                              /* ENOTCONN */
    }
    memcpy(received + taken, u->iov[0].iov_base, n);
    taken += n;
    room -= n;
    u->resid -= n;
    return u->resid ? 35 : 0;                   /* EWOULDBLOCK */
}

static int m_fget(void *td, int fd, const void *rights, void **fpp)
{
    (void)td; (void)rights;
    if (!files[fd].used)
        return 9;
    *fpp = &files[fd];
    return 0;
}

/* A file taken with fget stays after its descriptor is closed: only sockets are kept that way. */
static int m_fdrop(void *fp, void *td) { (void)fp; (void)td; return 0; }
static int m_soreceive(void) { return 35; }

ps5_u64 ps5_fw(enum ps5_fw_id id)
{
    return id == PS5_FW_PS5_OFF_FILE_F_OFFSET ? __builtin_offsetof(struct mfile, off) : 0;
}

ps5_u64 ps5_fw_text(enum ps5_fw_id id, const struct ps5_bases *b)
{
    (void)b;
    return id == PS5_FW_PS5_FUNC_HOSTFS_KERN_GETDIRENTRIES ? (ps5_u64)(unsigned long)m_getdirentries : 0;
}

int ps5_hostview_enter(void *td, struct ps5_hv_token *t) { (void)td; (void)t; return 0; }
void ps5_hostview_leave(void *td, struct ps5_hv_token *t) { (void)td; (void)t; }
int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }

static void stuck(int sig)
{
    static const char msg[] = "FAIL: a host program start waited inside the host for elfldr\n";

    (void)sig;
    if (write(2, msg, sizeof(msg) - 1) < 0)
        _exit(3);
    _exit(1);
}

/* One listing answer from `first`; checks the names and returns the next position, -1 on error. */
static long dir_step(long first, u32 *eof)
{
    char buf[8192];
    struct lkl_hfs_dirent *d = (struct lkl_hfs_dirent *)buf;
    u32 count, used, i;

    if (lkl_ps5_host_fs_ops.readdir(&thread, "/bigdir", first, buf, sizeof(buf), &count, &used, eof))
        return -1;
    for (i = 0; i < count; i++) {
        char want[16];

        snprintf(want, sizeof(want), "e%06ld", first++);
        CHECK(strcmp(d->name, want) == 0);
        d = (struct lkl_hfs_dirent *)((char *)d + d->reclen);
    }
    return first;
}

int main(void)
{
    static char image[1 << 20], data[65536], back[65536];
    struct ps5_bases bases = { 0, 0 };
    char dir[] = "ps5-hostfs-XXXXXX", path[64];
    struct lkl_hfs_iovec iov[2];
    struct lkl_hexec_start s = { .image = image, .image_len = sizeof(image) };
    lkl_u64 done, handle, progress;
    u32 eof = 0;
    long at;
    int i, e, fd;

    signal(SIGALRM, stuck);
    alarm(20);
    lkl_core_imports.kern_openat = (void *)m_openat;
    lkl_core_imports.kern_close = (void *)m_close;
    lkl_core_imports.kern_preadv = (void *)m_preadv;
    lkl_core_imports.kern_pwritev = (void *)m_pwritev;
    lkl_core_imports.kern_fsync = (void *)m_fsync;
    lkl_core_imports.malloc = m_malloc;
    lkl_core_imports.free = m_free;
    lkl_core_imports.kern_socket = (void *)m_socket;
    lkl_core_imports.kern_connectat = (void *)m_connectat;
    lkl_core_imports.sosend = (void *)m_sosend;
    lkl_core_imports.soreceive = (void *)m_soreceive;
    lkl_core_imports.fget = (void *)m_fget;
    lkl_core_imports.fdrop = (void *)m_fdrop;
    lkl_core_kabi.uio_uio_iov = __builtin_offsetof(struct muio, iov);
    lkl_core_kabi.uio_uio_iovcnt = __builtin_offsetof(struct muio, iovcnt);
    lkl_core_kabi.uio_uio_offset = __builtin_offsetof(struct muio, off);
    lkl_core_kabi.uio_uio_resid = __builtin_offsetof(struct muio, resid);
    lkl_core_kabi.uio_uio_segflg = __builtin_offsetof(struct muio, seg);
    lkl_core_kabi.uio_uio_rw = __builtin_offsetof(struct muio, rw);
    lkl_core_kabi.uio_uio_td = __builtin_offsetof(struct muio, td);
    lkl_core_kabi.file_f_data = __builtin_offsetof(struct mfile, data);
    lkl_core_kabi.thread_td_retval = 0;
    lkl_core_kabi.thread_td_proc = sizeof(long);
    ps5_hostfs_bind(&bases);

    /* data transfers */
    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof(path), "%s/f", dir);
    fd = open(path, O_WRONLY | O_CREAT, 0600);
    close(fd);
    for (i = 0; i < (int)sizeof(data); i++)
        data[i] = (char)(i * 11);
    iov[0] = (struct lkl_hfs_iovec){ data, 4096 };
    iov[1] = (struct lkl_hfs_iovec){ data + 4096, sizeof(data) - 4096 };
    CHECK(lkl_ps5_host_fs_ops.write(&thread, path, 0, iov, 2, &done) == 0 && done == sizeof(data));
    iov[0].base = back;
    iov[1].base = back + 4096;
    CHECK(lkl_ps5_host_fs_ops.read(&thread, path, 0, iov, 2, &done) == 0 && done == sizeof(data));
    CHECK(memcmp(data, back, sizeof(data)) == 0);
    CHECK(gate_calls == 2 && gate_depth == 0);

    /* fsync */
    CHECK(lkl_ps5_host_fs_ops.fsync(&thread, path) == 0);
    CHECK(lkl_ps5_host_fs_ops.fsync(&thread, dir) == 0);
    CHECK(synced_files == 1 && synced_dirs == 1);
    CHECK(fds_used() == 0);
    unlink(path);
    rmdir(dir);

    /* abandoned listings */
    for (i = 0; i < 12; i++) {
        thread.proc = (void *)(long)(100 + i);   /* a process that never comes back */
        at = dir_step(0, &eof);
        CHECK(at > 0 && !eof);
        CHECK(dir_step(at, &eof) > at);
    }
    CHECK(fds_used() == 0);
    CHECK(live_bufs == 0);
    for (at = 0, eof = 0; at >= 0 && !eof;)
        at = dir_step(at, &eof);
    CHECK(at == DIRN && fds_used() == 0 && live_bufs == 0);

    /* a loader that takes part of the program and then nothing */
    for (i = 0; i < (int)sizeof(image); i++)
        image[i] = (char)(i * 17 + 1);
    connecting = 1;
    room = 100000;
    handle = 0;
    e = lkl_ps5_host_exec_ops.start(&thread, &s, &handle, &progress);
    CHECK(e == 36 && handle != 0 && progress == 0);             /* not connected yet */
    e = lkl_ps5_host_exec_ops.start(&thread, &s, &handle, &progress);
    CHECK(e == 36 && progress == 100000);
    e = lkl_ps5_host_exec_ops.start(&thread, &s, &handle, &progress);
    CHECK(e == 36 && progress == 100000);
    room = sizeof(received);
    CHECK(lkl_ps5_host_exec_ops.start(&thread, &s, &handle, &progress) == 0);
    CHECK(taken == sizeof(image) && memcmp(received, image, sizeof(image)) == 0);
    CHECK(lkl_ps5_host_exec_ops.close(&thread, handle) == 0);

    /* starts that are given up leave nothing behind (there are 8 slots) */
    for (i = 0; i < 20; i++) {
        room = 0;
        taken = 0;
        handle = 0;
        CHECK(lkl_ps5_host_exec_ops.start(&thread, &s, &handle, &progress) == 36);
        CHECK(lkl_ps5_host_exec_ops.close(&thread, handle) == 0);
    }
    CHECK(fds_used() == 0);

    printf("{\"test\":\"ps5_hostfs_host\",\"gate_calls\":%ld,\"fails\":%d}\n", gate_calls, fails);
    return fails ? 1 : 0;
}
