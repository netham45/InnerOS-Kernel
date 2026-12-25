/* core_gpu_host_kernel.inc - the mock FreeBSD kernel (kq_op over poll(2), sockets, descriptors, the shared-memory objects).  A piece of tests/core_gpu_host.c (#included in place; not compiled on its own). */
/* ============================================================================================================================================================
 * Part 1: the mock FreeBSD kernel
 * ============================================================================================================================================================ */

#define MAXFD 65536
struct msock { int fd; };
struct mfile { void *data; int refs; int dupfd; int is_dir; };            /* f_data at offset 0 */
struct muio { void *iov; int iovcnt; long long offset; long resid; int segflg; int rw; void *td; };
struct mmbuf { struct mmbuf *next; void *nextpkt; unsigned char *data; int len; unsigned char buf[256]; };

static pthread_mutex_t fmu = PTHREAD_MUTEX_INITIALIZER;
static long files_live, mbufs_live, shm_maps_live, shm_calls;
static int g_dirfd = -1;
static int g_kq_add_fail, g_kq_add_skip;                                                                         /* test hook: after g_kq_add_skip good ones, the next N read-watch registrations fail with ENOMEM */
static int g_fail_bell, g_kq_create_fail, g_finstall_fail, g_irq_fail, g_running;      /* test hooks */
#define M_SRV_PID 4242                                                                                         /* the mock server's "process" (LOCAL_PEERCRED of every server connection) */
static int g_srv_exited;                                                                                        /* test hook: that process has exited (LKL_KQ_PROC_GONE) */

/* the SHM registry: (dev, ino) of every object the mock server created as a "FreeBSD shared-memory object" */
static struct { dev_t dev; ino_t ino; } shm_reg[131072];
static int shm_nreg;

static int fb_errno(int e)
{
    switch (e) {
    case ECONNREFUSED: return 61;
    case ECONNRESET: return 54;
    case EPIPE: return 32;
    case EAGAIN: return 35;
    case ENOTCONN: return 57;
    case ENOENT: return 2;
    default: return e;
    }
}

static struct mock_td *td_of(void *td) { return td; }

/* ---- kq_op over poll(2): the contract of lkl_kimports.h --------------------------------------------------------------------------- */
#define KQ_MAXREG 4096
struct mkq {
    int rfd, wfd;                                   /* self-pipe: rfd is the "kqueue descriptor" */
    pthread_mutex_t mu;
    struct { int fd; short events; void *udata; } reg[KQ_MAXREG];
    int nreg;
    int woken;
};
static struct mkq *kqs[MAXFD];
static pthread_mutex_t kqmu = PTHREAD_MUTEX_INITIALIZER;
static int kq_fail_wait;                            /* test: the next WAIT fails with this errno */
static int kq_fail_add;                             /* test: the next ADD fails with this errno */
static long kq_waits, kq_adds, kq_dels, kq_wakes;
static int kq_old_write, kq_old_write_refused;
static int kq_tx_short_next, kq_tx_fd = -1, kq_tx_paused;
static int kq_tx_kq = -1;
static u32 kq_tx_hold_cmd;                            /* test: the next non-blocking send of this command finds its socket full, which stays full until kq_tx_release */
static u32 g_send_full_pct;                           /* this share of the non-blocking sends finds the socket full (a FreeBSD unix socket takes 8 KiB) */
static unsigned long kq_tx_cookie, kq_injected_cookie;
/* Preserve the pre-destroy slot-0 cookies: the test can deliver a kqueue
 * result after the registration has been removed and its fd reused. */
static unsigned long kq_ctx_stale_sock, kq_ctx_stale_bell, kq_ctx_inject;
static int kq_ctx_kq = -1;

static void kq_poke(struct mkq *q) { char c = 1; ssize_t r = write(q->wfd, &c, 1); (void)r; }

static void kq_poke_all(void)
{
    pthread_mutex_lock(&kqmu);
    for (int i = 0; i < MAXFD; i++)
        if (kqs[i] != NULL)
            kq_poke(kqs[i]);
    pthread_mutex_unlock(&kqmu);
}

