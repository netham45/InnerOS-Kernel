/*
 * dev_gpu_vtest.c - the FreeBSD-side vtest-4 CLIENT of the virtio-gpu device.  See dev_gpu.h for the contract.
 *
 * Calls normally run on lkl-gpu; only a scanout TRANSFER_GET on a separately prepared connection runs on its dedicated readback executor.  Both threads belong to the
 * core kproc and use its descriptor table.  The socket is a BLOCKING AF_UNIX stream socket with
 * SO_RCVTIMEO/SO_SNDTIMEO of GPU_SLICE_MS: a blocked send/receive wakes up every slice to look at "stop / DEAD / the step's deadline" (cfg.io_timeout_ms without
 * progress), so a stuck server delays teardown by at most one slice and never hangs a step for ever.  Doorbell readiness is NOT handled here (kqueue, dev_gpu.c).
 * Replies are read byte-exact; descriptors that arrive with data (SCM_RIGHTS, the 1-byte "descriptor message" of the vtest server) are collected into c->fds.
 * Nothing here prints.
 */
#include "dev_gpu.h"
#include "lkl_ft.h"
#include "lkl_mw.h"
#include "lkl_hostwait.h"

#define KB (dev_kabi)

struct fb_iovec { void *base; unsigned long len; };
struct fb_msghdr {
    void *name;
    unsigned namelen, pad0;
    struct fb_iovec *iov;
    int iovlen, pad1;
    void *control;
    unsigned controllen;
    int flags;
};
_Static_assert(sizeof(struct fb_msghdr) == 48 && sizeof(struct fb_iovec) == 16, "amd64 msghdr/iovec");
struct fb_sockaddr_un {
    u8 len, family;
    char path[104];
};
_Static_assert(sizeof(struct fb_sockaddr_un) == 106, "FreeBSD sockaddr_un");
struct fb_timeval { lkl_s64 sec, usec; };

#define VT_IOV_CHUNK (256u * 1024u)
#define VT_SOCKBUF   (256 * 1024)

static u64
vt_now_ms(void)
{
    struct { lkl_s64 sec, nsec; } ts;

    DK(nanouptime)(&ts);
    return (u64)ts.sec * 1000u + (u64)ts.nsec / 1000000u;
}

static long
td_rv0(void *td)
{
    return *(volatile long *)((char *)td + KB->thread_td_retval);
}

/* A step that could not make progress: GB_ECANCELED when the device stops, the core is DEAD or the server's process is exiting, GB_ETIMEDOUT when the deadline passed, else 0 (keep waiting). */
static int
vt_expired(struct gpu_dev *g, const struct vt_conn *c, u64 deadline)
{
    if ((!c->teardown && gpu_should_abort(g)) || __atomic_load_n(&lkl_host_donor_exiting, __ATOMIC_ACQUIRE))
        return GB_ECANCELED;
    if (vt_now_ms() >= deadline) {
        GST_ADD(g, io_timeouts, 1);
        return GB_ETIMEDOUT;
    }
    return 0;
}

/* The step's cutoff.  Connect / handshake / capset probes are bounded by cfg.io_timeout_ms (and the probe cutoff).  Once CONTEXT_INIT went out the connection is established and a
 * step has NO deadline: GPU work takes as long as it takes, and a deadline here turned one stalled gpud into the loss of every context.  EOF, a socket error, a device stop or DEAD
 * still end a step at once (checked every slice). */
static u64
vt_deadline(struct gpu_dev *g, const struct vt_conn *c)
{
    u64 deadline = c->established ? ~(u64)0 : vt_now_ms() + g->cfg.io_timeout_ms;

    return c->probe_deadline_ms && c->probe_deadline_ms < deadline ?
        c->probe_deadline_ms : deadline;
}

/* ---- descriptors ------------------------------------------------------------------------------------------------------------------------------- */

void
vt_fd_close(struct gpu_dev *g, int fd)
{
    if (fd < 0)
        return;
    (void)DK(kern_close)(dev_curthread(), fd);
    GST_SUB(g, native_fds, 1);
}

/* Walk and free a received control mbuf chain (the same pattern as bridge.c rights_collect): soreceive installed every SCM_RIGHTS descriptor into OUR table, each must be
 * closed exactly once.  They are queued in c->fds; more than VT_MAX_FDS is a protocol violation (the extra are closed, the connection is dropped by the caller). */
static void
vt_collect(struct gpu_dev *g, struct vt_conn *c, void *control)
{
    void *m, *next;

    for (m = control; m != NULL; m = next) {
        const u8 *d = *(const u8 *const *)((const u8 *)m + KB->mbuf_m_data);
        long len = *(const int *)((const u8 *)m + KB->mbuf_m_len);
        long off = 0;

        next = *(void *const *)((const u8 *)m + KB->mbuf_m_next);
        while (d != NULL && off + 12 <= len) {
            u32 clen;
            int level, type;

            dev_memcpy(&clen, d + off, 4);
            dev_memcpy(&level, d + off + 4, 4);
            dev_memcpy(&type, d + off + 8, 4);
            if (clen < 12 || (long)clen > len - off)
                break;
            if (level == GB_SOL_SOCKET && type == GB_SCM_RIGHTS && clen > 16) {
                u32 n = (clen - 16) / 4, i;

                for (i = 0; i < n; i++) {
                    int fd;

                    dev_memcpy(&fd, d + off + 16 + 4 * i, 4);
                    GST_ADD(g, native_fds, 1);
                    if (c->nfds < VT_MAX_FDS) {
                        c->fds[c->nfds++] = fd;
                    } else {
                        vt_fd_close(g, fd);
                        c->violation = 1;
                    }
                }
            }
            off += (long)((clen + 7u) & ~7u);
        }
    }
    DK(m_freem)(control);
}

/* ---- byte transport ---------------------------------------------------------------------------------------------------------------------------- */

#if LKL_TARGET_GPU_CTX_TRACE
#define VT_TX_ADD(c, n) ((c)->tx_bytes += (u64)(n))
#define VT_RX_ADD(c, n) ((c)->rx_bytes += (u64)(n))
/* Which connection: the device anchor, a guest context's (its id) or another (readback / scanout). */
static const char *
vt_conn_name(struct gpu_dev *g, const struct vt_conn *c, u32 *id)
{
    const char *p = (const char *)c, *lo = (const char *)g->ctx, *hi = (const char *)(g->ctx + GPU_CTX_TABLE);

    *id = 0;
    if (c == &g->virgl_anchor)
        return "anchor";
    if (p >= lo && p < hi) {
        *id = ((const struct gpu_ctx *)(p - __builtin_offsetof(struct gpu_ctx, c)))->id;
        return "ctx";
    }
    return "other";
}

static u32 vt_stall_lines;

static u64 vt_stall_delay(u32 stage)
{
    return stage == 0 ? 1000u : 5000u + (u64)(stage - 1) * 30000u;
}

/* Report at 1 s, 5 s and every 30 s thereafter, skipping missed checkpoints
 * if the caller woke late. Byte totals can be matched to the server's close
 * record. Bounded to 64 lines per boot. */
static void
vt_stall_note(struct gpu_dev *g, struct vt_conn *c, u64 start_ms, u32 *stage)
{
    u64 waited = vt_now_ms() - start_ms;
    u32 id;
    const char *nm;

    if (waited < vt_stall_delay(*stage))
        return;
    *stage = waited < 5000u ? 1 : 2 + (u32)((waited - 5000u) / 30000u);
    if (vt_stall_lines >= 64u)
        return;
    vt_stall_lines++;
    c->stall_logged++;
    nm = vt_conn_name(g, c, &id);
    lkl_printf("ps5: gpu vtest stall conn=%s id=%u fd=%d waited_ms=%llu op=0x%x tx_cmds=%u tx_bytes=%llu rx_bytes=%llu pending=%d\n", nm, id, c->fd, (unsigned long long)waited, c->trace_cmd,
               c->tx_cmds, (unsigned long long)c->tx_bytes, (unsigned long long)c->rx_bytes, vt_fixed_active(c));
}

/* At close: the anchor, and any connection that stalled, say what they sent and read in total. */
static void
vt_close_note(struct gpu_dev *g, struct vt_conn *c)
{
    u32 id;
    const char *nm = vt_conn_name(g, c, &id);

    if (c->fd < 0 || vt_stall_lines >= 64u || (c->stall_logged == 0 && c != &g->virgl_anchor))
        return;
    vt_stall_lines++;
    lkl_printf("ps5: gpu vtest close conn=%s id=%u fd=%d tx_cmds=%u tx_bytes=%llu rx_bytes=%llu stalls=%u\n", nm, id, c->fd, c->tx_cmds, (unsigned long long)c->tx_bytes,
               (unsigned long long)c->rx_bytes, c->stall_logged);
}
#else
#define VT_TX_ADD(c, n) ((void)0)
#define VT_RX_ADD(c, n) ((void)0)
#endif

#if LKL_PF
static u32 vt_pf_serial;

static void
vt_pf_cmd(struct gpu_dev *g, struct vt_conn *c, u32 op)
{
    u64 t = gpu_pf_stamp(), job;

    c->pf_op = op;
    ++c->pf_ordinal;
    if (!t)
        return;
    job = c->pf_job;
    if (job == 0 && dev_curthread() == __atomic_load_n(&g->worker_td, __ATOMIC_ACQUIRE))
        job = g->pf_worker_job;
    if (job)
        GPU_PF_REC(GPU_JOB_VTEST, t, job, gpu_pf_pair(c->pf_conn, c->pf_ordinal), 0);
}

#define VT_PF_IO(kind, c, t, e, bytes) \
    do { if ((c)->pf_op) GPU_PF_SPAN((kind), (t), gpu_pf_pair((c)->pf_conn, (c)->pf_ordinal), \
                gpu_pf_pair((c)->pf_ctx, (c)->pf_op), gpu_pf_pair((u32)(e), (u32)(bytes))); } while (0)
#else
#define VT_PF_IO(kind, c, t, e, bytes) ((void)0)
#endif

