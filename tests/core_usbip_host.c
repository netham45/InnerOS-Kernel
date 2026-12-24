/*
 * Host test of core/dev/dev_usbip.c (+ the real core/host): the lkl-usb thread against mocked kernel imports that map onto real libc sockets, and a
 * fake usbipd (a thread of this test) on 127.0.0.1.  The test plays the guest (host_usb calls) and the net layer (lkl_net_adopt / lkl_net_drop: the
 * handle stands for the socket; "the guest closes it" closes the descriptor, as LKL_HOST_SOCKET_CLOSE does).
 * Run by tests/core_usbip_host.py.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_net.h"
#include "fd_acct.h"
#include "dev_usbip.h"

static long long
now_ns(void)                                         /* core_host_mock.h's clock */
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

#include "core_host_mock.h"

static int g_checks, g_fail;                         /* CHECK runs on the test, server and core threads */
#define CHECK(c) do { __atomic_add_fetch(&g_checks, 1, __ATOMIC_RELAXED); \
    if (!(c)) { __atomic_add_fetch(&g_fail, 1, __ATOMIC_RELAXED); fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

_Static_assert(sizeof(struct lkl_host_usb_request) == 56 && offsetof(struct lkl_host_usb_request, event) == 8 &&
               offsetof(struct lkl_host_usb_request, devid) == 12 && offsetof(struct lkl_host_usb_request, speed) == 16 &&
               offsetof(struct lkl_host_usb_request, irq) == 20 && offsetof(struct lkl_host_usb_request, busid) == 24, "host_usb request layout");
_Static_assert(sizeof(struct lkl_snap_usbip) == 16 + 9 * 8 + 8 + 8 * 8, "snapshot layout");

static void
msleep(unsigned ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

    nanosleep(&ts, NULL);
}

/* ---- the kernel imports over libc ---------------------------------------------------------------- */

struct muio { void *iov; int iovcnt; long long offset; long resid; int segflg; int rw; void *td; };
struct mfile { void *f_data; };
struct miov { void *base; unsigned long len; };
struct mmsghdr_fb { void *name; unsigned namelen, pad0; struct miov *iov; int iovlen, pad1; void *control; unsigned controllen; int flags; };

static int g_port;                                   /* the fake usbipd's port: the core's 3240 goes there */
static long files_live, fds_open;

static int
fb_errno(int e)
{
    switch (e) {
    case ECONNREFUSED: return 61;
    case ECONNRESET: return 54;
    case EAGAIN: return 35;
    case EPIPE: return 32;
    case EINPROGRESS: return 36;
    case ETIMEDOUT: return 60;
    default: return e;
    }
}

static int
m_socket(void *td, int dom, int type, int proto)
{
    int fd;

    CHECK(dom == 2 && type == 1 && proto == 0);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return fb_errno(errno);
    __atomic_add_fetch(&fds_open, 1, __ATOMIC_SEQ_CST);
    ((struct mock_td *)td)->retval[0] = fd;
    return 0;
}

static int
m_close(void *td, int fd)
{
    (void)td;
    __atomic_sub_fetch(&fds_open, 1, __ATOMIC_SEQ_CST);
    return close(fd) ? fb_errno(errno) : 0;
}

static int
m_setsockopt(void *td, int fd, int level, int name, const void *val, int seg, unsigned len)
{
    (void)td;
    CHECK(seg == 1);
    if (level == 6 && name == 1)
        return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, val, len) ? fb_errno(errno) : 0;
    CHECK(level == 0xffff && (name == 0x1005 || name == 0x1006) && len == 16);
    {
        const long *tv = val;
        struct timeval t = { tv[0], tv[1] };

        return setsockopt(fd, SOL_SOCKET, name == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO, &t, sizeof(t)) ? fb_errno(errno) : 0;
    }
}

static int
m_connectat(void *td, int dirfd, int fd, void *sa)
{
    const unsigned char *b = sa;
    struct sockaddr_in a = { .sin_family = AF_INET };

    (void)td;
    CHECK(dirfd == -100 && b[0] == 16 && b[1] == 2 && (b[2] << 8 | b[3]) == 3240 && b[4] == 127 && b[7] == 1);
    a.sin_port = htons((uint16_t)__atomic_load_n(&g_port, __ATOMIC_SEQ_CST));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    {
        struct timeval none = { 0, 0 }, kept;
        socklen_t length = sizeof(kept);
        int e;

        /* FreeBSD's connect takes no limit from SO_SNDTIMEO (Linux's does): only a nonblocking socket is not held. */
        CHECK(getsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &kept, &length) == 0);
        CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &none, sizeof(none)) == 0);
        e = connect(fd, (struct sockaddr *)&a, sizeof(a)) ? fb_errno(errno) : 0;
        CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &kept, sizeof(kept)) == 0);
        return e;
    }
}