static void kq_tx_release(void)
{
    __atomic_store_n(&kq_tx_fd, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&kq_tx_paused, 0, __ATOMIC_RELEASE);
    kq_poke_all();
}

/* LKL_KQ_CREATE: returns the kqueue descriptor (>= 0) or a negated errno */
static int kq_create(void)
{
    struct mkq *q;
    int p[2], fe = __atomic_load_n(&g_kq_create_fail, __ATOMIC_SEQ_CST);

    if (fe != 0)
        return -fe;
    if (__atomic_load_n(&g_fail_bell, __ATOMIC_SEQ_CST))        /* the next kthread (the doorbell pump) cannot be created */
        __atomic_store_n(&mock_kthread_enomem, 100000, __ATOMIC_SEQ_CST);
    q = calloc(1, sizeof(*q));
    if (pipe2(p, O_NONBLOCK | O_CLOEXEC) != 0) {
        free(q);
        return -24;
    }
    q->rfd = p[0];
    q->wfd = p[1];
    pthread_mutex_init(&q->mu, NULL);
    pthread_mutex_lock(&kqmu);
    kqs[q->rfd] = q;
    pthread_mutex_unlock(&kqmu);
    return q->rfd;
}

static struct mkq *kq_get(int kqfd)
{
    struct mkq *q = NULL;

    pthread_mutex_lock(&kqmu);
    if (kqfd >= 0 && kqfd < MAXFD)
        q = kqs[kqfd];
    pthread_mutex_unlock(&kqmu);
    return q;
}