/* One send system call; kernel sendit sets retval for a partial success. */
static int
vt_send_some(struct vt_conn *c, const void *buf, u32 len, u32 *sent, int flags)
{
    struct fb_iovec iov = { .base = (void *)buf, .len = len };
    struct fb_msghdr mh = { .iov = &iov, .iovlen = 1 };
    void *td = dev_curthread();
    GPU_PF_VAR(pf_t, c->pf_op ? gpu_pf_stamp() : 0);
    const int hw = lkl_hw_enter(LKL_HW_GPUSEND, td);     /* a send that stops half way through a request is reported with the wait it is in (gpu-send-long) */
    int e = DK(kern_sendit)(td, c->fd, &mh, GB_MSG_NOSIGNAL | flags, NULL, (int)KB->k_UIO_SYSSPACE);
    long n;

    lkl_hw_leave(hw);

    if (e == 0) {
        n = td_rv0(td);
        if (n <= 0 || (u64)n > len)
            e = GB_EPIPE;
    }
    VT_PF_IO(GPU_VTEST_SEND, c, pf_t, e, e == 0 ? n : 0);
    if (e != 0)
        return e;
    *sent = (u32)n;
    VT_TX_ADD(c, n);
    return 0;
}

/* One send of a connection inside a gpu_hold region: a socket that would block the send gives the device to another thread first. */
static int
vt_send_yield(struct gpu_dev *g, struct vt_conn *c, const void *buf, u32 len, u32 *sent)
{
    int e = vt_send_some(c, buf, len, sent, GB_MSG_DONTWAIT);

    if (e != GB_EAGAIN)
        return e;
    if (!gpu_yield(g, c->hold))
        return vt_send_some(c, buf, len, sent, 0);
    {
        const u64 deadline = vt_deadline(g, c);

        do
            e = vt_send_some(c, buf, len, sent, 0);
        while ((e == GB_EAGAIN || e == GB_EINTR || e == DEV_B_ERESTART) && vt_expired(g, c, deadline) == 0);
    }
    gpu_resume(g);
    return e;
}

static int
vt_send_io(struct gpu_dev *g, struct vt_conn *c, const void *buf, u64 len)
{
    u64 deadline = vt_deadline(g, c);
    const u8 *p = buf;

    while (len != 0) {
        u32 n;
        int e;

        if (c->probe_deadline_ms && vt_now_ms() >= c->probe_deadline_ms) {
            VT_TRACE_FAIL(c, "send/probe-timeout", GB_ETIMEDOUT);
            return vt_expired(g, c, c->probe_deadline_ms);
        }
        if (c->hold != NULL)
            e = vt_send_yield(g, c, p, len > VT_IOV_CHUNK ? VT_IOV_CHUNK : (u32)len, &n);
        else
            e = vt_send_some(c, p, len > VT_IOV_CHUNK ? VT_IOV_CHUNK : (u32)len, &n, 0);
        if (e == 0) {
            p += n;
            len -= (u64)n;
            /* Legacy sends keep the existing sliding progress deadline. */
            deadline = vt_deadline(g, c);
            continue;
        }
        if (e == GB_EAGAIN || e == GB_EINTR || e == DEV_B_ERESTART) {
            int x = vt_expired(g, c, deadline);

            if (x != 0) {
                VT_TRACE_FAIL(c, x == GB_ECANCELED ? "send/cancel" : "send/timeout", x);
                return x;
            }
            continue;
        }
        VT_TRACE_FAIL(c, "send/io", e);
        return e;
    }
    return 0;
}

/* Function timers: one send to the renderer's vtest socket (a full socket buffer waits here). */
int
vt_send(struct gpu_dev *g, struct vt_conn *c, const void *buf, u64 len)
{
    lkl_u64 ft0 = lkl_ft_tsc();
    int e;

    if (c->settle != NULL) {
        e = c->settle(g, c);                /* a SUBMIT_STATUS reply is still due: replies come in command order, so it is read (and its submit completed) before anything else is sent */
        if (e != 0)
            return e;
    }
    e = vt_send_io(g, c, buf, len);

    LKL_FT_END("gpu.vt_send", ft0);
    return e;
}

/* One soreceive of at most `want` bytes (blocking up to a slice).  0 with *got > 0, GB_EAGAIN on a slice timeout, GB_ECONNRESET on EOF, or the error. */
static int
vt_recv_some_flags(struct gpu_dev *g, struct vt_conn *c, void *buf, u32 want, u32 *got, int flags)
{
    void *td = dev_curthread();
    u8 uiob[160] __attribute__((aligned(8)));
    struct fb_iovec iov;
    void *control = NULL;
    int e;
    long resid;

    iov.base = buf;
    iov.len = want;
    dev_memset(uiob, 0, sizeof(uiob));
    *(void **)(uiob + KB->uio_uio_iov) = &iov;
    *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
    *(long long *)(uiob + KB->uio_uio_offset) = 0;
    *(long *)(uiob + KB->uio_uio_resid) = (long)want;
    *(int *)(uiob + KB->uio_uio_segflg) = (int)KB->k_UIO_SYSSPACE;
    *(int *)(uiob + KB->uio_uio_rw) = 0;                /* UIO_READ */
    *(void **)(uiob + KB->uio_uio_td) = td;
    {   /* a blocking receive of the vtest socket (SO_RCVTIMEO = one slice): the time it slept, and whether the slice ran out (EAGAIN); the kernel's sbwait owns the wake, so no missed wake is claimed */
        lkl_u64 w0 = lkl_mw_now(), w1;
        GPU_PF_VAR(pf_t, c->pf_op ? gpu_pf_stamp() : 0);

        e = DK(soreceive)(c->so, NULL, uiob, NULL, &control, &flags);
        w1 = lkl_mw_now();
        VT_PF_IO(GPU_VTEST_RECV, c, pf_t, e,
                 e == 0 ? want - (u32)*(long *)(uiob + KB->uio_uio_resid) : 0);
        lkl_mw_wait_done(LKL_MW_SITE("gpu.vtest_recv"), w1 >= w0 ? w1 - w0 : 0, e == GB_EAGAIN);
    }
    if (control != NULL)
        vt_collect(g, c, control);
    if (e != 0) {
        if (e != GB_EAGAIN && e != GB_EINTR && e != DEV_B_ERESTART)
            VT_TRACE_FAIL(c, "receive/io", e);
        return e;
    }
    resid = *(long *)(uiob + KB->uio_uio_resid);
    *got = want - (u32)resid;
    VT_RX_ADD(c, *got);
    if (*got == 0) {
        VT_TRACE_FAIL(c, "receive/peer-EOF", GB_ECONNRESET);
        return GB_ECONNRESET;                           /* EOF: the server closed its end */
    }
    return 0;
}

int
vt_recv_some(struct gpu_dev *g, struct vt_conn *c, void *buf, u32 want, u32 *got)
{
    return vt_recv_some_flags(g, c, buf, want, got, 0);
}

/* One receive of a connection inside a gpu_hold region: with nothing to read yet, the device goes to another thread while this one waits. */
static int
vt_recv_yield(struct gpu_dev *g, struct vt_conn *c, void *buf, u32 want, u32 *got)
{
    int e = vt_recv_some_flags(g, c, buf, want, got, GB_MSG_DONTWAIT);

    if (e != GB_EAGAIN)
        return e;
    if (!gpu_yield(g, c->hold))
        return vt_recv_some(g, c, buf, want, got);
    {
        const u64 deadline = vt_deadline(g, c);

        do
            e = vt_recv_some(g, c, buf, want, got);
        while ((e == GB_EAGAIN || e == GB_EINTR || e == DEV_B_ERESTART) && vt_expired(g, c, deadline) == 0);
    }
    gpu_resume(g);
    return e;
}

static int
vt_recv_io(struct gpu_dev *g, struct vt_conn *c, void *buf, u32 len)
{
    u8 *p = buf;
    u64 deadline = vt_deadline(g, c);
#if LKL_TARGET_GPU_CTX_TRACE
    u64 wait0 = vt_now_ms();
    u32 stall_stage = 0;
#endif

    while (len != 0) {
        u32 got = 0;
        int e;

        if (c->probe_deadline_ms && vt_now_ms() >= c->probe_deadline_ms) {
            VT_TRACE_FAIL(c, "receive/probe-timeout", GB_ETIMEDOUT);
            return vt_expired(g, c, c->probe_deadline_ms);
        }
        e = c->hold != NULL ? vt_recv_yield(g, c, p, len, &got) : vt_recv_some(g, c, p, len, &got);

        if (e == 0) {
            p += got;
            len -= got;
            deadline = vt_deadline(g, c);
            continue;
        }
        if (e == GB_EAGAIN || e == GB_EINTR || e == DEV_B_ERESTART) {
            int x = vt_expired(g, c, deadline);

            if (x != 0) {
                VT_TRACE_FAIL(c, x == GB_ECANCELED ? "receive/cancel" : "receive/timeout", x);
                return x;
            }
#if LKL_TARGET_GPU_CTX_TRACE
            vt_stall_note(g, c, wait0, &stall_stage);
#endif
            gpu_wait_service(g);                        /* the slice ran out: the cursor must not wait for the server's reply */
            continue;
        }
        return e;
    }
    if (c->violation) {
        VT_TRACE_FAIL(c, "receive/extra-fds", GB_EPROTO);
        return GB_EPROTO;
    }
    return 0;
}

/* Function timers: the wait for the renderer's reply (blocking soreceive slices until `len` bytes arrived): the time a command spends blocked on the host renderer. */
static int
vt_recv(struct gpu_dev *g, struct vt_conn *c, void *buf, u32 len)
{
    lkl_u64 ft0 = lkl_ft_tsc();
    int e = vt_recv_io(g, c, buf, len);

    LKL_FT_END("gpu.reply_wait", ft0);
    return e;
}

/* ---- connection --------------------------------------------------------------------------------------------------------------------------------- */

void
vt_close(struct gpu_dev *g, struct vt_conn *c)
{
    void *td = dev_curthread();
    u32 i;

#if LKL_TARGET_GPU_CTX_TRACE
    vt_close_note(g, c);
#endif
    for (i = 0; i < c->nfds; i++)
        vt_fd_close(g, c->fds[i]);
    c->nfds = 0;
    if (c->fd >= 0) {
        (void)DK(kern_close)(td, c->fd);
        GST_SUB(g, native_fds, 1);
        c->fd = -1;
    }
    if (c->fp != NULL) {
        (void)DK(fdrop)(c->fp, td);
        c->fp = NULL;
    }
    c->so = NULL;
    c->violation = 0;
    c->fixed.len = 0;
    c->settle = NULL;
}