static int
m_getsockopt(void *td, int fd, int level, int name, void *val, int seg, unsigned *len)
{
    int err = 0;
    socklen_t length = sizeof(err);

    (void)td;
    CHECK(level == 0xffff && name == 0x1007 && seg == 1 && *len == sizeof(err));
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &length))
        return fb_errno(errno);
    *(int *)val = err ? fb_errno(err) : 0;
    return 0;
}

static int
m_getpeername(void *td, int fd, void **sa, unsigned *len)
{
    struct sockaddr_storage a;
    socklen_t length = sizeof(a);

    (void)td; (void)len;
    if (getpeername(fd, (struct sockaddr *)&a, &length))
        return fb_errno(errno);
    *sa = malloc(16);
    return 0;
}

static int
m_sendit(void *td, int fd, void *mhp, int flags, void *control, int seg)
{
    struct mmsghdr_fb *mh = mhp;
    ssize_t n;

    CHECK(control == NULL && seg == 1 && mh->iovlen == 1 && flags == 0x20000);
    n = send(fd, mh->iov[0].base, mh->iov[0].len, MSG_NOSIGNAL);
    if (n < 0)
        return fb_errno(errno);
    ((struct mock_td *)td)->retval[0] = n;
    return 0;
}

static int
m_fget(void *td, int fd, const void *rights, void **fpp)
{
    struct mfile *f = malloc(sizeof(*f));

    (void)td; (void)rights;
    f->f_data = (void *)(intptr_t)(fd + 1);
    __atomic_add_fetch(&files_live, 1, __ATOMIC_SEQ_CST);
    *fpp = f;
    return 0;
}

static int
m_fdrop(void *fp, void *td)
{
    (void)td;
    __atomic_sub_fetch(&files_live, 1, __ATOMIC_SEQ_CST);
    free(fp);
    return 0;
}

static int
m_soreceive(void *so, void **psa, void *uiov, void **mp0, void **control, int *flags)
{
    struct muio *u = uiov;
    struct miov *iov = u->iov;
    ssize_t n;

    CHECK(psa == NULL && mp0 == NULL && control == NULL && u->iovcnt == 1 && (*flags & 0x40));
    n = recv((int)(intptr_t)so - 1, iov->base, iov->len, MSG_WAITALL);
    if (n < 0)
        return fb_errno(errno);
    u->resid -= n;
    return 0;
}

static int
m_ioctl(void *td, int fd, unsigned long com, void *data)
{
    int flags = fcntl(fd, F_GETFL);

    (void)td;
    CHECK(com == 0x8004667eUL);
    return fcntl(fd, F_SETFL, *(int *)data ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) ? fb_errno(errno) : 0;
}

/* ---- the net layer's adoption ------------------------------------------------------------------- */

#define ADOPTED_MAX 256
static struct { unsigned long handle; int fd; } adopted[ADOPTED_MAX];
static unsigned long next_handle = 1;
static long adopts, drops, adopt_refuse;
static pthread_mutex_t net_mu = PTHREAD_MUTEX_INITIALIZER;