static int m_kq_op(void *td, int op, int kqfd, int fd, void *udata, struct lkl_kq_event *ready, int nready, int timeout_ms)
{
    struct mkq *q;
    int i;

    (void)td;
    if (op == LKL_KQ_CREATE)
        return kq_create();
    if (op == LKL_KQ_PROC_GONE)
        return fd == M_SRV_PID ? __atomic_load_n(&g_srv_exited, __ATOMIC_ACQUIRE) : 1;
    q = kq_get(kqfd);
    if (q == NULL)
        return -9;
    switch (op) {
    case LKL_KQ_ADD_READ_ONESHOT:
    case LKL_KQ_ADD_WRITE_ONESHOT: {
        if (op == LKL_KQ_ADD_READ_ONESHOT && __atomic_load_n(&g_kq_add_fail, __ATOMIC_SEQ_CST) > 0 &&
            (__atomic_load_n(&g_kq_add_skip, __ATOMIC_SEQ_CST) <= 0 || __atomic_sub_fetch(&g_kq_add_skip, 1, __ATOMIC_SEQ_CST) < 0)) {
            __atomic_sub_fetch(&g_kq_add_fail, 1, __ATOMIC_SEQ_CST);
            return -12;
        }
        short events = op == LKL_KQ_ADD_READ_ONESHOT ? POLLIN : POLLOUT;
        int e = __atomic_exchange_n(&kq_fail_add, 0, __ATOMIC_SEQ_CST);

        __atomic_add_fetch(&kq_adds, 1, __ATOMIC_RELAXED);
        if (op == LKL_KQ_ADD_WRITE_ONESHOT && __atomic_load_n(&kq_old_write, __ATOMIC_ACQUIRE)) {
            __atomic_add_fetch(&kq_old_write_refused, 1, __ATOMIC_RELAXED);
            return -GB_EINVAL;
        }
        if (e != 0)
            return -e;
        if (fd < 0 || fcntl(fd, F_GETFD) < 0)
            return -9;
        pthread_mutex_lock(&q->mu);
        for (i = 0; i < q->nreg && (q->reg[i].fd != fd || q->reg[i].events != events); i++)
            ;
        if (i == q->nreg) {
            if (q->nreg == KQ_MAXREG) {
                pthread_mutex_unlock(&q->mu);
                return -12;
            }
            q->nreg++;
        }
        q->reg[i].fd = fd;
        q->reg[i].events = events;
        q->reg[i].udata = udata;
        if (op == LKL_KQ_ADD_WRITE_ONESHOT) {
            __atomic_store_n(&kq_tx_kq, kqfd, __ATOMIC_RELEASE);
            __atomic_store_n(&kq_tx_cookie, (unsigned long)udata, __ATOMIC_RELEASE);
        }
        if (udata != NULL && GPU_CK_CTX((u64)(unsigned long)udata) == 0) {
            u32 kind = GPU_CK_KIND((u64)(unsigned long)udata);

            if (kind == GPU_CK_SOCK || kind == GPU_CK_BELL) {
                __atomic_store_n(&kq_ctx_kq, kqfd, __ATOMIC_RELEASE);
                __atomic_store_n(kind == GPU_CK_SOCK ? &kq_ctx_stale_sock : &kq_ctx_stale_bell,
                                 (unsigned long)udata, __ATOMIC_RELEASE);
            }
        }
        pthread_mutex_unlock(&q->mu);
        kq_poke(q);
        return 0;
    }
    case LKL_KQ_DEL:
    case LKL_KQ_DEL_WRITE:
        __atomic_add_fetch(&kq_dels, 1, __ATOMIC_RELAXED);
        pthread_mutex_lock(&q->mu);
        for (i = 0; i < q->nreg; i++)
            if (q->reg[i].fd == fd && q->reg[i].events == (op == LKL_KQ_DEL ? POLLIN : POLLOUT)) {
                q->reg[i] = q->reg[--q->nreg];
                break;
            }
        pthread_mutex_unlock(&q->mu);
        kq_poke(q);
        return 0;
    case LKL_KQ_WAKE:
        __atomic_add_fetch(&kq_wakes, 1, __ATOMIC_RELAXED);
        pthread_mutex_lock(&q->mu);
        q->woken = 1;
        pthread_mutex_unlock(&q->mu);
        kq_poke(q);
        return 0;
    case LKL_KQ_WAIT: {
        long long deadline = timeout_ms < 0 ? -1 : now_ns() + (long long)timeout_ms * 1000000ll;
        int e = __atomic_exchange_n(&kq_fail_wait, 0, __ATOMIC_SEQ_CST);

        __atomic_add_fetch(&kq_waits, 1, __ATOMIC_RELAXED);
        if (e != 0)
            return -e;
        for (;;) {
            struct pollfd pf[KQ_MAXREG + 1];
            int fds[KQ_MAXREG];
            void *uds[KQ_MAXREG];
            int n, nr, pr, got = 0;
            long long left;

            if (kqfd == __atomic_load_n(&kq_ctx_kq, __ATOMIC_ACQUIRE)) {
                unsigned long cookie = __atomic_exchange_n(&kq_ctx_inject, 0, __ATOMIC_ACQ_REL);

                if (cookie != 0) {
                    ready[0] = (struct lkl_kq_event){ .udata = (void *)cookie, .flags = LKL_KQ_EV_EOF };
                    return 1;
                }
            }
            if (kqfd == __atomic_load_n(&kq_tx_kq, __ATOMIC_ACQUIRE)) {
                unsigned long cookie = __atomic_exchange_n(&kq_injected_cookie, 0, __ATOMIC_ACQ_REL);

                if (cookie != 0) {
                    ready[0] = (struct lkl_kq_event){ .udata = (void *)cookie };
                    return 1;
                }
            }
            pthread_mutex_lock(&q->mu);
            nr = q->nreg;
            for (i = 0; i < nr; i++) {
                fds[i] = q->reg[i].fd;
                uds[i] = q->reg[i].udata;
                pf[i + 1].events = q->reg[i].events;
                if (pf[i + 1].events == POLLOUT && __atomic_load_n(&kq_tx_paused, __ATOMIC_ACQUIRE) &&
                    fds[i] == __atomic_load_n(&kq_tx_fd, __ATOMIC_ACQUIRE))
                    pf[i + 1].events = 0;
            }
            if (q->woken) {                          /* a trigger stays pending until a WAIT consumed it */
                q->woken = 0;
                pthread_mutex_unlock(&q->mu);
                return 0;
            }
            pthread_mutex_unlock(&q->mu);
            pf[0].fd = q->rfd;
            pf[0].events = POLLIN;
            pf[0].revents = 0;
            for (i = 0; i < nr; i++) {
                pf[i + 1].fd = fds[i];
                pf[i + 1].revents = 0;
            }
            left = deadline < 0 ? -1 : (deadline - now_ns() + 999999) / 1000000;
            if (deadline >= 0 && left < 0)
                left = 0;
            pr = poll(pf, (nfds_t)(nr + 1), (int)left);
            if (pr < 0 && errno != EINTR)
                return -errno;
            if (pf[0].revents & POLLIN) {            /* poked: drain, re-read the registrations */
                char buf[64];

                while (read(q->rfd, buf, sizeof(buf)) > 0)
                    ;
            }
            pthread_mutex_lock(&q->mu);
            for (i = 0; i < nr && got < nready; i++) {
                int rev = pf[i + 1].revents, j, inreg = 0, avail = 0;

                if (!(rev & (POLLIN | POLLOUT | POLLHUP | POLLERR | POLLRDHUP)))
                    continue;
                for (j = 0; j < q->nreg; j++)        /* still registered, with the same cookie (a close or DEL removes it) */
                    if (q->reg[j].fd == fds[i] && q->reg[j].udata == uds[i]) {
                        inreg = 1;
                        break;
                    }
                if (!inreg)
                    continue;
                if (rev & POLLOUT)
                    avail = 1;
                else if (ioctl(fds[i], FIONREAD, &avail) != 0)
                    avail = 0;
                ready[got].udata = uds[i];
                ready[got].data = avail;
                ready[got].flags = (rev & (POLLHUP | POLLRDHUP)) ? LKL_KQ_EV_EOF : 0u;
                ready[got].pad = 0;
                got++;
                q->reg[j] = q->reg[--q->nreg];        /* ONESHOT */
            }
            n = got;
            pthread_mutex_unlock(&q->mu);
            if (n > 0)
                return n;
            pthread_mutex_lock(&q->mu);
            if (q->woken) {
                q->woken = 0;
                pthread_mutex_unlock(&q->mu);
                return 0;
            }
            pthread_mutex_unlock(&q->mu);
            if (deadline >= 0 && now_ns() >= deadline)
                return 0;
        }
    }
    default:
        return -22;
    }
}