static void vt_server_note(struct gpu_dev *g, struct vt_conn *c);

int
vt_connect(struct gpu_dev *g, struct vt_conn *c)
{
    int e = vt_connect_at(g, c, g->dir_fd, g->cfg.socket_name);

    if (e == 0)
        vt_server_note(g, c);
    return e;
}

/* FreeBSD struct xucred (LOCAL_PEERCRED): the pid shares a union with a pointer, at offset 80. */
struct fb_xucred {
    u32 version, uid;
    u16 ngroups, pad0;
    u32 groups[16];
    u32 pad1;
    int pid;
    u32 pad2;
};
_Static_assert(sizeof(struct fb_xucred) == 88 && __builtin_offsetof(struct fb_xucred, pid) == 80, "FreeBSD xucred");

/* The process at the other end of a new server connection: the one that listened (gpud). */
static void
vt_server_note(struct gpu_dev *g, struct vt_conn *c)
{
    struct fb_xucred cr;
    unsigned int len = sizeof(cr);
    int e = GB_ENOSYS;
    u32 i;

    dev_memset(&cr, 0, sizeof(cr));
    if (DK(kern_getsockopt) != NULL)
        e = DK(kern_getsockopt)(dev_curthread(), c->fd, GB_SOL_LOCAL, GB_LOCAL_PEERCRED, &cr, (int)KB->k_UIO_SYSSPACE, &len);
    if (e == 0 && len == sizeof(cr) && cr.version == 0 && cr.pid > 0) {
        for (i = 0; i < GPU_SRV_PIDS; i++) {        /* the worker and the readback executor connect: a slot is claimed once */
            int cur = __atomic_load_n(&g->srv_pid[i], __ATOMIC_ACQUIRE);

            if (cur == 0 && __atomic_compare_exchange_n(&g->srv_pid[i], &cur, cr.pid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return;
            if (cur == cr.pid)
                return;
        }
    }
    __atomic_store_n(&g->srv_pid_unknown, 1, __ATOMIC_RELEASE);   /* a server we cannot name (or one more than fits): its exit can never be told */
}

int
vt_server_gone(struct gpu_dev *g)
{
    u32 i, n = 0;

    if (__atomic_load_n(&lkl_host_donor_exiting, __ATOMIC_ACQUIRE))
        return 1;                                   /* its exit waits for this teardown: it can neither answer nor become a zombie first */
    if (__atomic_load_n(&g->srv_pid_unknown, __ATOMIC_ACQUIRE))
        return 0;
    for (i = 0; i < GPU_SRV_PIDS; i++) {
        const int pid = __atomic_load_n(&g->srv_pid[i], __ATOMIC_ACQUIRE);

        if (pid == 0)
            continue;
        if (DK(kq_op)(dev_curthread(), LKL_KQ_PROC_GONE, -1, pid, NULL, NULL, 0, 0) != 1)
            return 0;
        n++;
    }
    return n != 0;
}

int
vt_connect_at(struct gpu_dev *g, struct vt_conn *c, int dirfd, const char *name)
{
    void *td = dev_curthread();
    struct fb_sockaddr_un sa;
    struct fb_timeval tv;
    unsigned long nl = 0;
    int e, fd, v;

    dev_memset(c, 0, sizeof(*c));
    c->fd = -1;
    while (nl < sizeof(g->cfg.socket_name) && name[nl] != '\0')
        nl++;
    if (nl == 0 || nl >= sizeof(sa.path))
        return GB_EINVAL;
    dev_memset(&sa, 0, sizeof(sa));
    sa.family = GB_AF_UNIX;
    sa.len = (u8)(2 + nl + 1);
    dev_memcpy(sa.path, name, nl);
    e = DK(kern_socket)(td, GB_AF_UNIX, GB_SOCK_STREAM, 0);
    if (e != 0)
        return e;
    fd = (int)td_rv0(td);
    GST_ADD(g, native_fds, 1);
    c->fd = fd;
    tv.sec = GPU_RECV_SLICE_MS / 1000u;
    tv.usec = (GPU_RECV_SLICE_MS % 1000u) * 1000;
    e = DK(kern_setsockopt)(td, fd, GB_SOL_SOCKET, GB_SO_RCVTIMEO, &tv, (int)KB->k_UIO_SYSSPACE, sizeof(tv));
    tv.sec = GPU_SLICE_MS / 1000u;
    tv.usec = (GPU_SLICE_MS % 1000u) * 1000;
    if (e == 0)
        e = DK(kern_setsockopt)(td, fd, GB_SOL_SOCKET, GB_SO_SNDTIMEO, &tv, (int)KB->k_UIO_SYSSPACE, sizeof(tv));
    if (e != 0)
        goto fail;                                      /* without timeouts a blocked step could never notice stop/DEAD */
    v = VT_SOCKBUF;
    (void)DK(kern_setsockopt)(td, fd, GB_SOL_SOCKET, GB_SO_SNDBUF, &v, (int)KB->k_UIO_SYSSPACE, sizeof(v));
    (void)DK(kern_setsockopt)(td, fd, GB_SOL_SOCKET, GB_SO_RCVBUF, &v, (int)KB->k_UIO_SYSSPACE, sizeof(v));
    e = DK(kern_connectat)(td, dirfd, fd, &sa);
    if (e == 0)
        e = DK(fget)(td, fd, NULL, &c->fp);
    if (e != 0) {
        c->fp = NULL;
        goto fail;
    }
    c->so = *(void **)((char *)c->fp + KB->file_f_data);
    GPU_PF_DO(c->pf_conn = __atomic_add_fetch(&vt_pf_serial, 1u, __ATOMIC_RELAXED));
    return 0;
fail:
    vt_close(g, c);
    return e;
}

/* ---- commands ------------------------------------------------------------------------------------------------------------------------------------ */

/* The largest fixed command payload: SCANOUT_BLOB_EXPORT's 10 words (res, w, h, stride, offset, format, rect). */
#define VT_CMD_MAX_WORDS 10u

static int
vt_send_cmd(struct gpu_dev *g, struct vt_conn *c, u32 id, const u32 *payload, u32 words)
{
    u32 msg[2 + VT_CMD_MAX_WORDS];

    if (words > VT_CMD_MAX_WORDS)
        return GB_E2BIG;                                /* before any byte is sent: the connection is fine, only this command is refused */
    VT_TRACE_CMD(c, id);
    msg[0] = words;
    msg[1] = id;
    if (words != 0)
        dev_memcpy(&msg[2], payload, words * 4u);
    return vt_send(g, c, msg, (2u + words) * 4u);
}

/* Reads a reply header {words, id}: the id must be the request's and words <= max. */
static int
vt_reply(struct gpu_dev *g, struct vt_conn *c, u32 id, u32 max_words, u32 *words)
{
    u32 h[2];
    int e = vt_recv(g, c, h, sizeof(h));

    if (e != 0)
        return e;
    if (h[1] != id || h[0] > max_words) {
        VT_TRACE_FAIL(c, "reply/id-or-length", GB_EPROTO);
        return GB_EPROTO;
    }
    *words = h[0];
    return 0;
}

int
vt_handshake(struct gpu_dev *g, struct vt_conn *c)
{
    static const char name[8] = "lkl-gpu";              /* 7 characters + NUL: the length of CREATE_RENDERER is in BYTES */
    u8 msg[8 + sizeof(name)];
    u32 ver = VT_VERSION, words = 0, got = 0;
    int e;

    ((u32 *)msg)[0] = (u32)sizeof(name);
    ((u32 *)msg)[1] = VT_CMD_CREATE_RENDERER;
    dev_memcpy(msg + 8, name, sizeof(name));
    VT_TRACE_CMD(c, VT_CMD_CREATE_RENDERER);
    e = vt_send(g, c, msg, sizeof(msg));
    if (e == 0)
        e = vt_send_cmd(g, c, VT_CMD_PROTOCOL_VERSION, &ver, 1);
    if (e == 0)
        e = vt_reply(g, c, VT_CMD_PROTOCOL_VERSION, 1, &words);
    if (e == 0 && words != 1)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, &got, 4);
    if (e == 0 && got != VT_VERSION)
        e = GB_EPROTO;                                  /* protocol 4 only */
    return e;
}

/* A valid=0 reply carries no capset bytes.  Optional virgl capsets use
 * ENOENT; the mandatory Venus wrapper retains its historical EPROTO. */
int
vt_get_capset_id(struct gpu_dev *g, struct vt_conn *c, u32 id, u8 *buf, u32 max, u32 *len)
{
    u32 req[2] = { id, 0 };
    u32 words = 0, valid = 0, bytes;
    int e = vt_send_cmd(g, c, VT_CMD_GET_CAPSET, req, 2);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_CAPSET, 1u + GPU_CAPSET_MAX / 4u, &words);
    if (e == 0 && words < 1)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, &valid, 4);
    if (e != 0)
        return e;
    bytes = (words - 1u) * 4u;
    if (valid == 0)
        return bytes == 0 ? GB_ENOENT : GB_EPROTO;
    if (valid != 1 || bytes == 0 || bytes > max)
        return GB_EPROTO;
    e = vt_recv(g, c, buf, bytes);
    if (e == 0)
        *len = bytes;
    return e;
}

int
vt_get_capset(struct gpu_dev *g, struct vt_conn *c, u8 *buf, u32 max, u32 *len)
{
    int e = vt_get_capset_id(g, c, GPU_CAPSET_ID, buf, max, len);

    return e == GB_ENOENT ? GB_EPROTO : e;
}

int
vt_get_timelines(struct gpu_dev *g, struct vt_conn *c, u32 *count)
{
    u32 param = VT_PARAM_MAX_TIMELINE_COUNT, words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0)
        *count = r[0] != 0 ? r[1] : 0;
    return e;
}

static int
vt_context_init_words(struct gpu_dev *g, struct vt_conn *c, const u32 *words, u32 n)
{
    int e = vt_send_cmd(g, c, VT_CMD_CONTEXT_INIT, words, n);

    if (e == 0)
        c->established = 1;                     /* handshake and probes are over: the rest of this connection's life waits for the server without a deadline */
    return e;
}

int
vt_context_init_id(struct gpu_dev *g, struct vt_conn *c, u32 id)
{
    return vt_context_init_words(g, c, &id, 1);
}