int
lkl_net_adopt(int fd, unsigned long *handle)
{
    int i;

    pthread_mutex_lock(&net_mu);
    CHECK((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0);  /* the net layer's sockets are nonblocking */
    if (__atomic_load_n(&adopt_refuse, __ATOMIC_SEQ_CST)) {
        pthread_mutex_unlock(&net_mu);
        return 24;
    }
    for (i = 0; i < ADOPTED_MAX && adopted[i].handle != 0; i++)
        ;
    CHECK(i < ADOPTED_MAX);
    adopted[i].handle = *handle = next_handle++;
    adopted[i].fd = fd;
    adopts++;
    pthread_mutex_unlock(&net_mu);
    return 0;
}

/* LKL_HOST_SOCKET_CLOSE of an adopted handle: 1 when it was open. */
static int
net_close(unsigned long handle)
{
    int i, found = 0;

    pthread_mutex_lock(&net_mu);
    for (i = 0; i < ADOPTED_MAX; i++)
        if (adopted[i].handle == handle) {
            close(adopted[i].fd);
            __atomic_sub_fetch(&fds_open, 1, __ATOMIC_SEQ_CST);
            lkl_fd_acct_close(LKL_FA_SOCK);
            adopted[i].handle = 0;
            found = 1;
            break;
        }
    pthread_mutex_unlock(&net_mu);
    return found;
}

void
lkl_net_drop(unsigned long handle)
{
    CHECK(net_close(handle));                        /* only ever a handle nobody else closed */
    __atomic_add_fetch(&drops, 1, __ATOMIC_SEQ_CST);
}

static int
net_open_count(void)
{
    int i, n = 0;

    pthread_mutex_lock(&net_mu);
    for (i = 0; i < ADOPTED_MAX; i++)
        n += adopted[i].handle != 0;
    pthread_mutex_unlock(&net_mu);
    return n;
}

/* ---- the fake usbipd ----------------------------------------------------------------------------- */

#define DEVS 16
#define CONNS 64
static struct fdev { char busid[32]; unsigned speed, devnum; int present, refuse; long imports; } devs[DEVS];
static pthread_mutex_t srv_mu = PTHREAD_MUTEX_INITIALIZER;
static int srv_listen_fd = -1, srv_stop, srv_mute;   /* mute: accept and never answer */
static int srv_one_list;                             /* close after each list, as a usbipd that serves one per connection */
static int srv_slam;                                 /* this many connections are closed on accept: a usbipd with no room */
static long srv_accepts;
static struct sconn { int fd, dev; unsigned char in[64]; unsigned have; } sconns[CONNS];
static pthread_t srv_thread;

static void put32(unsigned char *p, unsigned v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static void
record(unsigned char *r, const struct fdev *d)
{
    memset(r, 0, 312);
    snprintf((char *)r + 256, 32, "%s", d->busid);
    put32(r + 288, 1);
    put32(r + 292, d->devnum);
    put32(r + 296, d->speed);
    r[311] = 1;
}

static void
sconn_close(struct sconn *c)
{
    close(c->fd);
    c->fd = -1;
}

static void
serve(struct sconn *c)                               /* srv_mu held */
{
    unsigned char out[12 + DEVS * 316];
    unsigned code = c->in[2] << 8 | c->in[3], i, n = 0, off = 12;

    if (srv_mute)
        return;
    memcpy(out, (const unsigned char[]){ 1, 0x11, 0, 0, 0, 0, 0, 0 }, 8);
    if (code == 0x8005) {
        out[3] = 5;
        for (i = 0; i < DEVS; i++)
            if (devs[i].present) {
                record(out + off, &devs[i]);
                off += 312;
                memcpy(out + off, (const unsigned char[]){ 3, 1, 1, 0 }, 4);
                off += 4;
                n++;
            }
        put32(out + 8, n);
        CHECK(send(c->fd, out, off, MSG_NOSIGNAL) == (ssize_t)off);
        c->have = 0;                                  /* the connection takes the next request */
        if (srv_one_list)
            sconn_close(c);
        return;
    }
    CHECK(code == 0x8003);
    if (c->have < 40)
        return;
    out[3] = 3;
    for (i = 0; i < DEVS; i++)
        if (devs[i].present && strncmp((char *)c->in + 8, devs[i].busid, 32) == 0)
            break;
    CHECK(i < DEVS);
    devs[i].imports++;
    if (devs[i].refuse) {
        out[7] = 1;
        CHECK(send(c->fd, out, 8, MSG_NOSIGNAL) == 8);
        sconn_close(c);
        return;
    }
    record(out + 8, &devs[i]);
    CHECK(send(c->fd, out, 320, MSG_NOSIGNAL) == 320);
    c->dev = (int)i;
}

static void *
server(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&srv_stop, __ATOMIC_SEQ_CST)) {
        struct pollfd p[CONNS + 1];
        int i;

        pthread_mutex_lock(&srv_mu);
        p[0] = (struct pollfd){ srv_listen_fd, POLLIN, 0 };
        for (i = 0; i < CONNS; i++)
            p[i + 1] = (struct pollfd){ sconns[i].fd, POLLIN, 0 };
        pthread_mutex_unlock(&srv_mu);
        if (poll(p, CONNS + 1, 20) <= 0)
            continue;
        pthread_mutex_lock(&srv_mu);
        if ((p[0].revents & POLLIN) && srv_listen_fd >= 0 && p[0].fd == srv_listen_fd) {
            int fd = accept(srv_listen_fd, NULL, NULL);

            for (i = 0; i < CONNS && sconns[i].fd >= 0; i++)
                ;
            srv_accepts += fd >= 0;
            if (fd >= 0 && srv_slam) {
                srv_slam--;
                close(fd);
            } else if (fd >= 0 && i < CONNS)
                sconns[i] = (struct sconn){ .fd = fd, .dev = -1 };
            else if (fd >= 0)
                close(fd);
        }
        for (i = 0; i < CONNS; i++) {
            struct sconn *c = &sconns[i];
            ssize_t got;

            if (c->fd < 0 || p[i + 1].fd != c->fd || !(p[i + 1].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            got = recv(c->fd, c->in + c->have, sizeof(c->in) - c->have, MSG_DONTWAIT);
            if (got <= 0) {
                sconn_close(c);
                continue;
            }
            c->have += (unsigned)got;
            if (c->have >= 8 && c->dev < 0)
                serve(c);
        }
        pthread_mutex_unlock(&srv_mu);
    }
    return NULL;
}

static void
srv_start(void)
{
    struct sockaddr_in a = { .sin_family = AF_INET };
    socklen_t len = sizeof(a);
    int one = 1, fd = socket(AF_INET, SOCK_STREAM, 0);

    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)g_port);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    CHECK(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(fd, 16) == 0);
    CHECK(getsockname(fd, (struct sockaddr *)&a, &len) == 0);
    __atomic_store_n(&g_port, ntohs(a.sin_port), __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&srv_mu);
    srv_listen_fd = fd;
    pthread_mutex_unlock(&srv_mu);
}