static long kq_regs_live(void)
{
    long n = 0;
    int i;

    pthread_mutex_lock(&kqmu);
    for (i = 0; i < MAXFD; i++)
        if (kqs[i] != NULL) {
            pthread_mutex_lock(&kqs[i]->mu);
            n += kqs[i]->nreg;
            pthread_mutex_unlock(&kqs[i]->mu);
        }
    pthread_mutex_unlock(&kqmu);
    return n;
}

/* ---- descriptors and sockets -------------------------------------------------------------------------------------------------------------------------- */

static int m_kern_shutdown(void *td, int fd, int how)
{
    (void)td;
    if (fd < 0 || fd >= MAXFD)
        return 9;
    return shutdown(fd, how == 1 ? SHUT_WR : how == 0 ? SHUT_RD : SHUT_RDWR) == 0 ? 0 : errno;
}

static int m_kern_close(void *td, int fd)
{
    struct mkq *q;
    int i;

    (void)td;
    if (fd < 0 || fd >= MAXFD)
        return 9;
    pthread_mutex_lock(&kqmu);
    q = kqs[fd];
    kqs[fd] = NULL;
    for (i = 0; i < MAXFD; i++)                      /* closing a descriptor drops every kqueue registration made for it */
        if (kqs[i] != NULL) {
            int j;

            pthread_mutex_lock(&kqs[i]->mu);
            for (j = 0; j < kqs[i]->nreg; )
                if (kqs[i]->reg[j].fd == fd) {
                    kqs[i]->reg[j] = kqs[i]->reg[--kqs[i]->nreg];
                } else
                    j++;
            pthread_mutex_unlock(&kqs[i]->mu);
            kq_poke(kqs[i]);
        }
    pthread_mutex_unlock(&kqmu);
    if (q != NULL) {
        close(q->wfd);
        close(q->rfd);
        pthread_mutex_destroy(&q->mu);
        free(q);
        return 0;
    }
    return close(fd) == 0 ? 0 : fb_errno(errno);
}

