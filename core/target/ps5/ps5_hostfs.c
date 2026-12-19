/*
 * ps5_hostfs.c - the PS5 backend of host programs (docs/HOST_FS.md "PS5").  Position independent, no libc; uses only imports the stage already binds
 * (kern_openat / kern_preadv / kern_close for the file, kern_socket / kern_connectat / kern_sendit for the loader), so it needs no firmware fact of its own.
 *
 *   probe  lkl_hexec_probe_ps5: ET_SCE_* types and the FreeBSD OS/ABI.
 *   start  the program is handed to elfldr, the console's ELF loader: connect to 127.0.0.1:9021, send the file's bytes, close.  elfldr starts it and says nothing back.
 *          The loader family is LKL_HEXEC_FAMILY_ELFLDR: the core refuses a start when another family was active this boot (host_fs.c).
 *   poll   elfldr relays neither output nor status, so none of it exists here: the program is found as the process that appeared after the hand-over (the host
 *          backend's process list before and after), and its end is that process disappearing.  The status is reported as 0; stdout / stderr are not relayed
 *          (caps: neither LKL_HEXEC_CAP_OUTPUT nor LKL_HEXEC_CAP_STATUS).  A program that never shows up within LOOK_MS is reported as ended.
 *
 * The host FILE TREE is not provided on the PS5 yet (ps5_hostbe.c leaves .fs NULL, the guest gets ENOSYS): stat, directory reads and the namespace calls need Sony
 * kernel entries (kern_statat, kern_getdirentries, kern_mkdirat, ...) that no firmware table binds; see the document.  Nothing here has run on the console.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_host_backend.h"
#include <stddef.h>
#include "lkl_host_exec.h"
#include "lkl_hexec_probe.h"
#include "ps5_hostfs.h"

#define ELFLDR_PORT   9021
#define MAX_ELF_BYTES (64u << 20)
#define CHUNK         (64u * 1024u)
#define MAX_PROGS     4
#define MAX_PIDS      512
#define LOOK_MS       3000u
#define FB_AF_INET    2
#define FB_SOCK_STREAM 1
#define FB_AT_FDCWD   (-100)
#define FB_O_RDONLY   0
#define FB_MSG_NOSIGNAL 0x00020000
#define UIOSEG_SYS    1

struct fb_sockaddr_in { lkl_u8 len, family; lkl_u16 port; lkl_u32 addr; lkl_u8 zero[8]; };
struct fb_iovec { void *base; unsigned long len; };
struct fb_msghdr { void *name; lkl_u32 namelen, pad0; struct fb_iovec *iov; int iovlen, pad1; void *control; lkl_u32 controllen; int flags; };
_Static_assert(sizeof(struct fb_msghdr) == 48, "FreeBSD amd64 struct msghdr");
_Static_assert(sizeof(struct fb_sockaddr_in) == 16, "FreeBSD struct sockaddr_in");

struct prog {
    lkl_u64 handle;                     /* nonzero while in use */
    lkl_u32 pid;                        /* the process found after the hand-over; 0 = not seen yet */
    lkl_u64 started_ms;
    lkl_u32 nbase;
    lkl_u32 base[MAX_PIDS];             /* the host's pids before the hand-over */
};
static struct prog progs[MAX_PROGS];
static lkl_u32 prog_gen;
static lkl_u32 prog_lock;

static void plock(void) { while (__atomic_exchange_n(&prog_lock, 1, __ATOMIC_ACQUIRE)) ; }
static void punlock(void) { __atomic_store_n(&prog_lock, 0, __ATOMIC_RELEASE); }

static lkl_u64 now_ms(void)
{
    struct { lkl_s64 sec, nsec; } ts;

    lki->nanouptime(&ts);
    return (lkl_u64)ts.sec * 1000u + (lkl_u64)ts.nsec / 1000000u;
}

static long td_rv0(void *td) { return *(volatile long *)((char *)td + lkl_core_kabi.thread_td_retval); }

static int ph_probe(const lkl_u8 *hdr, lkl_u32 len) { return lkl_hexec_probe_ps5(hdr, len); }

static int host_pids(lkl_u32 *pids, lkl_u32 max, lkl_u32 *n)
{
    const struct lkl_host_backend *be = lkl_host_backend();
    lkl_u32 total = 0;
    int e;

    *n = 0;
    if (be == NULL || be->proc_list == NULL)
        return LKL_ENOSYS;
    e = be->proc_list(0, pids, max, &total);
    if (e == 0)
        *n = total < max ? total : max;
    return e;
}