/* usbipd dies: the listener and every connection close. */
static void
srv_kill(void)
{
    int i;

    pthread_mutex_lock(&srv_mu);
    close(srv_listen_fd);
    srv_listen_fd = -1;
    for (i = 0; i < CONNS; i++)
        if (sconns[i].fd >= 0)
            sconn_close(&sconns[i]);
    pthread_mutex_unlock(&srv_mu);
}

static void
dev_set(int i, const char *busid, unsigned speed, int present)
{
    pthread_mutex_lock(&srv_mu);
    snprintf(devs[i].busid, sizeof(devs[i].busid), "%s", busid);
    devs[i].speed = speed;
    devs[i].devnum = (unsigned)i + 2;
    devs[i].present = present;
    pthread_mutex_unlock(&srv_mu);
}

static long
dev_imports(int i)
{
    long n;

    pthread_mutex_lock(&srv_mu);
    n = devs[i].imports;
    pthread_mutex_unlock(&srv_mu);
    return n;
}

static void
devs_clear(void)
{
    pthread_mutex_lock(&srv_mu);
    memset(devs, 0, sizeof(devs));
    pthread_mutex_unlock(&srv_mu);
}

/* ---- the guest ----------------------------------------------------------------------------------- */

static long irqs;
int
lkl_trigger_irq(int irq)
{
    if (irq == 5)
        __atomic_add_fetch(&irqs, 1, __ATOMIC_SEQ_CST);
    return 0;
}

static int
usb(int op, struct lkl_host_usb_request *r)
{
    return lkl_usbip_host_op(NULL, op, r);
}

static int
start(void)
{
    struct lkl_host_usb_request r = { .irq = 5 };

    return usb(LKL_HOST_USB_START, &r);
}

/* The next event within `ms`; event NONE after that. */
static struct lkl_host_usb_request
next(unsigned ms)
{
    struct lkl_host_usb_request r;
    unsigned waited = 0;

    for (;;) {
        memset(&r, 0, sizeof(r));
        CHECK(usb(LKL_HOST_USB_POLL, &r) == 0);
        if (r.event != LKL_HOST_USB_EVENT_NONE || waited >= ms)
            return r;
        msleep(10);
        waited += 10;
    }
}

static void
closed(unsigned long handle)
{
    struct lkl_host_usb_request r = { .handle = handle };

    CHECK(usb(LKL_HOST_USB_CLOSED, &r) == 0);
}