int
vt_context_init_program(struct gpu_dev *g, struct vt_conn *c, u64 program)
{
    const u32 words[3] = { GPU_CAPSET_ID, (u32)program, (u32)(program >> 32) };

    return vt_context_init_words(g, c, words, 3);
}

int
vt_context_init(struct gpu_dev *g, struct vt_conn *c)
{
    return vt_context_init_id(g, c, GPU_CAPSET_ID);
}

int
vt_sync_create(struct gpu_dev *g, struct vt_conn *c, u32 *id)
{
    u32 init[2] = { 0, 0 }, words = 0, r = 0;
    int e = vt_send_cmd(g, c, VT_CMD_SYNC_CREATE, init, 2);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_SYNC_CREATE, 1, &words);
    if (e == 0 && words != 1)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, &r, 4);
    if (e == 0 && r == 0)
        e = GB_EPROTO;                                  /* sync ids start at 1 */
    if (e == 0)
        *id = r;
    return e;
}

int
vt_submit_next(struct gpu_dev *g, struct vt_conn *c, u32 ring, const struct dev_iovec *seg,
               u32 nseg, struct vt_seg_cursor *cur, u32 cmd_bytes, u32 sync_id, u64 sync_value)
{
    u32 pre[11], tail[3], dw = cmd_bytes / 4u, nsync = sync_id != 0 ? 1u : 0u, left = cmd_bytes;
    int e;

    if ((cmd_bytes & 3u) != 0 || cmd_bytes > GPU_SUBMIT_MAX)
        return GB_EINVAL;
    pre[0] = 1u + 8u + dw + 3u * nsync;                 /* payload words */
    pre[1] = VT_CMD_SUBMIT_CMD2;
    pre[2] = 1;                                         /* one batch */
    pre[3] = VT_SUBMIT2_FLAG_RING_IDX;
    pre[4] = 1u + 8u;                                   /* cmd_offset: words from the start of the payload */
    pre[5] = dw;
    pre[6] = 1u + 8u + dw;                              /* sync_offset */
    pre[7] = nsync;
    pre[8] = ring;
    pre[9] = 0;
    pre[10] = 0;
    VT_TRACE_CMD(c, VT_CMD_SUBMIT_CMD2);
    GPU_PF_POINT(GPU_VTEST_SUBMIT, gpu_pf_pair(c->pf_conn, c->pf_ordinal),
                 gpu_pf_pair(sync_id, ring), sync_value);
    e = vt_send(g, c, pre, sizeof(pre));
    while (e == 0 && left != 0 && cur->seg < nseg) {
        const struct dev_iovec *s = &seg[cur->seg];
        u32 take;

        if (cur->off > s->iov_len) {
            VT_TRACE_FAIL(c, "submit/partial-stream-offset", GB_EPROTO);
            return GB_EPROTO;                           /* header already sent: unrecoverable */
        }
        take = (u32)(s->iov_len - cur->off);
        if (take > left)
            take = left;
        if (take != 0)
            e = vt_send(g, c, (const u8 *)s->iov_base + cur->off, take);
        left -= take;
        cur->off += take;
        if (cur->off == s->iov_len) {
            cur->off = 0;
            cur->seg++;
        }
    }
    if (e == 0 && left != 0) {
        VT_TRACE_FAIL(c, "submit/partial-stream-short", GB_EPROTO);
        return GB_EPROTO;                               /* header already sent: unrecoverable */
    }
    if (e == 0 && nsync != 0) {
        tail[0] = sync_id;
        tail[1] = (u32)sync_value;
        tail[2] = (u32)(sync_value >> 32);
        e = vt_send(g, c, tail, sizeof(tail));
    }
    return e;
}

int
vt_submit(struct gpu_dev *g, struct vt_conn *c, u32 ring, const struct dev_iovec *seg,
          u32 nseg, u32 cmd_bytes, u32 sync_id, u64 sync_value)
{
    struct vt_seg_cursor cur = {0, 0};

    return vt_submit_next(g, c, ring, seg, nseg, &cur, cmd_bytes, sync_id, sync_value);
}

int
vt_res_unref(struct gpu_dev *g, struct vt_conn *c, u32 res_id)
{
    return vt_send_cmd(g, c, VT_CMD_RESOURCE_UNREF, &res_id, 1);
}

/* Ordered dispatch only: a reply follows every earlier command on this socket. It is not a release certificate. */
int
vt_ping(struct gpu_dev *g, struct vt_conn *c)
{
    u32 ver = VT_VERSION, words = 0, got = 0;
    int e = vt_send_cmd(g, c, VT_CMD_PROTOCOL_VERSION, &ver, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_PROTOCOL_VERSION, 1, &words);
    if (e == 0 && words != 1)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, &got, 4);
    if (e == 0 && got != VT_VERSION)
        e = GB_EPROTO;
    return e;
}

/* ---- S1: resource import ------------------------------------------------------------------------------------------------------------------------- */

int
vt_probe_import(struct gpu_dev *g, struct vt_conn *c, int *supported)
{
    u32 param = VT_PARAM_RESOURCE_IMPORT, words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0)
        *supported = r[0] != 0 && r[1] == 1 && DK(m_get2) != NULL;      /* the descriptor needs a control mbuf */
    return e;
}

/* Optional per-connection feature: probe only after the virgl handshake.
 * Old servers can reply [0,0]; a server that instead closes or never answers
 * gets ONE fresh handshake with the old one-way SUBMIT_CMD2 behavior. */
int
vt_probe_submit_status(struct gpu_dev *g, struct vt_conn *c)
{
    u32 param = VT_PARAM_SUBMIT_STATUS, words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0)
        c->submit_status_supported = r[0] == 1 && r[1] == 1;
    if (e == GB_EPIPE || e == GB_ECONNRESET || e == GB_ETIMEDOUT) {
        GPU_PF_VAR(pf_ctx, c->pf_ctx);
        GPU_PF_VAR(pf_job, c->pf_job);
        struct gpu_hold *hold = c->hold;    /* a region's connection stays its own across the reconnect */
        const u8 held = c->held;

        vt_close(g, c);                 /* probe socket cannot be reused */
        e = vt_connect(g, c);
        c->hold = hold;
        c->held = held;
        if (e == 0) {
            GPU_PF_DO(c->pf_ctx = (u32)pf_ctx; c->pf_job = pf_job);
            GST_ADD(g, connects, 1);
            e = vt_handshake(g, c);     /* no second probe on this fallback socket */
        }
    }
    return e;
}

int
vt_probe_transfer_status(struct gpu_dev *g, struct vt_conn *c)
{
    u32 param = VT_PARAM_TRANSFER_STATUS, words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0)
        c->transfer_status_supported = r[0] == 1 && r[1] == 1;
    return e == 0 && !c->transfer_status_supported ? GB_EPROTO : e;
}

/* ONE data byte carrying SCM_RIGHTS for `fd` of OUR table, in its own message (FreeBSD control layout: u32 len, int level, int type, the ints at offset 16).  One attempt: kern_sendit consumes
 * the control mbuf whatever the outcome, so every attempt builds a new one. */
static int
vt_send_fd(struct gpu_dev *g, struct vt_conn *c, int fd, int flags)
{
    void *td = dev_curthread();
    struct fb_iovec iov;
    struct fb_msghdr mh;
    u8 byte = 0, *d;
    u32 len = 16 + 4, space = (len + 7u) & ~7u, level = GB_SOL_SOCKET, type = GB_SCM_RIGHTS;
    void *m;
    int e;

    (void)g;
    if (DK(m_get2) == NULL)
        return GB_ENOSYS;
    m = DK(m_get2)((int)space, 0x0002 /* M_WAITOK */, 14 /* MT_CONTROL */, 0);
    if (m == NULL)
        return GB_ENOMEM;
    d = *(u8 **)((u8 *)m + KB->mbuf_m_data);
    dev_memset(d, 0, space);
    dev_memcpy(d, &len, 4);
    dev_memcpy(d + 4, &level, 4);
    dev_memcpy(d + 8, &type, 4);
    dev_memcpy(d + 16, &fd, 4);
    *(int *)((u8 *)m + KB->mbuf_m_len) = (int)space;
    iov.base = &byte;
    iov.len = 1;
    dev_memset(&mh, 0, sizeof(mh));
    mh.iov = &iov;
    mh.iovlen = 1;
    GPU_PF_VAR(pf_t, gpu_pf_stamp());
    e = DK(kern_sendit)(td, c->fd, &mh, GB_MSG_NOSIGNAL | flags, m, (int)KB->k_UIO_SYSSPACE);
    VT_PF_IO(GPU_VTEST_SEND, c, pf_t, e, e == 0 && td_rv0(td) == 1 ? 1 : 0);
    if (e == 0 && td_rv0(td) != 1)
        e = GB_EPIPE;
    return e;
}

/* The server's explicit global-resource extension keeps guest virgl handles
 * unchanged in opaque command streams.  Status is a server errno; transport
 * failure always makes the socket unusable. */
static int
vt_virgl_status(struct gpu_dev *g, struct vt_conn *c, u32 cmd, u32 *status)
{
    u32 n = 0;
    int e = vt_reply(g, c, cmd, 1, &n);

    if (e == 0 && n != 1)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, status, 4);
    return e;
}

/* Wire runs into a message: [offset lo, offset hi, length] each. */
static void
vt_runs_put(u32 *w, const struct vgpu_mem_entry *runs, u32 k)
{
    u32 i;

    for (i = 0; i < k; i++) {
        w[3 * i] = (u32)runs[i].addr;
        w[3 * i + 1] = (u32)(runs[i].addr >> 32);
        w[3 * i + 2] = runs[i].length;
    }
}

/* Send one chunk of a runs request: [head..., total, start, k, runs] with k = at most VT_RUNS_CHUNK runs from `start`.  *k gets the count. */
static int
vt_runs_chunk_send(struct gpu_dev *g, struct vt_conn *c, u32 cmd, const u32 *head, u32 nhead, const struct vgpu_mem_entry *runs, u32 n, u32 start, u32 *k)
{
    u32 msg[2 + 11 + 3 + 3 * VT_RUNS_CHUNK];

    if (start >= n || nhead > 11)
        return GB_EINVAL;
    *k = n - start > VT_RUNS_CHUNK ? VT_RUNS_CHUNK : n - start;
    msg[0] = nhead + 3u + 3u * *k;
    msg[1] = cmd;
    dev_memcpy(msg + 2, head, nhead * 4u);
    msg[2 + nhead] = n;
    msg[3 + nhead] = start;
    msg[4 + nhead] = *k;
    vt_runs_put(msg + 5 + nhead, runs + start, *k);
    VT_TRACE_CMD(c, cmd);
    return vt_send(g, c, msg, (2u + msg[0]) * 4u);
}