static int m_kern_socket(void *td, int dom, int type, int proto)
{
    int fd;

    (void)proto;
    if (dom != 1 || type != 1)
        abort();                                      /* AF_UNIX, a BLOCKING SOCK_STREAM (the client sets timeouts instead) */
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return fb_errno(errno);
    td_of(td)->retval[0] = fd;
    return 0;
}

static int m_kern_setsockopt(void *td, int fd, int level, int name, const void *val, int seg, unsigned size)
{
    int o;

    (void)td;
    if (level != 0xffff || seg != 1)
        abort();
    switch (name) {
    case 0x1005: o = SO_SNDTIMEO; break;
    case 0x1006: o = SO_RCVTIMEO; break;
    case 0x1001: o = SO_SNDBUF; break;
    case 0x1002: o = SO_RCVBUF; break;
    default: abort();
    }
    if ((o == SO_SNDTIMEO || o == SO_RCVTIMEO) && size != 16)
        abort();                                      /* struct timeval on amd64 FreeBSD */
    return setsockopt(fd, SOL_SOCKET, o, val, size) == 0 ? 0 : fb_errno(errno);
}

/* LOCAL_PEERCRED only: the FreeBSD struct xucred of the process that listened (the mock server is a thread of this process: it stands for process M_SRV_PID). */
static int m_kern_getsockopt(void *td, int fd, int level, int name, void *val, int seg, unsigned *size)
{
    unsigned char cr[88];
    int pid = M_SRV_PID;

    (void)td;
    (void)fd;
    if (level != 0 || name != 1 || seg != 1 || *size != sizeof(cr))
        abort();
    memset(cr, 0, sizeof(cr));                       /* cr_version 0 */
    memcpy(cr + 80, &pid, sizeof(pid));
    memcpy(val, cr, sizeof(cr));
    return 0;
}

static int g_connect_calls, g_connect_fail;
static int m_kern_connectat(void *td, int dirfd, int fd, void *sav)
{
    const unsigned char *sa = sav;
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    char name[104];
    int len = sa[0] - 2;

    (void)td;
    __atomic_add_fetch(&g_connect_calls, 1, __ATOMIC_RELAXED);
    if (sa[1] != 1 || dirfd < 0 || len < 2 || len > 104)
        return 22;
    if (__atomic_load_n(&g_connect_fail, __ATOMIC_RELAXED))
        return __atomic_load_n(&g_connect_fail, __ATOMIC_RELAXED);
    memcpy(name, sa + 2, (size_t)len);
    name[len] = 0;
    {
        char full[256];

        snprintf(full, sizeof(full), "/proc/self/fd/%d/%s", dirfd, name);
        if (strlen(full) >= sizeof(un.sun_path))
            return 63;
        memcpy(un.sun_path, full, strlen(full) + 1);
    }
    return connect(fd, (struct sockaddr *)&un, sizeof(un)) == 0 ? 0 : fb_errno(errno);
}