static struct lkl_snap_usbip
snap(void)
{
    struct lkl_snap_usbip s;

    lkl_usbip_snapshot(&s);
    return s;
}

#define WAIT_FOR(cond, ms) do { unsigned w_; for (w_ = 0; !(cond) && w_ < (ms); w_ += 10) msleep(10); CHECK(cond); } while (0)

/* ---- the cases ----------------------------------------------------------------------------------- */

static void
test_waiting(void)
{
    /* no usbipd: one refused attempt every 2 s and nothing else */
    CHECK(start() == 0);
    msleep(2600);
    CHECK(snap().refused >= 2 && snap().refused <= 3);
    CHECK(snap().lists == 0 && snap().connected == 0 && snap().imports == 0 && snap().last_error == 61);
    CHECK(next(0).event == LKL_HOST_USB_EVENT_NONE);
}

static void
test_import_and_replay(void)
{
    struct lkl_host_usb_request a, b;
    long before;

    devs_clear();
    dev_set(0, "1-1", 2, 1);
    dev_set(1, "2-3.1", 3, 1);
    srv_start();
    WAIT_FOR(snap().imports == 2, 3000);             /* at most one WAITING interval */
    CHECK(snap().connected == 1 && snap().live == 2);
    before = __atomic_load_n(&irqs, __ATOMIC_SEQ_CST);
    CHECK(start() == 0);                             /* a glue that starts after the imports: both are reported */
    a = next(1000);
    b = next(1000);
    CHECK(a.event == LKL_HOST_USB_EVENT_ATTACH && b.event == LKL_HOST_USB_EVENT_ATTACH && a.handle != b.handle);
    CHECK(strcmp(a.busid, "1-1") == 0 && a.devid == (1u << 16 | 2) && a.speed == 2);
    CHECK(strcmp(b.busid, "2-3.1") == 0 && b.devid == (1u << 16 | 3) && b.speed == 3);
    CHECK(next(0).event == LKL_HOST_USB_EVENT_NONE);
    WAIT_FOR(__atomic_load_n(&irqs, __ATOMIC_SEQ_CST) > before, 1000);
    CHECK(start() == 0);                             /* and again: the replay is level-triggered */
    a = next(1000);
    b = next(1000);
    CHECK(a.event == LKL_HOST_USB_EVENT_ATTACH && b.event == LKL_HOST_USB_EVENT_ATTACH);
    msleep(1200);                                    /* the listed, imported devices are not imported twice */
    CHECK(dev_imports(0) == 1 && dev_imports(1) == 1 && snap().imports == 2);

    /* 2-3.1 leaves the list: DETACH; the guest releases it */
    dev_set(1, "2-3.1", 3, 0);
    a = next(1500);
    CHECK(a.event == LKL_HOST_USB_EVENT_DETACH && a.handle == b.handle && strcmp(a.busid, "2-3.1") == 0);
    CHECK(next(0).event == LKL_HOST_USB_EVENT_NONE);
    CHECK(net_close(a.handle) == 1);
    closed(a.handle);
    CHECK(snap().live == 1 && snap().gone == 1 && snap().closed == 1 && drops == 0);
}

static void
test_unreported_gone(void)
{
    long d0 = __atomic_load_n(&drops, __ATOMIC_SEQ_CST);

    /* imported and gone before the guest polled: the core closes it, the guest hears nothing */
    dev_set(2, "1-4", 1, 1);
    WAIT_FOR(dev_imports(2) == 1 && snap().live == 2, 1500);
    dev_set(2, "1-4", 1, 0);
    WAIT_FOR(__atomic_load_n(&drops, __ATOMIC_SEQ_CST) == d0 + 1, 1500);
    CHECK(next(0).event == LKL_HOST_USB_EVENT_NONE && snap().live == 1);
}

static void
test_guest_close_holds_off(void)
{
    struct lkl_host_usb_request a, b;
    struct timespec t0, t1;
    long long ms;

    CHECK(start() == 0);
    a = next(1000);
    CHECK(a.event == LKL_HOST_USB_EVENT_ATTACH && strcmp(a.busid, "1-1") == 0);
    CHECK(net_close(a.handle) == 1);                 /* vhci gave the port up by itself (a bad connection, a sysfs detach) */
    closed(a.handle);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    closed(a.handle);                                /* a stale handle is ignored */
    b = next(5000);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    ms = (t1.tv_sec - t0.tv_sec) * 1000LL + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    CHECK(b.event == LKL_HOST_USB_EVENT_ATTACH && strcmp(b.busid, "1-1") == 0 && b.handle != a.handle);
    CHECK(ms >= 1900 && ms < 3500);                  /* still listed: imported again, not at once */
}