/* A chunked runs request: [head..., total, start, n, runs] per chunk of at most VT_RUNS_CHUNK runs, in index order, each answered [errno].
 * Stops at the first nonzero errno (*status; GB_EIO: pages the server placed stay mapped). */
static int
vt_runs_send(struct gpu_dev *g, struct vt_conn *c, u32 cmd, const u32 *head, u32 nhead, const struct vgpu_mem_entry *runs, u32 n, u32 *status)
{
    u32 start = 0;

    *status = 0;
    if (n == 0)
        return GB_EINVAL;
    while (start < n) {
        u32 k = 0, words = 0, r = 0;
        int e = vt_runs_chunk_send(g, c, cmd, head, nhead, runs, n, start, &k);

        if (e == 0)
            e = vt_reply(g, c, cmd, 1, &words);
        if (e == 0 && words != 1)
            e = GB_EPROTO;
        if (e == 0)
            e = vt_recv(g, c, &r, 4u);
        if (e != 0)
            return e;
        if (r != 0) {
            *status = r;
            return 0;
        }
        start += k;
    }
    return 0;
}

int
vt_runs_chunk_start(struct gpu_dev *g, struct vt_conn *c, u32 cmd, const u32 *head, u32 nhead, const struct vgpu_mem_entry *runs, u32 n, u32 start, u32 *next, u32 final_words)
{
    struct vt_fixed *x = &c->fixed;
    u32 k = 0;
    int e;

    if (vt_fixed_active(c))
        return GB_EPROTO;
    e = vt_runs_chunk_send(g, c, cmd, head, nhead, runs, n, start, &k);
    if (e != 0)
        return e;
    *next = start + k;
    /* The request is out: the fixed transaction only reads its answer ([errno], the final chunk [errno, id] with final_words 2). */
    x->tx[0] = 0;
    x->tx[1] = cmd;
    x->len = x->sent = (u8)(2u * sizeof(u32));
    x->rx_len = (u8)((2u + (*next == n ? final_words : 1u)) * sizeof(u32));
    x->rx[3] = 0;                                   /* the resource id of a final answer */
    x->received = 0;
    x->deadline_ms = vt_deadline(g, c);
#if LKL_TARGET_GPU_CTX_TRACE
    x->started_ms = vt_now_ms();
    x->stall_stage = 0;
#endif
    return 0;
}

/* ---- guest memory (docs/PS5_GPU_GUEST_MEMORY.md) ---- */

int
vt_probe_guest_gpu(struct gpu_dev *g, struct vt_conn *c)
{
    u32 param = VT_PARAM_GUEST_GPU, words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0 && (r[0] != 1 || r[1] != 2))
        e = GB_EPROTO;
    return e;
}

int
vt_set_limits(struct gpu_dev *g, struct vt_conn *c, u64 heap, u64 gl_vram, u32 *status)
{
    const u32 req[4] = { (u32)heap, (u32)(heap >> 32), (u32)gl_vram, (u32)(gl_vram >> 32) };
    int e = vt_send_cmd(g, c, VT_CMD_SET_LIMITS, req, 4);

    return e == 0 ? vt_virgl_status(g, c, VT_CMD_SET_LIMITS, status) : e;
}

void
vt_global_words(u32 *w, const struct vgpu_res_create_3d *cmd)
{
    w[0] = cmd->resource_id; w[1] = cmd->target; w[2] = cmd->format; w[3] = cmd->bind;
    w[4] = cmd->width; w[5] = cmd->height; w[6] = cmd->depth; w[7] = cmd->array_size;
    w[8] = cmd->last_level; w[9] = cmd->nr_samples; w[10] = cmd->flags;
}

static int vt_fixed_request(struct gpu_dev *g, struct vt_conn *c, u32 op, const u32 *args, u32 nargs, u32 nreply, u64 deadline_ms, int fd);

int
vt_size_3d_start(struct gpu_dev *g, struct vt_conn *c, const struct vgpu_res_create_3d *cmd)
{
    u32 head[11];

    vt_global_words(head, cmd);
    head[0] = 0;
    return vt_fixed_request(g, c, VT_CMD_SIZE_3D, head, 11, 4, vt_deadline(g, c), -1);
}

int
vt_pool_take(struct gpu_dev *g, struct vt_conn *c, u32 *index, u32 spare, u32 *status)
{
    const u32 req[2] = { *index, spare };
    u32 words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_POOL_TAKE, req, 2);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_POOL_TAKE, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0) {
        *status = r[0];
        *index = r[1];
    }
    return e;
}

int
vt_pool_subscribe(struct gpu_dev *g, struct vt_conn *c, u32 *wanted)
{
    int e = vt_send_cmd(g, c, VT_CMD_POOL_SUBSCRIBE, NULL, 0);

    return e == 0 ? vt_virgl_status(g, c, VT_CMD_POOL_SUBSCRIBE, wanted) : e;
}

int
vt_pool_read(struct gpu_dev *g, struct vt_conn *c, u32 *wanted)
{
    for (;;) {
        u32 got = 0;
        int e = vt_recv_some_flags(g, c, (u8 *)g->pool_rx + g->pool_got, (u32)sizeof(g->pool_rx) - g->pool_got, &got, GB_MSG_DONTWAIT);

        if (e == GB_EAGAIN)
            return 0;                               /* the rest of a message comes with the next event */
        if (e != 0)
            return e;
        g->pool_got += got;
        if (g->pool_got < sizeof(g->pool_rx))
            continue;
        g->pool_got = 0;
        if (g->pool_rx[0] != 1 || g->pool_rx[1] != VT_CMD_POOL_SUBSCRIBE)
            return GB_EPROTO;
        *wanted = g->pool_rx[2];
    }
}

int
vt_guest_pages_release(struct gpu_dev *g, struct vt_conn *c, u32 *status, u64 *bytes)
{
    u32 words = 0, r[3];
    int e = vt_send_cmd(g, c, VT_CMD_GUEST_PAGES_RELEASE, NULL, 0);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GUEST_PAGES_RELEASE, 3, &words);
    if (e == 0 && words != 3)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0) {
        *status = r[0];
        *bytes = (u64)r[1] | (u64)r[2] << 32;
    }
    return e;
}

/* A RETIRE_LIST answer: no entry both done and refused, none that was not asked for. */
static int
vt_list_answer_ok(u32 n, u64 done, u64 refused)
{
    return (done & refused) == 0 && (n == 64u || ((done | refused) >> n) == 0);
}

int
vt_pages_list(struct gpu_dev *g, struct vt_conn *c, u32 kind, u32 frame, const u32 *ids, u32 n, u64 *done, u64 *refused)
{
    u32 req[5 + 3 * VT_RETIRE_LIST_MAX], words = 0, r[6];       /* longer than vt_send_cmd takes */
    int e;

    req[0] = 3 + 3 * n;
    req[1] = VT_CMD_RETIRE_LIST;
    req[2] = n;
    req[3] = frame;
    req[4] = kind;
    for (u32 i = 0; i < n; i++) {
        req[5 + 3 * i] = ids[i];
        req[6 + 3 * i] = i + 1u;
        req[7 + 3 * i] = 0;
    }
    VT_TRACE_CMD(c, VT_CMD_RETIRE_LIST);
    e = vt_send(g, c, req, (2u + req[0]) * 4u);
    if (e == 0)
        e = vt_reply(g, c, VT_CMD_RETIRE_LIST, 6, &words);
    if (e == 0 && words != 6)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e != 0)
        return e;
    *done = r[2] | (u64)r[3] << 32;
    *refused = r[4] | (u64)r[5] << 32;
    return r[0] == n && r[1] == frame && vt_list_answer_ok(n, *done, *refused) ? 0 : GB_EPROTO;
}

/* RESOURCE_RETIRE [GUEST_BLOB, blob id, nonce] on the server-global connection: *status = VT_PROOF_DONE / PENDING / REFUSED (the server answers at once). */
int
vt_pages_proof(struct gpu_dev *g, struct vt_conn *c, u32 kind, u32 id, u64 nonce, u32 *status)
{
    const u32 args[4] = { kind, id, (u32)nonce, (u32)(nonce >> 32) };
    u32 words = 0, r[5];
    int e = vt_send_cmd(g, c, VT_CMD_RESOURCE_RETIRE, args, 4);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_RESOURCE_RETIRE, 5, &words);
    if (e == 0 && words != 5)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0 && (r[1] != args[0] || r[2] != args[1] || r[3] != args[2] || r[4] != args[3] || r[0] > VT_PROOF_REFUSED))
        e = GB_EPROTO;                              /* not this request's answer */
    if (e == 0)
        *status = r[0];
    return e;
}

/* CONTEXT_CLOSING on a Venus context's connection: nothing comes back. */
int
vt_context_closing(struct gpu_dev *g, struct vt_conn *c)
{
    return vt_send_cmd(g, c, VT_CMD_CONTEXT_CLOSING, NULL, 0);
}

int
vt_virgl_create(struct gpu_dev *g, struct vt_conn *c, const struct vgpu_res_create_3d *cmd, u32 *status)
{
    u32 req[13] = { 11, VT_CMD_RESOURCE_CREATE_GLOBAL, cmd->resource_id,
                    cmd->target, cmd->format, cmd->bind, cmd->width,
                    cmd->height, cmd->depth, cmd->array_size, cmd->last_level,
                    cmd->nr_samples, cmd->flags };
    int e;

    VT_TRACE_CMD(c, VT_CMD_RESOURCE_CREATE_GLOBAL);
    e = vt_send(g, c, req, sizeof(req));

    return e == 0 ? vt_virgl_status(g, c, VT_CMD_RESOURCE_CREATE_GLOBAL, status) : e;
}

int
vt_virgl_attach(struct gpu_dev *g, struct vt_conn *c, u32 id, u32 *status)
{
    int e = vt_send_cmd(g, c, VT_CMD_RESOURCE_ATTACH_GLOBAL, &id, 1);

    return e == 0 ? vt_virgl_status(g, c, VT_CMD_RESOURCE_ATTACH_GLOBAL, status) : e;
}