struct fmsg { void *name; unsigned namelen, p0; struct { void *b; unsigned long l; } *iov; int iovlen, p1; void *ctl; unsigned ctll; int flags; };
static long g_send_calls;
static long g_send_fd_calls;
static int g_send_fd_fail;                            /* test hook: the next control send fails with this FreeBSD errno (the control mbuf is consumed all the same) */
static void m_m_freem(void *mv);
static int m_kern_sendit(void *td, int fd, void *mhv, int flags, void *ctl, int seg)
{
    struct fmsg *m = mhv;
    struct iovec iov = { m->iov->b, m->iov->l };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };
    char control[CMSG_SPACE(sizeof(int))];
    ssize_t n;
    int fe, short_tx = 0;
    u32 cmd = 0;

    char cbuf[CMSG_SPACE(sizeof(int) * 4)];

    if (seg != 1 || !(flags & 0x20000))
        abort();                                      /* UIO_SYSSPACE, MSG_NOSIGNAL */
    __atomic_add_fetch(&g_send_calls, 1, __ATOMIC_RELAXED);
    if (fd == __atomic_load_n(&kq_tx_fd, __ATOMIC_ACQUIRE)) {
        if (ctl != NULL)
            abort();
        __atomic_store_n(&kq_tx_paused, 1, __ATOMIC_RELEASE);
        if (!(flags & GB_MSG_DONTWAIT))
            usleep(1000);
        return GB_EAGAIN;
    }
    /* a fixed request (RESOURCE_ATTACH_GLOBAL, SUBMIT_STATUS), not the command stream in front of it */
    if (iov.iov_len >= 8)
        memcpy(&cmd, (const char *)iov.iov_base + 4, 4);
    if ((flags & GB_MSG_DONTWAIT) && cmd != 0 && cmd == __atomic_load_n(&kq_tx_hold_cmd, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&kq_tx_hold_cmd, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&kq_tx_fd, fd, __ATOMIC_RELEASE);
        __atomic_store_n(&kq_tx_paused, 1, __ATOMIC_RELEASE);
        return GB_EAGAIN;
    }
    if ((flags & GB_MSG_DONTWAIT) && (cmd == 0x101 || cmd == 0x109) &&
        __atomic_exchange_n(&kq_tx_short_next, 0, __ATOMIC_ACQ_REL)) {
        if (iov.iov_len < 4)
            abort();
        short_tx = 1;
        iov.iov_len = 3;                 /* fragment even the fixed-size request header */
    }
    if ((flags & GB_MSG_DONTWAIT) && ctl == NULL && __atomic_load_n(&g_send_full_pct, __ATOMIC_RELAXED) != 0) {
        static u32 state = 1;
        const u32 x = __atomic_add_fetch(&state, 0x9e3779b9u, __ATOMIC_RELAXED);

        if (((x ^ x >> 15) * 0x2c1b3c6du >> 16) % 100u < __atomic_load_n(&g_send_full_pct, __ATOMIC_RELAXED)) {
            usleep(x % 300u);
            return GB_EAGAIN;
        }
    }
    if (ctl != NULL) {                                /* SCM_RIGHTS in the FreeBSD layout (u32 len, int level, int type, ints at 16): the Wayland client sends pool descriptors; consumed whatever happens */
        struct mmbuf *c = ctl;
        unsigned clen;
        int level, type;

        memcpy(&clen, c->data, 4);
        memcpy(&level, c->data + 4, 4);
        memcpy(&type, c->data + 8, 4);
        if (level != 0xffff || type != 1 || clen < 20 || clen > 16 + 4 * 4 || c->next != NULL)
            abort();
        if (clen == 20) {                             /* S1: the one-descriptor RESOURCE_IMPORT message (gpud vtest): counted, and a failure can be injected (consumed like any control) */
            __atomic_add_fetch(&g_send_fd_calls, 1, __ATOMIC_RELAXED);
            fe = __atomic_exchange_n(&g_send_fd_fail, 0, __ATOMIC_SEQ_CST);
            if (fe != 0) {
                free(ctl);
                __atomic_sub_fetch(&mbufs_live, 1, __ATOMIC_RELAXED);
                return fe;
            }
        }
        memset(cbuf, 0, sizeof(cbuf));
        mh.msg_control = cbuf;
        mh.msg_controllen = CMSG_SPACE(clen - 16);
        {
            struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);

            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(clen - 16);
            memcpy(CMSG_DATA(cm), c->data + 16, clen - 16);
        }
    }
    n = sendmsg(fd, &mh, MSG_NOSIGNAL | ((flags & GB_MSG_DONTWAIT) ? MSG_DONTWAIT : 0));
    if (n > 0 && short_tx)
        __atomic_store_n(&kq_tx_fd, fd, __ATOMIC_RELEASE);
    if (ctl != NULL) {
        free(ctl);
        __atomic_sub_fetch(&mbufs_live, 1, __ATOMIC_RELAXED);
    }
    if (n < 0)
        return fb_errno(errno);
    td_of(td)->retval[0] = n;
    return 0;
}