static void
test_refused_import(void)
{
    long n;

    dev_set(3, "1-5", 2, 1);
    pthread_mutex_lock(&srv_mu);
    devs[3].refuse = 1;
    pthread_mutex_unlock(&srv_mu);
    msleep(3200);
    n = dev_imports(3);
    CHECK(n >= 1 && n <= 2);                         /* held off, not every round */
    CHECK(snap().import_failed == (lkl_u64)n);
    pthread_mutex_lock(&srv_mu);
    devs[3].refuse = 0;
    devs[3].present = 0;
    pthread_mutex_unlock(&srv_mu);
    /* the net layer refusing the socket is a failed import too, with nothing left open */
    msleep(600);
    __atomic_store_n(&adopt_refuse, 1, __ATOMIC_SEQ_CST);
    dev_set(4, "1-6", 2, 1);
    WAIT_FOR(snap().import_failed == (lkl_u64)n + 1, 1500);
    __atomic_store_n(&adopt_refuse, 0, __ATOMIC_SEQ_CST);
    dev_set(4, "1-6", 2, 0);
}

static void
test_usbipd_dies_and_returns(void)
{
    struct lkl_host_usb_request a;
    lkl_u64 refused;

    CHECK(next(0).event == LKL_HOST_USB_EVENT_NONE);
    CHECK(snap().live == 1);
    refused = snap().refused;
    srv_kill();
    a = next(1500);
    CHECK(a.event == LKL_HOST_USB_EVENT_DETACH && strcmp(a.busid, "1-1") == 0);
    CHECK(snap().connected == 0 && snap().live == 0);
    CHECK(net_close(a.handle) == 1);
    closed(a.handle);
    WAIT_FOR(snap().refused > refused, 3000);
    CHECK(net_open_count() == 0);
    srv_start();
    a = next(3000);
    CHECK(a.event == LKL_HOST_USB_EVENT_ATTACH && strcmp(a.busid, "1-1") == 0);

    /* a usbipd that stalls through one list keeps its imports */
    refused = snap().list_failed;
    pthread_mutex_lock(&srv_mu);
    srv_mute = 1;
    pthread_mutex_unlock(&srv_mu);
    WAIT_FOR(snap().list_failed == refused + 1, 7000);
    pthread_mutex_lock(&srv_mu);
    srv_mute = 0;
    pthread_mutex_unlock(&srv_mu);
    CHECK(next(1500).event == LKL_HOST_USB_EVENT_NONE && snap().live == 1 && snap().connected == 1);

    /* one that never answers counts as gone after several failed lists */
    pthread_mutex_lock(&srv_mu);
    srv_mute = 1;
    pthread_mutex_unlock(&srv_mu);
    a = next(20000);
    CHECK(a.event == LKL_HOST_USB_EVENT_DETACH);
    CHECK(net_close(a.handle) == 1);
    closed(a.handle);
    pthread_mutex_lock(&srv_mu);
    srv_mute = 0;
    pthread_mutex_unlock(&srv_mu);
    a = next(4000);
    CHECK(a.event == LKL_HOST_USB_EVENT_ATTACH);
    CHECK(net_close(a.handle) == 1);
    dev_set(0, "1-1", 2, 0);
    closed(a.handle);
    msleep(700);
}

static long
srv_accepted(void)
{
    long n;

    pthread_mutex_lock(&srv_mu);
    n = srv_accepts;
    pthread_mutex_unlock(&srv_mu);
    return n;
}