int
vt_virgl_backing(struct gpu_dev *g, struct vt_conn *c, u32 id, u64 bytes, u32 *status)
{
    u32 req[3] = { id, (u32)bytes, (u32)(bytes >> 32) };
    u32 cmd = bytes != 0 ? VT_CMD_RESOURCE_ATTACH_BACKING : VT_CMD_RESOURCE_DETACH_BACKING;
    int e = vt_send_cmd(g, c, cmd, req, bytes != 0 ? 3 : 1);

    return e == 0 ? vt_virgl_status(g, c, cmd, status) : e;
}

/* In-place backing: GET_PARAM(GUEST_RAM_RUNS); same shape as vt_probe_import. */
int
vt_probe_runs(struct gpu_dev *g, struct vt_conn *c, int *supported)
{
    u32 param = VT_PARAM_GUEST_RAM_RUNS, words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0)
        *supported = r[0] != 0 && r[1] == 1;
    return e;
}

int
vt_probe_scanout(struct gpu_dev *g, struct vt_conn *c, int *supported)
{
    u32 param = VT_PARAM_SCANOUT, words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0)
        *supported = r[0] != 0 && (r[1] == 1 || r[1] == 2) ? (int)r[1] : 0;
    return e;
}

int
vt_probe_retirement(struct gpu_dev *g, struct vt_conn *c)
{
    u32 param = VT_PARAM_RETIRE_PROOF, words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0 && r[0] == 1 && r[1] == 3)
        return 0;
    if (e != GB_ECANCELED)
        lkl_printf("ps5: gpu BOOT VirGL retirement proof capability 0x10a5 missing or not version 3 (err=%d); matched gpud required\n", e);
    return e == GB_ECANCELED ? e : GB_EPROTO;
}

/* An optional ability of the server: *ok = GET_PARAM(param) answers [1, at least `least`]. */
static int
vt_probe_optional(struct gpu_dev *g, struct vt_conn *c, u32 param, u32 least, int *ok)
{
    u32 words = 0, r[2];
    int e = vt_send_cmd(g, c, VT_CMD_GET_PARAM, &param, 1);

    *ok = 0;
    if (e == 0)
        e = vt_reply(g, c, VT_CMD_GET_PARAM, 2, &words);
    if (e == 0 && words != 2)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, sizeof(r));
    if (e == 0)
        *ok = r[0] == 1 && r[1] >= least;
    return e;
}

int
vt_probe_retire_list(struct gpu_dev *g, struct vt_conn *c, int *ok)
{
    return vt_probe_optional(g, c, VT_PARAM_RETIRE_LIST, VT_RETIRE_LIST_MAX, ok);
}

int
vt_probe_retire_lost(struct gpu_dev *g, struct vt_conn *c, int *ok)
{
    return vt_probe_optional(g, c, VT_PARAM_RETIRE_LOST, 1, ok);
}

int
vt_probe_blob_tickets(struct gpu_dev *g, struct vt_conn *c, int *ok)
{
    return vt_probe_optional(g, c, VT_PARAM_BLOB_TICKETS, 1, ok);
}

int
vt_probe_program(struct gpu_dev *g, struct vt_conn *c, int *ok)
{
    return vt_probe_optional(g, c, VT_PARAM_PROGRAM, 1, ok);
}

int
vt_scanout_export(struct gpu_dev *g, struct vt_conn *c, u32 id, u32 *desc, u32 *ndesc, u32 *status)
{
    u32 words = 0, r[2 + VT_SCANOUT_DESC_MAX];
    int e = vt_send_cmd(g, c, VT_CMD_SCANOUT_EXPORT, &id, 1);

    *status = 0;
    *ndesc = 0;
    if (e == 0)
        e = vt_reply(g, c, VT_CMD_SCANOUT_EXPORT, 2 + VT_SCANOUT_DESC_MAX, &words);
    if (e == 0 && words < 1)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, words * 4u);
    if (e != 0)
        return e;
    *status = r[0];
    if (r[0] != 0)
        return words == 2 && r[1] == 0 ? 0 : GB_EPROTO;
    if (words < 4 || r[1] != words - 2 || r[1] < 2 || r[1] > VT_SCANOUT_DESC_MAX || (r[2] == 0 && r[3] == 0))
        return GB_EPROTO;                               /* a success carries N >= 2 words and a nonzero handle */
    *ndesc = r[1];
    dev_memcpy(desc, r + 2, r[1] * 4u);
    return 0;
}

int
vt_scanout_blob_export(struct gpu_dev *g, struct vt_conn *c, const u32 req[10],
                       u32 *desc, u32 *ndesc, u32 *status)
{
    u32 words = 0, r[2 + VT_SCANOUT_DESC_MAX];
    int e = vt_send_cmd(g, c, VT_CMD_SCANOUT_BLOB_EXPORT, req, 10);

    *status = 0;
    *ndesc = 0;
    if (e == 0)
        e = vt_reply(g, c, VT_CMD_SCANOUT_BLOB_EXPORT, 2 + VT_SCANOUT_DESC_MAX, &words);
    if (e == 0 && words < 1)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, words * 4u);
    if (e != 0)
        return e;
    *status = r[0];
    if (*status != 0)
        return words == 2 && r[1] == 0 ? 0 : GB_EPROTO;
    if (words != 27 || r[1] != 25 || (r[2] == 0 && r[3] == 0))
        return GB_EPROTO;
    *ndesc = r[1];
    dev_memcpy(desc, r + 2, r[1] * 4u);
    return 0;
}

int
vt_scanout_dumb(struct gpu_dev *g, struct vt_conn *c, u32 id, u32 w, u32 h, u32 stride, u32 fmt, const struct vgpu_mem_entry *runs, u32 n, u32 *desc, u32 *ndesc, u32 *status)
{
    u32 req[6] = { w, h, stride, fmt, n, id }, words = 0, r[3], start = 0, handle[2];
    int e = vt_send_cmd(g, c, VT_CMD_SCANOUT_DUMB_BEGIN, req, 6);

    *status = 0;
    *ndesc = 0;
    if (e == 0)
        e = vt_reply(g, c, VT_CMD_SCANOUT_DUMB_BEGIN, 3, &words);
    if (e == 0 && (words != 1 && words != 3))
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, r, words * 4u);
    if (e != 0)
        return e;
    *status = r[0];
    if (r[0] != 0)
        return words == 1 ? 0 : GB_EPROTO;
    if (words != 3 || (r[1] == 0 && r[2] == 0))
        return GB_EPROTO;
    handle[0] = r[1];
    handle[1] = r[2];
    while (start < n) {
        u32 msg[2 + 4 + 3 * VT_RUNS_CHUNK], k = n - start > VT_RUNS_CHUNK ? VT_RUNS_CHUNK : n - start, rw[2 + VT_SCANOUT_DESC_MAX];
        int last = start + k == n;

        msg[0] = 4u + 3u * k;
        msg[1] = VT_CMD_SCANOUT_DUMB_RUNS;
        msg[2] = handle[0];
        msg[3] = handle[1];
        msg[4] = start;
        msg[5] = k;
        vt_runs_put(msg + 6, runs + start, k);
        VT_TRACE_CMD(c, VT_CMD_SCANOUT_DUMB_RUNS);
        e = vt_send(g, c, msg, (2u + 4u + 3u * k) * 4u);
        if (e == 0)
            e = vt_reply(g, c, VT_CMD_SCANOUT_DUMB_RUNS, last ? 2 + VT_SCANOUT_DESC_MAX : 1, &words);
        if (e == 0 && words < 1)
            e = GB_EPROTO;
        if (e == 0)
            e = vt_recv(g, c, rw, words * 4u);
        if (e != 0)
            return e;
        if (rw[0] != 0) {
            *status = rw[0];
            return words == 1 ? 0 : GB_EPROTO;
        }
        if (!last) {
            if (words != 1)
                return GB_EPROTO;
        } else {
            if (words < 4 || rw[1] != words - 2 || rw[1] < 2 || rw[1] > VT_SCANOUT_DESC_MAX || rw[2] != handle[0] || rw[3] != handle[1])
                return GB_EPROTO;
            *ndesc = rw[1];
            dev_memcpy(desc, rw + 2, rw[1] * 4u);
        }
        start += k;
    }
    return *ndesc != 0 ? 0 : GB_EPROTO;
}

int
vt_scanout_release(struct gpu_dev *g, struct vt_conn *c, u64 handle, u32 *status)
{
    u32 req[2] = { (u32)handle, (u32)(handle >> 32) };
    int e = vt_send_cmd(g, c, VT_CMD_SCANOUT_RELEASE, req, 2);

    return e == 0 ? vt_virgl_status(g, c, VT_CMD_SCANOUT_RELEASE, status) : e;
}

/* RESOURCE_ATTACH_RUNS: the wire runs (gpu_guest_runs) in chunks.  The first chunk fixes the total.  A nonzero *status is the server's errno of the failing chunk (the server drops the partial table). */
int
vt_virgl_backing_runs(struct gpu_dev *g, struct vt_conn *c, u32 id, const struct vgpu_mem_entry *runs, u32 n, u32 *status)
{
    const u32 head[1] = { id };

    return vt_runs_send(g, c, VT_CMD_RESOURCE_ATTACH_RUNS, head, 1, runs, n, status);
}

/* The server stages virgl command-stream TRANSFER3D against its own iov.
 * PUSH copies Linux RAM over the socket directly from validated backing
 * descriptors. Each request stays within the server's 64 MiB exact-byte
 * payload cap; the native test build lowers only the chunk size. */