/* Send the whole file at @path to elfldr.  Returns 0 or an errno. */
static int send_to_elfldr(void *td, const char *path)
{
    struct fb_sockaddr_in sa;
    struct fb_msghdr mh;
    struct fb_iovec iov;
    static lkl_u8 buf[CHUNK];           /* one hand-over at a time (prog_lock) */
    lkl_u64 off = 0;
    int fd = -1, sock = -1, e;

    e = lki->kern_openat(td, FB_AT_FDCWD, path, UIOSEG_SYS, FB_O_RDONLY, 0);
    if (e)
        return e;
    fd = (int)td_rv0(td);
    e = lki->kern_socket(td, FB_AF_INET, FB_SOCK_STREAM, 0);
    if (e)
        goto out;
    sock = (int)td_rv0(td);
    lkl_zero(&sa, sizeof(sa));
    sa.len = sizeof(sa);
    sa.family = FB_AF_INET;
    sa.port = (lkl_u16)(((ELFLDR_PORT & 0xff) << 8) | (ELFLDR_PORT >> 8));
    sa.addr = 0x0100007fu;              /* 127.0.0.1, network order on a little-endian host */
    e = lki->kern_connectat(td, FB_AT_FDCWD, sock, &sa);
    if (e)
        goto out;
    for (;;) {
        lkl_u8 uio[160];
        long got;

        iov.base = buf;
        iov.len = CHUNK;
        lkl_zero(uio, sizeof(uio));
        /* kern_preadv wants a struct uio: built through the kabi layout (core/dev/dev_blk_file.c does the same) */
        *(void **)(uio + lkl_core_kabi.uio_uio_iov) = &iov;
        *(int *)(uio + lkl_core_kabi.uio_uio_iovcnt) = 1;
        *(lkl_s64 *)(uio + lkl_core_kabi.uio_uio_offset) = (lkl_s64)off;
        *(lkl_s64 *)(uio + lkl_core_kabi.uio_uio_resid) = CHUNK;
        *(int *)(uio + lkl_core_kabi.uio_uio_segflg) = UIOSEG_SYS;
        *(int *)(uio + lkl_core_kabi.uio_uio_rw) = 0;           /* UIO_READ */
        *(void **)(uio + lkl_core_kabi.uio_uio_td) = td;
        e = lki->kern_preadv(td, fd, uio, (lkl_s64)off);
        if (e)
            goto out;
        got = CHUNK - *(lkl_s64 *)(uio + lkl_core_kabi.uio_uio_resid);
        if (got <= 0)
            break;
        if (off + (lkl_u64)got > MAX_ELF_BYTES) {
            e = LKL_EINVAL;
            goto out;
        }
        off += (lkl_u64)got;
        iov.len = (unsigned long)got;
        lkl_zero(&mh, sizeof(mh));
        mh.iov = &iov;
        mh.iovlen = 1;
        e = lki->kern_sendit(td, sock, &mh, FB_MSG_NOSIGNAL, NULL, UIOSEG_SYS);
        if (e)
            goto out;
    }
out:
    if (sock >= 0)
        (void)lki->kern_close(td, sock);
    if (fd >= 0)
        (void)lki->kern_close(td, fd);
    return e;
}

static int ph_start(void *td, const struct lkl_hexec_start *s, lkl_u64 *handle)
{
    struct prog *p = NULL;
    lkl_u32 i, n;
    int e;

    if (lki->kern_openat == NULL || lki->kern_socket == NULL || lki->kern_connectat == NULL || lki->kern_sendit == NULL || lki->kern_preadv == NULL)
        return LKL_ENOSYS;
    plock();
    for (i = 0; i < MAX_PROGS; i++)
        if (progs[i].handle == 0) {
            p = &progs[i];
            p->handle = ~0ull;          /* reserved */
            break;
        }
    punlock();
    if (p == NULL)
        return LKL_EAGAIN;
    p->pid = 0;
    e = host_pids(p->base, MAX_PIDS, &n);
    p->nbase = e ? 0 : n;
    e = send_to_elfldr(td, s->path);    /* argv / envp are not forwarded: elfldr's protocol carries only the image */
    if (e) {
        p->handle = 0;
        return e;
    }
    p->started_ms = now_ms();
    plock();
    p->handle = (lkl_u64)(p - progs + 1) | ((lkl_u64)(++prog_gen) << 8);
    *handle = p->handle;
    punlock();
    return 0;
}

static int pid_in(const lkl_u32 *v, lkl_u32 n, lkl_u32 pid)
{
    lkl_u32 i;

    for (i = 0; i < n; i++)
        if (v[i] == pid)
            return 1;
    return 0;
}

static int ph_poll(void *td, lkl_u64 handle, struct lkl_hexec_poll *p)
{
    static lkl_u32 now[MAX_PIDS];       /* serialised by prog_lock */
    struct prog *g;
    lkl_u32 n, i;
    int e;

    (void)td;
    p->out_len = 0;
    p->state = LKL_HEXEC_ST_RUNNING;
    p->status = 0;
    if ((handle & 0xff) == 0 || (handle & 0xff) > MAX_PROGS)
        return LKL_EINVAL;
    g = &progs[(handle & 0xff) - 1];
    plock();
    if (g->handle != handle) {
        punlock();
        return LKL_EINVAL;
    }
    e = host_pids(now, MAX_PIDS, &n);
    if (e) {
        punlock();
        return e;
    }
    if (g->pid == 0) {
        for (i = 0; i < n; i++)
            if (!pid_in(g->base, g->nbase, now[i])) {
                g->pid = now[i];
                break;
            }
        if (g->pid == 0 && now_ms() - g->started_ms > LOOK_MS)
            p->state = LKL_HEXEC_ST_EXITED;     /* never appeared: finished (or failed) before we could see it */
    } else if (!pid_in(now, n, g->pid))
        p->state = LKL_HEXEC_ST_EXITED;
    punlock();
    return 0;
}

static int ph_close(void *td, lkl_u64 handle)
{
    (void)td;
    if ((handle & 0xff) == 0 || (handle & 0xff) > MAX_PROGS)
        return LKL_EINVAL;
    plock();
    if (progs[(handle & 0xff) - 1].handle == handle)
        progs[(handle & 0xff) - 1].handle = 0;      /* elfldr offers no way to kill the program: the handle is just forgotten */
    punlock();
    return 0;
}

const struct lkl_host_exec_ops lkl_ps5_host_exec_ops = {
    .caps = 0,
    .family = LKL_HEXEC_FAMILY_ELFLDR,
    .probe = ph_probe,
    .start = ph_start,
    .poll = ph_poll,
    .close = ph_close,
};