/* The list is asked for on one kept connection; a usbipd that closes it after each list is served on new ones without a failure. */
static void
test_kept_list_connection(void)
{
    long accepted;
    lkl_u64 lists, failed;

    dev_set(0, "1-1", 2, 1);
    CHECK(next(3000).event == LKL_HOST_USB_EVENT_ATTACH);
    accepted = srv_accepted();
    lists = snap().lists;
    msleep(1800);
    CHECK(snap().lists >= lists + 3 && srv_accepted() == accepted);

    failed = snap().list_failed;
    pthread_mutex_lock(&srv_mu);
    srv_one_list = 1;
    pthread_mutex_unlock(&srv_mu);
    lists = snap().lists;
    msleep(1800);
    CHECK(snap().lists >= lists + 3 && snap().list_failed == failed && srv_accepted() >= accepted + 2);
    CHECK(next(0).event == LKL_HOST_USB_EVENT_NONE && snap().live == 1);

    /* a connection closed without an answer (a usbipd with no room) is a failed list, not a usbipd that is gone */
    pthread_mutex_lock(&srv_mu);
    srv_slam = 2;
    pthread_mutex_unlock(&srv_mu);
    WAIT_FOR(snap().list_failed >= failed + 1, 2000);
    CHECK(next(1800).event == LKL_HOST_USB_EVENT_NONE && snap().live == 1 && snap().connected == 1);
    pthread_mutex_lock(&srv_mu);
    srv_one_list = 0;
    pthread_mutex_unlock(&srv_mu);
}

/* A usbipd that no longer accepts: the connect has a deadline of its own, so the thread keeps counting failures and still stops. */
static void
test_connect_deadline(void)
{
    struct sockaddr_in a = { .sin_family = AF_INET };
    int one = 1, listener, waiting[4];
    lkl_u64 failed;
    struct lkl_host_usb_request r;
    unsigned i;

    CHECK(snap().live == 1);
    srv_kill();
    msleep(100);                                     /* the server thread's poll still holds the old listener */
    listener = socket(AF_INET, SOCK_STREAM, 0);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)g_port);
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    CHECK(bind(listener, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(listener, 0) == 0);
    for (i = 0; i < 4; i++) {                        /* fill the queue: further connects get no answer */
        waiting[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        (void)connect(waiting[i], (struct sockaddr *)&a, sizeof(a));
    }
    msleep(200);
    failed = snap().list_failed;
    WAIT_FOR(snap().list_failed > failed, 8000);
    r = next(12000);                                 /* several in a row: the imports are given up */
    CHECK(r.event == LKL_HOST_USB_EVENT_DETACH);
    if (r.event == LKL_HOST_USB_EVENT_DETACH) {
        CHECK(net_close(r.handle) == 1);
        closed(r.handle);
    }
    for (i = 0; i < 4; i++)
        close(waiting[i]);
    close(listener);
    srv_start();
    r = next(6000);
    CHECK(r.event == LKL_HOST_USB_EVENT_ATTACH);
    dev_set(0, "1-1", 2, 0);
    r = next(2000);
    CHECK(r.event == LKL_HOST_USB_EVENT_DETACH);
    if (r.event == LKL_HOST_USB_EVENT_DETACH) {
        CHECK(net_close(r.handle) == 1);
        closed(r.handle);
    }
}

static void
test_class_limit(void)
{
    struct lkl_host_usb_request r;
    unsigned long handles[DEVS];
    unsigned i, n = 0, super = 0;
    char id[32];

    devs_clear();
    for (i = 0; i < 9; i++) {
        snprintf(id, sizeof(id), "3-%u", i + 1);
        dev_set((int)i, id, 3, 1);
    }
    dev_set(9, "4-1", 5, 1);
    for (;;) {
        r = next(2500);
        if (r.event == LKL_HOST_USB_EVENT_NONE)
            break;
        CHECK(r.event == LKL_HOST_USB_EVENT_ATTACH);
        super += r.speed == 5;
        handles[n++] = r.handle;
    }
    CHECK(n == 9 && super == 1 && net_open_count() == 9);      /* 8 on the USB2 root hub, 1 on the USB3 one */
    {
        long refused = 0;

        msleep(1200);
        for (i = 0; i < 9; i++)
            refused += dev_imports((int)i) == 0;
        CHECK(refused == 1);                                   /* the ninth stays with usbipd: never claimed to be dropped */
    }
    devs_clear();
    for (i = 0; i < n; i++) {
        r = next(1500);
        CHECK(r.event == LKL_HOST_USB_EVENT_DETACH);
        CHECK(net_close(r.handle) == 1);
        closed(r.handle);
    }
    CHECK(snap().live == 0 && net_open_count() == 0);
    (void)handles;
}

static int
fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    int n = 0;

    while (readdir(d) != NULL)
        n++;
    closedir(d);
    return n;
}