/* m_get2 / shm_create / kern_ftruncate: the pieces the Wayland client needs (control mbufs, anonymous shared-memory objects) */
static void *m_m_get2(int size, int how, short type, int flags)
{
    struct mmbuf *m = calloc(1, sizeof(*m));

    (void)how; (void)type; (void)flags;
    if (size > (int)sizeof(m->buf))
        abort();
    m->data = m->buf;
    __atomic_add_fetch(&mbufs_live, 1, __ATOMIC_RELAXED);
    return m;
}
static int m_shm_create(void *td, int *fdp)
{
    struct stat st;
    int fd = memfd_create("wlpool", MFD_CLOEXEC);

    (void)td;
    if (fd < 0)
        return 24;
    if (fstat(fd, &st) == 0 && shm_nreg < 131072) {
        shm_reg[shm_nreg].dev = st.st_dev;
        shm_reg[shm_nreg].ino = st.st_ino;
        shm_nreg++;
    }
    *fdp = fd;
    return 0;
}
static int m_kern_ftruncate(void *td, int fd, long long len)
{
    (void)td;
    return ftruncate(fd, (off_t)len) == 0 ? 0 : fb_errno(errno);
}

static long g_recv_timeouts;
static int m_soreceive(void *sov, void **psa, void *uiov, void **mp0, void **ctl, int *flagsp)
{
    struct msock *s = sov;
    struct muio *u = uiov;
    struct { void *b; unsigned long l; } *iov = u->iov;
    struct iovec v = { iov->b, (size_t)u->resid };
    char cbuf[256];
    struct msghdr mh = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
    ssize_t n;

    if (psa != NULL || mp0 != NULL || (*flagsp & ~GB_MSG_DONTWAIT) != 0 || u->segflg != 1)
        abort();
    n = recvmsg(s->fd, &mh, (*flagsp & GB_MSG_DONTWAIT) ? MSG_DONTWAIT : 0);
    if (n < 0) {
        if (errno == EAGAIN)
            __atomic_add_fetch(&g_recv_timeouts, 1, __ATOMIC_RELAXED);
        return fb_errno(errno);
    }
    u->resid -= n;
    if (ctl != NULL && mh.msg_controllen > 0) {
        struct cmsghdr *cm;
        struct mmbuf *head = NULL, **tail = &head;

        for (cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm)) {
            struct mmbuf *m = calloc(1, sizeof(*m));       /* FreeBSD layout: u32 len, int level, int type, data at 16 */
            unsigned dlen = (unsigned)(cm->cmsg_len - sizeof(*cm));
            unsigned clen = 16 + dlen;
            int lv = cm->cmsg_level == SOL_SOCKET ? 0xffff : cm->cmsg_level;

            m->data = m->buf;
            memcpy(m->buf, &clen, 4);
            memcpy(m->buf + 4, &lv, 4);
            memcpy(m->buf + 8, &cm->cmsg_type, 4);
            memcpy(m->buf + 16, CMSG_DATA(cm), dlen);
            m->len = (int)clen;
            *tail = m;
            tail = &m->next;
            __atomic_add_fetch(&mbufs_live, 1, __ATOMIC_RELAXED);
        }
        *ctl = head;
    }
    return 0;
}