int
vt_virgl_stage_push(struct gpu_dev *g, struct vt_conn *c, const struct gpu_res *r,
                    u64 off, u32 bytes, u32 *status)
{
    u32 msg[6] = { 0, VT_CMD_STAGING_PUSH, r->id, 0, 0, 0 };
    u32 i = 0, left = bytes;
    u64 start = 0;

    if (!bytes || bytes > GPU_VIRGL_RESOURCE_MAX || off > r->backing_bytes ||
        bytes > r->backing_bytes - off)
        return GB_EINVAL;
    while (left) {
        u32 n = left > GPU_VIRGL_STAGE_CHUNK_MAX ? GPU_VIRGL_STAGE_CHUNK_MAX : left;
        u32 pending = n;
        int e;

        msg[0] = 4u + (n + 3u) / 4u;
        msg[3] = (u32)off;
        msg[4] = (u32)(off >> 32);
        msg[5] = n;
        VT_TRACE_CMD(c, VT_CMD_STAGING_PUSH);
        e = vt_send(g, c, msg, sizeof(msg));
        if (e != 0)
            return e;
        while (pending) {
            const struct vgpu_mem_entry *entry;
            u32 take;

            while (i < r->nents && off >= start + r->ents[i].length) {
                start += r->ents[i].length;
                i++;
            }
            if (i >= r->nents)
                return GB_EPROTO; /* request header sent: disconnect the unsynchronized socket */
            entry = &r->ents[i];
            take = (u32)(entry->length - (off - start));
            if (take > pending)
                take = pending;
            e = vt_send(g, c, (const u8 *)(unsigned long)entry->addr + off - start, take);
            if (e != 0)
                return e;
            pending -= take;
            off += take;
        }
        e = vt_virgl_status(g, c, VT_CMD_STAGING_PUSH, status);
        if (e != 0 || *status != 0)
            return e;
        left -= n;
    }
    return 0;
}

int
vt_virgl_stage_pull(struct gpu_dev *g, struct vt_conn *c, u32 id, u64 off,
                    void *data, u32 bytes, u32 *status)
{
    u32 req[4] = { id, 0, 0, 0 }, left = bytes;
    u8 *out = data;

    if (!bytes || bytes > GPU_VIRGL_RESOURCE_MAX)
        return GB_EINVAL;
    while (left) {
        u32 n = left > GPU_VIRGL_STAGE_CHUNK_MAX ? GPU_VIRGL_STAGE_CHUNK_MAX : left;
        u32 words = 0;
        int e;

        req[1] = (u32)off;
        req[2] = (u32)(off >> 32);
        req[3] = n;
        e = vt_send_cmd(g, c, VT_CMD_STAGING_PULL, req, 4);
        if (e == 0)
            e = vt_reply(g, c, VT_CMD_STAGING_PULL, 1u + (n + 3u) / 4u, &words);
        if (e == 0 && words != 1u && words != 1u + (n + 3u) / 4u)
            e = GB_EPROTO;
        if (e == 0)
            e = vt_recv(g, c, status, 4);
        if (e == 0 && *status == 0 && words != 1u + (n + 3u) / 4u)
            e = GB_EPROTO;
        if (e == 0 && *status != 0 && words != 1u)
            e = GB_EPROTO;
        if (e != 0 || *status != 0)
            return e;
        e = vt_recv(g, c, out, n);
        if (e != 0)
            return e;
        out += n;
        off += n;
        left -= n;
    }
    return 0;
}

int
vt_virgl_stage_release(struct gpu_dev *g, struct vt_conn *c, u32 id,
                       u64 off, u32 bytes, u32 *status)
{
    u32 req[4] = { id, (u32)off, (u32)(off >> 32), bytes };
    int e;

    if (!bytes || bytes > GPU_VIRGL_RESOURCE_MAX)
        return GB_EINVAL;
    e = vt_send_cmd(g, c, VT_CMD_STAGING_RELEASE, req, 4);
    return e == 0 ? vt_virgl_status(g, c, VT_CMD_STAGING_RELEASE, status) : e;
}

/* SUBMIT_CMD2 is one-way.  This ordered query reports vrend's synchronous
 * decode failure without turning a valid renderer errno into socket loss.
 * Return the positive errno AND expose it via status, distinguishing that
 * result from a transport failure which can have the same errno. */
/* Fixed transactions take one nonblocking syscall per phase and event. A
 * short send/receive yields to the reactor and its one-shot level watch.
 * Legacy adapters may drain the TX phase with the same cursor and deadline. */
int
vt_fixed_send_step(struct gpu_dev *g, struct vt_conn *c, int block)
{
    struct vt_fixed *x = &c->fixed;

    while (x->sent < x->len) {
        u32 n;
        int e;

        if (gpu_should_abort(g))
            return GB_ECANCELED;
        if (vt_now_ms() >= x->deadline_ms)
            return GB_ETIMEDOUT;
        e = vt_send_some(c, (const u8 *)x->tx + x->sent, x->len - x->sent, &n, block ? 0 : GB_MSG_DONTWAIT);
        if (e == 0) {
            x->sent += n;
            if (x->sent == x->len)
                return 0;
        } else if (e != GB_EAGAIN && e != GB_EINTR && e != DEV_B_ERESTART) {
            VT_TRACE_FAIL(c, "send/fixed", e);
            return e;
        }
        if (!block)
            return GB_EAGAIN;
    }
    while (x->fd1 != 0) {
        int e = vt_send_fd(g, c, x->fd1 - 1, block ? 0 : GB_MSG_DONTWAIT);

        if (e == 0) {
            x->fd1 = 0;
            break;
        }
        if (e != GB_EAGAIN && e != GB_EINTR && e != DEV_B_ERESTART)
            return e;
        if (!block)
            return GB_EAGAIN;
        if (gpu_should_abort(g))
            return GB_ECANCELED;
        if (vt_now_ms() >= x->deadline_ms)
            return GB_ETIMEDOUT;
    }
    return 0;
}

static int
vt_fixed_request(struct gpu_dev *g, struct vt_conn *c, u32 op, const u32 *args,
                 u32 nargs, u32 nreply, u64 deadline_ms, int fd)
{
    struct vt_fixed *x = &c->fixed;
    int e;

    if (vt_fixed_active(c))
        return GB_EPROTO;
    VT_TRACE_CMD(c, op);
    x->tx[0] = nargs;
    x->tx[1] = op;
    for (u32 i = 0; i < nargs; i++)
        x->tx[2 + i] = args[i];
    x->len = (u16)((2u + nargs) * sizeof(u32));
    x->rx_len = (u16)((2u + nreply) * sizeof(u32));
    x->sent = x->received = 0;
    x->fd1 = fd + 1;
    x->deadline_ms = deadline_ms;
#if LKL_TARGET_GPU_CTX_TRACE
    x->started_ms = vt_now_ms();
    x->stall_stage = 0;
#endif
    e = vt_fixed_send_step(g, c, 0);
    if (e != 0 && e != GB_EAGAIN) {
        x->len = 0;
        return e == GB_EINVAL ? GB_EPROTO : e;
    }
    return 0;
}

u64
vt_fixed_next_check(struct gpu_dev *g, struct vt_conn *c)
{
    struct vt_fixed *x = &c->fixed;

#if LKL_TARGET_GPU_CTX_TRACE
    u64 note;

    vt_stall_note(g, c, x->started_ms, &x->stall_stage);
    note = x->started_ms + vt_stall_delay(x->stall_stage);
    if (note < x->deadline_ms && vt_stall_lines < 64u)
        return note;
#else
    (void)g;
#endif
    return x->deadline_ms;
}

int
vt_blob_start(struct gpu_dev *g, struct vt_conn *c, u32 flags, u64 size, u64 blob_id, u32 virgl_res_id)
{
    const u32 req[7] = { VT_BLOB_TYPE_HOST3D, flags, (u32)size, (u32)(size >> 32),
                         (u32)blob_id, (u32)(blob_id >> 32), virgl_res_id };

    return vt_fixed_request(g, c, VT_CMD_RESOURCE_CREATE_BLOB, req, virgl_res_id ? 7 : 6, 0, vt_deadline(g, c), -1);
}

/* The host can split any field, including the data byte that carries the
 * descriptor. Read only up to the next known boundary on the stream. */
static int
fixed_read_until(struct gpu_dev *g, struct vt_conn *c, u32 end)
{
    struct vt_fixed *x = &c->fixed;

    while (x->received < end) {
        u32 got;
        int e;

        if (gpu_should_abort(g))
            return GB_ECANCELED;
        if (vt_now_ms() >= x->deadline_ms)
            return GB_ETIMEDOUT;
        e = vt_recv_some_flags(g, c, (u8 *)x->rx + x->received, end - x->received, &got, GB_MSG_DONTWAIT);
        if (e == GB_EINTR || e == DEV_B_ERESTART)
            return GB_EAGAIN;
        if (e != 0)
            return e;
        if (c->violation)
            return GB_EPROTO;
        x->received += got;
    }
    return 0;
}

int
vt_sync_create_start(struct gpu_dev *g, struct vt_conn *c)
{
    const u32 req[2] = {0, 0};

    return vt_fixed_request(g, c, VT_CMD_SYNC_CREATE, req, 2, 1, vt_deadline(g, c), -1);
}

int
vt_sync_create_step(struct gpu_dev *g, struct vt_conn *c, u32 *id)
{
    const u32 *r = c->fixed.rx;
    int e = vt_fixed_send_step(g, c, 0);

    if (e == 0)
        e = fixed_read_until(g, c, 8);
    if (e != 0)
        return e;
    if (r[0] != 1 || r[1] != VT_CMD_SYNC_CREATE)        /* a wrong header ends the step now: without a deadline, waiting for the body would never end */
        return GB_EPROTO;
    e = fixed_read_until(g, c, 12);
    if (e != 0)
        return e;
    if (r[2] == 0 || c->nfds != 0)
        return GB_EPROTO;
    *id = r[2];
    return 0;
}

static int
fixed_read_fd(struct gpu_dev *g, struct vt_conn *c, u32 end, int *fd)
{
    int e = fixed_read_until(g, c, end + 1u);

    if (e != 0)
        return e;
    if (c->nfds != 1)
        return GB_EPROTO;
    *fd = c->fds[0];
    c->nfds = 0;
    return 0;
}

int
vt_sync_wait_start(struct gpu_dev *g, struct vt_conn *c, u32 sync_id, u64 value)
{
    const u32 req[] = {0, VT_WAIT_INFINITE, sync_id, (u32)value, (u32)(value >> 32)};

    return vt_fixed_request(g, c, VT_CMD_SYNC_WAIT, req, 5, 0, vt_deadline(g, c), -1);
}

/* The sync's current value: one ordered round trip that covers every fence already reached (the doorbell of the oldest fires; the rest need no wait of their own). */
int
vt_sync_read_start(struct gpu_dev *g, struct vt_conn *c, u32 sync_id)
{
    return vt_fixed_request(g, c, VT_CMD_SYNC_READ, &sync_id, 1, 2, vt_deadline(g, c), -1);
}