int
main(void)
{
    struct lkl_host_cfg cfg = { 0, 0, 0, 0 };
    struct lkl_host_usb_request r = { 0 };
    int fds0;

    signal(SIGPIPE, SIG_IGN);
    setup_mock();
    ki.kern_socket = (void *)m_socket; ki.kern_close = (void *)m_close; ki.kern_connectat = (void *)m_connectat;
    ki.kern_sendit = (void *)m_sendit; ki.soreceive = (void *)m_soreceive; ki.fget = (void *)m_fget; ki.fdrop = (void *)m_fdrop;
    ki.kern_setsockopt = (void *)m_setsockopt; ki.kern_ioctl = (void *)m_ioctl;
    ki.kern_getsockopt = (void *)m_getsockopt; ki.kern_getpeername = (void *)m_getpeername; ki.free_soname = free;
    kabi.thread_td_retval = offsetof(struct mock_td, retval);
    kabi.file_f_data = 0;
    kabi.uio_uio_iov = offsetof(struct muio, iov); kabi.uio_uio_iovcnt = offsetof(struct muio, iovcnt);
    kabi.uio_uio_resid = offsetof(struct muio, resid); kabi.uio_uio_segflg = offsetof(struct muio, segflg);
    kabi.uio_uio_rw = offsetof(struct muio, rw); kabi.uio_uio_td = offsetof(struct muio, td);
    lkl_core_imports = ki;
    lkl_core_kabi = kabi;
    for (int i = 0; i < CONNS; i++)
        sconns[i].fd = -1;
    pthread_create(&srv_thread, NULL, server, NULL);
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    /* a free port with nobody listening, for the WAITING case */
    srv_start();
    srv_kill();
    fds0 = fd_count();

    CHECK(usb(LKL_HOST_USB_POLL, &r) == -19);        /* before init */
    CHECK(lkl_usbip_init() == 0);
    CHECK(lkl_core_host_ops.host_usb == lkl_usbip_host_op);
    test_waiting();
    test_import_and_replay();
    test_unreported_gone();
    test_guest_close_holds_off();
    test_refused_import();
    test_usbipd_dies_and_returns();
    test_class_limit();
    test_kept_list_connection();
    test_connect_deadline();

    /* HALT with one import the guest holds and one it never saw */
    dev_set(0, "1-1", 2, 1);
    CHECK(next(3000).event == LKL_HOST_USB_EVENT_ATTACH);
    dev_set(1, "1-2", 2, 1);
    WAIT_FOR(net_open_count() == 2, 1500);
    {
        long d0 = drops;

        CHECK(lkl_usbip_fini() == 0);
        CHECK(drops == d0 + 1 && net_open_count() == 1);     /* the guest's one is the net layer's to close */
    }
    CHECK(usb(LKL_HOST_USB_POLL, &r) == -19 && snap().live == 0);
    CHECK(net_close(1) == 0);
    {
        int i;

        for (i = 0; i < ADOPTED_MAX; i++)
            if (adopted[i].handle != 0)
                CHECK(net_close(adopted[i].handle) == 1);    /* the net layer's teardown */
    }
    CHECK(files_live == 0 && fds_open == 0);
    CHECK(lkl_fd_acct[LKL_FA_SOCK][0] > 0 && lkl_fd_acct[LKL_FA_SOCK][0] == lkl_fd_acct[LKL_FA_SOCK][1]);
    srv_kill();
    msleep(100);
    CHECK(fd_count() == fds0);

    /* again (a second BOOT), ended by DEAD (HALT flags DEAD before the teardown) */
    srv_start();
    CHECK(lkl_usbip_init() == 0);
    CHECK(start() == 0);
    CHECK(next(3000).event == LKL_HOST_USB_EVENT_ATTACH);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    msleep(100);
    CHECK(lkl_usbip_fini() == 0);
    lkl_host_dead_clear();
    {
        int i;

        for (i = 0; i < ADOPTED_MAX; i++)
            if (adopted[i].handle != 0)
                net_close(adopted[i].handle);
    }
    srv_kill();
    CHECK(files_live == 0 && fds_open == 0);

    __atomic_store_n(&srv_stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(srv_thread, NULL);
    CHECK(lkl_host_fini() == 0);
    CHECK(MOCK_LIVE() == 0);
    printf("{\"test\":\"core_usbip_host\",\"checks\":%d,\"failures\":%d}\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