static void m_m_freem(void *mv)
{
    struct mmbuf *m = mv, *n;

    for (; m != NULL; m = n) {
        n = m->next;
        free(m);
        __atomic_sub_fetch(&mbufs_live, 1, __ATOMIC_RELAXED);
    }
}

static int m_fget(void *td, int fd, const void *rights, void **fpp)
{
    struct mfile *f;
    struct stat st;

    (void)td; (void)rights;
    if (fd < 0 || fd >= MAXFD || fstat(fd, &st) != 0)
        return 9;
    f = calloc(1, sizeof(*f));
    f->dupfd = -1;
    f->refs = 1;
    if (S_ISSOCK(st.st_mode)) {
        struct msock *s = calloc(1, sizeof(*s));

        s->fd = fd;
        f->data = s;
    } else {
        f->dupfd = dup(fd);
        f->is_dir = S_ISDIR(st.st_mode);
    }
    __atomic_add_fetch(&files_live, 1, __ATOMIC_RELAXED);
    *fpp = f;
    return 0;
}

static int m_fdrop(void *fp, void *td)
{
    struct mfile *f = fp;

    (void)td;
    if (--f->refs == 0) {
        free(f->data);
        if (f->dupfd >= 0)
            close(f->dupfd);
        free(f);
        __atomic_sub_fetch(&files_live, 1, __ATOMIC_RELAXED);
    }
    return 0;
}

static int m_finstall(void *td, void *fp, int *fd, int flags, void *fcaps)
{
    struct mfile *f = fp;

    (void)td; (void)flags; (void)fcaps;
    if (__atomic_load_n(&g_finstall_fail, __ATOMIC_SEQ_CST))
        return __atomic_load_n(&g_finstall_fail, __ATOMIC_SEQ_CST);
    if (f->dupfd < 0)
        return 22;
    *fd = dup(f->dupfd);                              /* the "kproc table" descriptor: a real dup */
    return *fd >= 0 ? 0 : 24;
}

static int shm_registered(const struct stat *st)
{
    int i, r = 0;

    pthread_mutex_lock(&fmu);
    for (i = 0; i < shm_nreg; i++)
        if (shm_reg[i].dev == st->st_dev && shm_reg[i].ino == st->st_ino)
            r = 1;
    pthread_mutex_unlock(&fmu);
    return r;
}

static int m_shm_file_info(void *fp, unsigned long long *size, unsigned *flags)
{
    struct mfile *f = fp;
    struct stat st;

    if (f->dupfd < 0 || fstat(f->dupfd, &st) != 0 || !shm_registered(&st))
        return 22;
    *size = (unsigned long long)st.st_size;
    *flags = 1u;
    return 0;
}

static int g_shm_map_fail;
static int m_shm_map(void *fp, unsigned long size, long long off, void **memp)
{
    struct mfile *f = fp;
    void *m;

    if (__atomic_load_n(&g_shm_map_fail, __ATOMIC_RELAXED))
        return 12;
    if ((off & 4095) != 0 || (size & 4095) != 0)
        abort();
    m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, f->dupfd, (off_t)off);
    if (m == MAP_FAILED)
        return 12;
    *memp = m;
    __atomic_add_fetch(&shm_maps_live, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&shm_calls, 1, __ATOMIC_RELAXED);
    return 0;
}
static int m_shm_unmap(void *fp, void *mem, unsigned long size)
{
    (void)fp;
    munmap(mem, size);
    __atomic_sub_fetch(&shm_maps_live, 1, __ATOMIC_SEQ_CST);
    return 0;
}
static unsigned long long m_kextract(unsigned long long va) { return va; }
static void *m_p2vp(unsigned long long pa) { return (void *)(unsigned long)pa; }     /* the "vm_page" of a kernel address is the address itself: readable by the test */

/* the thunk for DK(): the dev layer's curthread is the mock thread-local td */
extern void *(*dev_test_curthread)(void);