int
vt_sync_read_step(struct gpu_dev *g, struct vt_conn *c, u64 *value)
{
    const u32 *r = c->fixed.rx;
    int e = vt_fixed_send_step(g, c, 0);

    if (e == 0)
        e = fixed_read_until(g, c, 8);
    if (e != 0)
        return e;
    if (r[0] != 2 || r[1] != VT_CMD_SYNC_READ)
        return GB_EPROTO;
    e = fixed_read_until(g, c, 16);
    if (e != 0)
        return e;
    if (c->nfds != 0)
        return GB_EPROTO;
    *value = r[2] | ((u64)r[3] << 32);
    return 0;
}

int
vt_sync_wait_step(struct gpu_dev *g, struct vt_conn *c, int *fd)
{
    int e = vt_fixed_send_step(g, c, 0);

    if (e == 0)
        e = fixed_read_until(g, c, 8);
    if (e != 0)
        return e;
    if (c->fixed.rx[0] != 0 || c->fixed.rx[1] != VT_CMD_SYNC_WAIT)
        return GB_EPROTO;
    return fixed_read_fd(g, c, 8, fd);
}

int
vt_blob_step(struct gpu_dev *g, struct vt_conn *c, struct vt_blob_reply *out)
{
    struct vt_fixed *x = &c->fixed;
    u32 *r = x->rx;
    u32 end = 12, wanted = x->tx[0] == 7 ? x->tx[8] : 0;
    int e = vt_fixed_send_step(g, c, 0);

    if (e != 0)
        return e;
    e = fixed_read_until(g, c, 8);
    if (e != 0)
        return e;
    if (r[1] != VT_CMD_RESOURCE_CREATE_BLOB || (r[0] != 1 && r[0] != 2))
        return GB_EPROTO;
    e = fixed_read_until(g, c, (2u + r[0]) * 4u);
    if (e != 0)
        return e;
    *out = (struct vt_blob_reply){ .fd = -1 };
    if (r[0] == 2) {
        if (c->nfds != 0 || r[2] != 0 || (r[3] != GB_ENOMEM && r[3] != GB_EINVAL))
            return GB_EPROTO;
        out->peer_errno = r[3];
        return 0;
    }
    if (r[2] == 0 || (wanted != 0 && r[2] != wanted))
        return GB_EPROTO;
    out->res_id = r[2];
    return fixed_read_fd(g, c, end, &out->fd);
}

int
vt_fixed_start(struct gpu_dev *g, struct vt_conn *c, u32 op, const u32 *arg)
{
    return vt_fixed_request(g, c, op, arg, arg != NULL, 1, vt_deadline(g, c), -1);
}

int
vt_import_start(struct gpu_dev *g, struct vt_conn *c, u32 res_id, u64 size, int fd)
{
    const u32 args[4] = {res_id, (u32)size, (u32)(size >> 32), fd < 0 ? VT_IMPORT_GUEST_PAGES : 0};

    return vt_fixed_request(g, c, VT_CMD_RESOURCE_IMPORT, args, 4, 1, vt_deadline(g, c), fd);
}

int
vt_retire_start(struct gpu_dev *g, struct vt_conn *c, u32 kind, u32 id, u64 nonce,
                u64 deadline_ms)
{
    const u32 args[4] = {kind, id, (u32)nonce, (u32)(nonce >> 32)};

    return vt_fixed_request(g, c, VT_CMD_RESOURCE_RETIRE, args, 4, 5, deadline_ms, -1);
}

/* Asks for every entry of d.  No deadline, like a RESOURCE_RETIRE: a proof takes as long as the GPU does, and a dead server ends the connection. */
int
vt_retire_list_start(struct gpu_dev *g, struct vt_conn *c, u32 kind, const struct gpu_retire_list *d)
{
    u32 args[3 + 3 * VT_RETIRE_LIST_MAX];

    args[0] = d->n;
    args[1] = d->frame;
    args[2] = kind;
    for (u32 i = 0; i < d->n; i++) {
        args[3 + 3 * i] = d->e[i].id;
        args[4 + 3 * i] = d->e[i].number;
        args[5 + 3 * i] = d->e[i].after;
    }
    return vt_fixed_request(g, c, VT_CMD_RETIRE_LIST, args, 3 + 3 * d->n, 6, ~(u64)0, -1);
}

int
vt_fixed_step(struct gpu_dev *g, struct vt_conn *c, int block, u32 *status)
{
    struct vt_fixed *x = &c->fixed;
    int e = vt_fixed_send_step(g, c, block);

    if (e != 0)
        return e;
    do {
        u32 got;

        if (gpu_should_abort(g))
            return GB_ECANCELED;
        if (vt_now_ms() >= x->deadline_ms)
            return GB_ETIMEDOUT;
        e = vt_recv_some_flags(g, c, (u8 *)x->rx + x->received,
                               x->rx_len - x->received, &got, block ? 0 : GB_MSG_DONTWAIT);
        if (c->violation || c->nfds != 0)
            return GB_EPROTO;
        if (e == 0) {
            x->received += got;
            if (x->received >= 2u * sizeof(u32) && x->rx[0] == 1u &&
                ((x->tx[1] == VT_CMD_RESOURCE_CREATE_BLOB_PAGES && x->rx_len == 4u * sizeof(u32)) || (x->tx[1] == VT_CMD_RESOURCE_CREATE_BLOB_TICKET && x->rx_len == 7u * sizeof(u32)) ||
                 (x->tx[1] == VT_CMD_SIZE_3D && x->rx_len == 6u * sizeof(u32))))
                x->rx_len = 3u * sizeof(u32);       /* a refusal may carry the errno only (a final chunk refused before the server knew it was the last, a SIZE_3D refused) */
            if (x->received >= 2u * sizeof(u32) &&
                (x->rx[0] != x->rx_len / sizeof(u32) - 2u || x->rx[1] != x->tx[1]))
                return GB_EPROTO;
            if (x->received == x->rx_len) {
                if (x->tx[1] == VT_CMD_RESOURCE_RETIRE) {
                    if (x->rx[2] > VT_PROOF_REFUSED)
                        return GB_EPROTO;
                    for (u32 i = 0; i < 4; i++)
                        if (x->rx[3 + i] != x->tx[2 + i])
                            return GB_EPROTO;
                } else if (x->tx[1] == VT_CMD_RETIRE_LIST) {
                    const u32 n = x->tx[2];
                    const u64 done = x->rx[4] | (u64)x->rx[5] << 32, refused = x->rx[6] | (u64)x->rx[7] << 32;

                    if (x->rx[2] != n || x->rx[3] != x->tx[3] || !vt_list_answer_ok(n, done, refused))
                        return GB_EPROTO;
                } else if (x->rx[2] > 4095u) {
                    return GB_EPROTO;
                }
                *status = x->rx[2];
                return 0;
            }
        } else if (e != GB_EAGAIN && e != GB_EINTR && e != DEV_B_ERESTART) {
            return e;
        } else if (block) {
            gpu_wait_service(g);
        }
    } while (block);
    return GB_EAGAIN;
}

int
vt_virgl_submit_status(struct gpu_dev *g, struct vt_conn *c, u32 *status)
{
    int e;

    if (!c->submit_status_supported)
        return GB_EINVAL;              /* never send an unadvertised command */
    *status = 0;
    e = vt_send_cmd(g, c, VT_CMD_SUBMIT_STATUS, NULL, 0);
    if (e == 0)
        e = vt_virgl_status(g, c, VT_CMD_SUBMIT_STATUS, status);
    if (e != 0)
        return e;
    if (*status > 4095u) {
        *status = 0;
        return GB_EPROTO;
    }
    return (int)*status;
}

int
vt_virgl_layout(struct gpu_dev *g, struct vt_conn *c, const struct vgpu_xfer_3d *cmd,
                struct vt_virgl_layout *out)
{
    u32 request[12] = {10, VT_CMD_TRANSFER_LAYOUT,
                       cmd->resource_id, cmd->level,
                       cmd->box.x, cmd->box.y, cmd->box.z,
                       cmd->box.w, cmd->box.h, cmd->box.d,
                       cmd->stride, cmd->layer_stride};
    u32 words = 0;
    int e;

    VT_TRACE_CMD(c, VT_CMD_TRANSFER_LAYOUT);
    e = vt_send(g, c, request, sizeof(request));

    if (e == 0)
        e = vt_reply(g, c, VT_CMD_TRANSFER_LAYOUT, 6, &words);
    if (e == 0 && words != 6)
        e = GB_EPROTO;
    if (e == 0)
        e = vt_recv(g, c, out, sizeof(*out));
    return e;
}

/* The original socket transfers, not GET2/PUT2: those use a mapped server
 * resource's iov and transfer no socket data.  The box is in resource
 * coordinates; `data` starts at transfer offset zero. */
int
vt_virgl_xfer(struct gpu_dev *g, struct vt_conn *c, const struct vgpu_xfer_3d *cmd,
              u32 srv_id, void *data, u32 bytes, int readback)
{
    u32 msg[13] = { 11u + (readback ? 0u : (bytes + 3u) / 4u),
                    readback ? VT_CMD_TRANSFER_GET : VT_CMD_TRANSFER_PUT,
                    srv_id, cmd->level, cmd->stride, cmd->layer_stride,
                    cmd->box.x, cmd->box.y, cmd->box.z,
                    cmd->box.w, cmd->box.h, cmd->box.d, bytes };
    int e;

    VT_TRACE_CMD(c, readback ? VT_CMD_TRANSFER_GET : VT_CMD_TRANSFER_PUT);
    e = vt_send(g, c, msg, sizeof(msg));

    if (e == 0 && !readback)
        e = vt_send(g, c, data, bytes);
    if (!readback && c->hold != NULL)
        gpu_xfer_unlock(g, c->hold);            /* the bytes are in the socket: the buffer is free while the server answers */
    if (e == 0 && c->transfer_status_supported) {
        u32 status;
        e = vt_recv(g, c, &status, sizeof(status));
        if (e == 0 && status > 4095)
            e = GB_EPROTO;
        if (e == 0 && status)
            return status;
    }
    if (e == 0 && readback) {
        if (c->hold != NULL)
            gpu_xfer_lock(g, c->hold);          /* only now: the server's answer may be long in coming (the caller unlocks once it read the bytes) */
        e = vt_recv(g, c, data, bytes);
    }
    return e;
}
