/* core_snd_host_kernel.inc - the mock FreeBSD kernel (kq_op over poll(2), sockets, descriptors).  A piece of tests/core_snd_host.c (#included in place; not compiled on its own). */
/* ============================================================================================================================================================
 * Part 1: the mock FreeBSD kernel
 * ============================================================================================================================================================ */

#define MAXFD 4096
struct msock { int fd; };
struct mfile { void *data; int refs; int dupfd; int is_dir; };            /* f_data at offset 0 */
struct muio { void *iov; int iovcnt; long long offset; long resid; int segflg; int rw; void *td; };

static long files_live;
static int g_dirfd = -1;
static int g_fail_bell, g_kq_create_fail, g_finstall_fail, g_irq_fail, g_running;      /* test hooks */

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
    struct { int fd; void *udata; } reg[KQ_MAXREG];
    int nreg;
    int woken;
};
static struct mkq *kqs[MAXFD];
static pthread_mutex_t kqmu = PTHREAD_MUTEX_INITIALIZER;
static int kq_fail_wait;                            /* test: the next WAIT fails with this errno */
static int kq_fail_add;                             /* test: the next ADD fails with this errno */
static int kq_empty_storm;                          /* force alternating empty/interrupt returns */
static unsigned kq_empty_hits;
static long kq_waits, kq_adds, kq_dels, kq_wakes;

static void kq_poke(struct mkq *q) { char c = 1; ssize_t r = write(q->wfd, &c, 1); (void)r; }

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
    q = kq_get(kqfd);
    if (q == NULL)
        return -9;
    switch (op) {
    case LKL_KQ_ADD_READ_ONESHOT: {
        int e = __atomic_exchange_n(&kq_fail_add, 0, __ATOMIC_SEQ_CST);

        __atomic_add_fetch(&kq_adds, 1, __ATOMIC_RELAXED);
        if (e != 0)
            return -e;
        if (fd < 0 || fcntl(fd, F_GETFD) < 0)
            return -9;
        pthread_mutex_lock(&q->mu);
        for (i = 0; i < q->nreg && q->reg[i].fd != fd; i++)
            ;
        if (i == q->nreg) {
            if (q->nreg == KQ_MAXREG) {
                pthread_mutex_unlock(&q->mu);
                return -12;
            }
            q->nreg++;
        }
        q->reg[i].fd = fd;
        q->reg[i].udata = udata;
        pthread_mutex_unlock(&q->mu);
        kq_poke(q);
        return 0;
    }
    case LKL_KQ_DEL:
        __atomic_add_fetch(&kq_dels, 1, __ATOMIC_RELAXED);
        pthread_mutex_lock(&q->mu);
        for (i = 0; i < q->nreg; i++)
            if (q->reg[i].fd == fd) {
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
        if (__atomic_load_n(&kq_empty_storm, __ATOMIC_RELAXED))
            return (__atomic_add_fetch(&kq_empty_hits, 1, __ATOMIC_RELAXED) & 1u) ? 0 : -SB_EINTR;
        for (;;) {
            struct pollfd pf[KQ_MAXREG + 1];
            int fds[KQ_MAXREG];
            void *uds[KQ_MAXREG];
            int n, nr, pr, got = 0;
            long long left;

            pthread_mutex_lock(&q->mu);
            nr = q->nreg;
            for (i = 0; i < nr; i++) {
                fds[i] = q->reg[i].fd;
                uds[i] = q->reg[i].udata;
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
                pf[i + 1].events = POLLIN;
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

                if (!(rev & (POLLIN | POLLHUP | POLLERR | POLLRDHUP)))
                    continue;
                for (j = 0; j < q->nreg; j++)        /* still registered, with the same cookie (a close or DEL removes it) */
                    if (q->reg[j].fd == fds[i] && q->reg[j].udata == uds[i]) {
                        inreg = 1;
                        break;
                    }
                if (!inreg)
                    continue;
                if (ioctl(fds[i], FIONREAD, &avail) != 0)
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
            for (j = 0; j < kqs[i]->nreg; j++)
                if (kqs[i]->reg[j].fd == fd) {
                    kqs[i]->reg[j] = kqs[i]->reg[--kqs[i]->nreg];
                    break;
                }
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
static int g_send_fail;                                  /* test: the next send fails with this errno */
static int m_kern_sendit(void *td, int fd, void *mhv, int flags, void *ctl, int seg)
{
    struct fmsg *m = mhv;
    struct iovec iov = { m->iov->b, m->iov->l };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };
    ssize_t n;

    if (seg != 1 || !(flags & 0x20000) || ctl != NULL)
        abort();                                      /* UIO_SYSSPACE, MSG_NOSIGNAL, no control data from this client */
    __atomic_add_fetch(&g_send_calls, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&g_send_fail, __ATOMIC_RELAXED) != 0)
        return __atomic_exchange_n(&g_send_fail, 0, __ATOMIC_SEQ_CST);
    n = sendmsg(fd, &mh, MSG_NOSIGNAL);
    if (n < 0)
        return fb_errno(errno);
    td_of(td)->retval[0] = n;
    return 0;
}

static long g_recv_timeouts;
static int g_recv_fail;                                  /* test: the next receive fails with this errno */
static int m_soreceive(void *sov, void **psa, void *uiov, void **mp0, void **ctl, int *flagsp)
{
    struct msock *s = sov;
    struct muio *u = uiov;
    struct { void *b; unsigned long l; } *iov = u->iov;
    struct iovec v = { iov->b, (size_t)u->resid };
    ssize_t n;
    int fe = __atomic_exchange_n(&g_recv_fail, 0, __ATOMIC_SEQ_CST);

    if (psa != NULL || mp0 != NULL || ctl != NULL || *flagsp != 0 || u->segflg != 1)
        abort();                                      /* a blocking receive into kernel memory, no control data */
    if (fe != 0)
        return fe;
    n = recv(s->fd, v.iov_base, v.iov_len, 0);
    if (n < 0) {
        if (errno == EAGAIN)
            __atomic_add_fetch(&g_recv_timeouts, 1, __ATOMIC_RELAXED);
        return fb_errno(errno);
    }
    u->resid -= n;
    return 0;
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


/* the thunk for DK(): the dev layer's curthread is the mock thread-local td */
extern void *(*dev_test_curthread)(void);
