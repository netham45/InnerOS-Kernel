/*
 * dev_usbip.c - the lkl-usb thread (dev_usbip.h).
 *
 * Every round asks usbipd for its device list on one kept connection (OP_REQ_DEVLIST), imports what is new (OP_REQ_IMPORT, a connection each) and
 * reports it to the guest; a device that left the list is reported gone.  While usbipd does not
 * answer, every import is gone and one connection attempt is made every WAITING_MS.  Which devices are listed is usbipd's business; nothing here
 * filters.
 *
 * An imported connection is a socket of this thread's process.  Its data calls run on the guest's threads, from the socket itself and without blocking;
 * a call that finds nothing to do asks for the direction's upcall, which interrupts the guest.  Until the guest has received the ATTACH event the
 * connection is this thread's to close; from then on it is the guest's until CLOSED, which this thread carries out, as it does whatever is left when it
 * ends.  The guest polls events from the table, so a glue that starts late, or a device that left before anyone asked, need no replay queue.
 *
 * A core that would not stop can still run beside a newer one, and asks for the devices as well.  Each request carries `term`, the PS5's uptime when this
 * core's thread started: usbipd gives the devices to the core with the highest one, whoever held them.
 *
 * Nothing here prints: failures are counters (LKL_SNAP_USBIP).
 */
#include <stddef.h>
#include "lkl_target.h"
#include "dev_usbip.h"

#if LKL_TARGET_USBIP
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#include "lkl_host.h"
#include "lkl_mw.h"
#include "fd_acct.h"

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));
int lkl_trigger_irq(int irq);                    /* LKL kernel: takes the lease itself */

#define KI (&lkl_core_imports)
#define KB (&lkl_core_kabi)
#define OPS (&lkl_core_host_ops)

#define USBIPD_PORT 3240u
#define USBIP_VERSION 0x0111u
#define OP_REQ_IMPORT 0x8003u
#define OP_REP_IMPORT 0x0003u
#define OP_REQ_DEVLIST 0x8005u
#define OP_REP_DEVLIST 0x0005u
#define DEVICE_BYTES 312u                        /* the device record of the two replies */
#define IMPORT_MAX 16u                           /* the root-hub ports of one vhci controller: 8 per speed class */
#define CLASS_MAX 8u
#define SLOTS ((unsigned)LKL_HOST_USB_CONNECTIONS) /* live imports and the ones the guest has not released yet */
#define LISTED_MAX 32u
#define HOLDOFF_MAX 16u
#define HOLDOFF_NS 2000000000ull                 /* a refused import, or one the guest dropped, is not retried at once */
#define IO_TIMEOUT_S 1                           /* one socket wait: how soon a stop or DEAD is noticed */
#define IO_IDLE_SLICES 5                         /* silent waits before an exchange fails: usbipd stalls while it claims devices */
#define CONNECT_MS 3000u                         /* loopback: past this usbipd is not accepting.  The console's own limit is TCP's 75 s */
#define CONNECT_STEP_MS 5u
#define LIST_FAILURES 3                          /* lists failed in a row before the imports are given up for a usbipd that still listens */
#define CONNECTED_MS 500u                        /* the device list is asked for this often */
#define WAITING_MS 2000u                         /* one connection attempt this often while usbipd does not answer */

#define FB_AF_INET 2
#define FB_SOCK_STREAM 1
#define FB_IPPROTO_TCP 6
#define FB_TCP_NODELAY 1
#define FB_SOL_SOCKET 0xffff
#define FB_SO_SNDTIMEO 0x1005
#define FB_SO_RCVTIMEO 0x1006
#define FB_AT_FDCWD (-100)
#define FB_MSG_WAITALL 0x40
#define FB_MSG_NOSIGNAL 0x20000
#define FB_ECONNREFUSED 61
#define FB_ECONNRESET 54
#define FB_EWOULDBLOCK 35
#define FB_MSG_DONTWAIT 0x80
#define LX_EAGAIN 11
#define LX_ENODEV 19
#define LX_EINVAL 22
#define LX_ECONNRESET 104
#define LX_ENOBUFS 105
#define FB_EPROTO 92
#define FB_EPIPE 32
#define FB_EINPROGRESS 36
#define FB_ETIMEDOUT 60
#define FB_SO_ERROR 0x1007
#define FB_FIONBIO 0x8004667eUL                  /* _IOW('f', 126, int) */
#define UIOSEG_SYS 1
#define UIO_RD 0
#define UIO_WR 1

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

enum { IMP_FREE, IMP_LIVE, IMP_GONE, IMP_CLOSING };

struct link { int fd; void *fp, *so; };

struct import {
    lkl_u32 state;
    lkl_u32 reported;                            /* the guest has the ATTACH event: the socket is the guest's */
    lkl_u32 detach_sent;
    lkl_u32 devid, speed;
    unsigned long handle;
    lkl_u32 want[2];                             /* the guest waits for data, for room */
    struct link link;
    char busid[32];
};

struct holdoff { char busid[32]; lkl_u64 until; };

static struct {
    struct import imp[SLOTS];                    /* `lock`: the thread and the guest's host_usb calls */
    struct holdoff hold[HOLDOFF_MAX];            /* `lock` */
    struct link list;                            /* the thread only: the device-list connection, while `listing` */
    int listing;
    struct { char busid[32]; lkl_u32 speed; } listed[LISTED_MAX]; /* the thread only */
    unsigned failures;                           /* the thread only: lists failed in a row */
    unsigned char record[DEVICE_BYTES + 4 * 255];
    void *lock;
    lkl_thread_t tid;
    int src;                                     /* the lkl-irq source that raises the guest's interrupt */
    int irq;                                     /* the guest's interrupt (atomic), 0 until START */
    lkl_u32 up, stop, kick, inflight;
    lkl_u32 events, traffic;                     /* what the guest's interrupt is for: LKL_HOST_USB_READY */
    unsigned long handles;
    lkl_u32 term;                                /* in the request's status field, which is unused there */
    struct lkl_snap_usbip st;
} U;

#define COUNT(f) __atomic_add_fetch(&U.st.f, 1, __ATOMIC_RELAXED)
#define UNCOUNT(f) __atomic_sub_fetch(&U.st.f, 1, __ATOMIC_RELAXED)

static void
zero(void *d, unsigned long n)
{
    unsigned char *p = d;

    while (n--)
        *p++ = 0;
}

static void
copy(void *d, const void *s, unsigned long n)
{
    unsigned char *dd = d;
    const unsigned char *ss = s;

    while (n--)
        *dd++ = *ss++;
}

static int
same_busid(const char *a, const char *b)
{
    unsigned i;

    for (i = 0; i < 32; i++) {
        if (a[i] != b[i])
            return 0;
        if (a[i] == 0)
            break;
    }
    return 1;
}

static lkl_u32
be32(const unsigned char *p)
{
    return (lkl_u32)p[0] << 24 | (lkl_u32)p[1] << 16 | (lkl_u32)p[2] << 8 | p[3];
}

static void *
cur_td(void)
{
    return lkl_host_curthread();
}

static void
raise_guest(void)
{
    __atomic_store_n(&U.events, 1, __ATOMIC_SEQ_CST);
    lkl_host_irq_raise(U.src);
}

/* A socket upcall: its buffer's lock is held.  One interrupt for each time the guest found nothing to do. */
static int
usb_upcall(void *so, void *arg, int waitflag)
{
    struct import *m = (struct import *)((unsigned long)arg & ~1ul);

    (void)so;
    (void)waitflag;
    if (__atomic_exchange_n(&m->want[(unsigned long)arg & 1], 0, __ATOMIC_SEQ_CST)) {
        __atomic_fetch_or(&U.traffic, 1u << (m - U.imp), __ATOMIC_SEQ_CST);
        lkl_host_irq_raise(U.src);
    }
    return 0;
}

static void
usb_irq(void *unused)                            /* lkl-irq kthread */
{
    int irq = __atomic_load_n(&U.irq, __ATOMIC_ACQUIRE);

    (void)unused;
    if (irq > 0)
        (void)lkl_trigger_irq(irq);
}

/* ---- the socket to usbipd ------------------------------------------------------------------------- */

static void
fd_close(int fd)
{
    (void)KI->kern_close(cur_td(), fd);
    lkl_fd_acct_close(LKL_FA_SOCK);
}

static int
send_all(int fd, const void *data, unsigned long length)
{
    unsigned long done = 0;

    while (done < length) {
        void *td = cur_td();
        struct fb_iovec iov = { (void *)((const char *)data + done), length - done };
        struct fb_msghdr mh = { 0 };
        long sent;
        int e;

        mh.iov = &iov;
        mh.iovlen = 1;
        e = KI->kern_sendit(td, fd, &mh, FB_MSG_NOSIGNAL, NULL, UIOSEG_SYS);
        if (e != 0)
            return e;
        sent = *(volatile long *)((char *)td + KB->thread_td_retval);
        if (sent <= 0)
            return FB_EPROTO;
        done += (unsigned long)sent;
    }
    return 0;
}

/* `length` bytes, or an error: a peer that closed early, or nothing for IO_IDLE_SLICES waits of IO_TIMEOUT_S (at once when stopping). */
static int
recv_all(void *so, void *data, unsigned long length)
{
    unsigned long done = 0;
    unsigned idle = 0;

    while (done < length) {
        lkl_u8 uiob[160] __attribute__((aligned(8)));
        struct fb_iovec iov = { (char *)data + done, length - done };
        int flags = FB_MSG_WAITALL, e;
        long got;

        zero(uiob, sizeof(uiob));
        *(void **)(uiob + KB->uio_uio_iov) = &iov;
        *(int *)(uiob + KB->uio_uio_iovcnt) = 1;
        *(long *)(uiob + KB->uio_uio_resid) = (long)(length - done);
        *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
        *(int *)(uiob + KB->uio_uio_rw) = UIO_RD;
        *(void **)(uiob + KB->uio_uio_td) = cur_td();
        e = KI->soreceive(so, NULL, uiob, NULL, NULL, &flags);
        got = (long)(length - done) - *(long *)(uiob + KB->uio_uio_resid);
        if (e == FB_EWOULDBLOCK && got == 0 && ++idle < IO_IDLE_SLICES && !__atomic_load_n(&U.stop, __ATOMIC_ACQUIRE) && !lkl_host_is_dead())
            continue;
        if (e != 0)
            return e;
        if (got <= 0)
            return FB_EPROTO;
        idle = 0;
        done += (unsigned long)got;
    }
    return 0;
}

static void
link_close(struct link *l)
{
    if (l->fp != NULL)
        KI->fdrop(l->fp, cur_td());
    fd_close(l->fd);
}

/* The thread's own process holds the descriptor.  No call of the guest is inside. */
static void
import_close(struct import *m)
{
    KI->soupcall_clear(m->link.so, KB->k_SO_RCV);
    KI->soupcall_clear(m->link.so, KB->k_SO_SND);
    link_close(&m->link);
}

/* kern_connectat sleeps with no limit of its own: connect without blocking and wait here. */
static int
connect_deadline(int fd, void *sa)
{
    void *td = cur_td();
    lkl_u32 word = 0, waited;
    int on = 1, off = 0, e;

    e = KI->kern_ioctl(td, fd, FB_FIONBIO, &on);
    if (e == 0)
        e = KI->kern_connectat(td, FB_AT_FDCWD, fd, sa);
    if (e == FB_EINPROGRESS) {
        for (waited = 0;; waited += CONNECT_STEP_MS) {
            void *peer = NULL;
            unsigned length = sizeof(e), peer_length = 128;

            e = 0;
            if (KI->kern_getsockopt(td, fd, FB_SOL_SOCKET, FB_SO_ERROR, &e, UIOSEG_SYS, &length) != 0)
                return FB_ECONNRESET;
            if (e != 0)
                return e;
            if (KI->kern_getpeername(td, fd, &peer, &peer_length) == 0) {
                KI->free_soname(peer);
                break;
            }
            if (waited >= CONNECT_MS || __atomic_load_n(&U.stop, __ATOMIC_ACQUIRE) || lkl_host_is_dead())
                return FB_ETIMEDOUT;
            (void)lkl_host_wait_ms(&word, 0, CONNECT_STEP_MS);
        }
    }
    return e != 0 ? e : KI->kern_ioctl(td, fd, FB_FIONBIO, &off);
}

/* A connected socket to usbipd.  0, or a FreeBSD errno with nothing left open. */
static int
link_connect(struct link *l)
{
    void *td = cur_td();
    lkl_u8 sa[16] = { 16, FB_AF_INET, USBIPD_PORT >> 8, USBIPD_PORT & 0xff, 127, 0, 0, 1 };
    long timeout[2] = { IO_TIMEOUT_S, 0 };       /* struct timeval */
    int one = 1, e;

    l->fp = l->so = NULL;
    e = KI->kern_socket(td, FB_AF_INET, FB_SOCK_STREAM, 0);
    if (e != 0)
        return e;
    l->fd = (int)*(volatile long *)((char *)td + KB->thread_td_retval);
    lkl_fd_acct_open(LKL_FA_SOCK);
    (void)KI->kern_setsockopt(td, l->fd, FB_IPPROTO_TCP, FB_TCP_NODELAY, &one, UIOSEG_SYS, sizeof(one));
    e = KI->kern_setsockopt(td, l->fd, FB_SOL_SOCKET, FB_SO_RCVTIMEO, timeout, UIOSEG_SYS, sizeof(timeout));
    if (e == 0)
        e = KI->kern_setsockopt(td, l->fd, FB_SOL_SOCKET, FB_SO_SNDTIMEO, timeout, UIOSEG_SYS, sizeof(timeout));
    if (e == 0)
        e = connect_deadline(l->fd, sa);
    if (e == 0)
        e = KI->fget(td, l->fd, NULL, &l->fp);
    if (e != 0) {
        link_close(l);
        return e;
    }
    l->so = *(void **)((char *)l->fp + KB->file_f_data);
    return 0;
}

/* Send the operation request (with `body`) and read the reply header.  0, or a FreeBSD errno. */
static int
link_ask(struct link *l, unsigned code, unsigned answer, const void *body, unsigned long length)
{
    lkl_u8 op[8] = { USBIP_VERSION >> 8, USBIP_VERSION & 0xff, (lkl_u8)(code >> 8), (lkl_u8)code,
                    (lkl_u8)(U.term >> 24), (lkl_u8)(U.term >> 16), (lkl_u8)(U.term >> 8), (lkl_u8)U.term };
    int e = send_all(l->fd, op, sizeof(op));

    if (e == 0 && length != 0)
        e = send_all(l->fd, body, length);
    if (e == 0)
        e = recv_all(l->so, op, sizeof(op));
    if (e == 0 && ((unsigned)(op[2] << 8 | op[3]) != answer || be32(op + 4) != 0))
        e = FB_EPROTO;
    return e;
}

#define LIST_GONE (-1)                           /* usbipd is not there, or has failed LIST_FAILURES times in a row */
#define LIST_FAILED (-2)                         /* this list failed; the imports stay */

/* Nobody listens: gone at once.  Anything else - a timeout, a connection closed without an answer - may be a busy or full usbipd. */
static int
list_failure(int e)
{
    __atomic_store_n(&U.st.last_error, (lkl_u32)e, __ATOMIC_RELAXED);
    if (e == FB_ECONNREFUSED) {
        COUNT(refused);
        return LIST_GONE;
    }
    COUNT(list_failed);
    return ++U.failures >= LIST_FAILURES ? LIST_GONE : LIST_FAILED;
}

/* One list on the kept connection: the exported devices into U.listed, their number into *n.  0 or a FreeBSD errno. */
static int
read_list(int *n)
{
    lkl_u8 word[4];
    lkl_u32 count, i;
    int e;

    *n = 0;
    e = link_ask(&U.list, OP_REQ_DEVLIST, OP_REP_DEVLIST, NULL, 0);
    if (e == 0)
        e = recv_all(U.list.so, word, sizeof(word));
    count = e == 0 ? be32(word) : 0;
    for (i = 0; e == 0 && i < count; i++) {      /* every record is read: the connection is used again */
        unsigned interfaces;

        e = recv_all(U.list.so, U.record, DEVICE_BYTES);
        if (e != 0)
            break;
        interfaces = U.record[DEVICE_BYTES - 1];
        if (interfaces != 0)
            e = recv_all(U.list.so, U.record + DEVICE_BYTES, 4ul * interfaces);
        if (*n < (int)LISTED_MAX) {
            U.record[256 + 31] = 0;
            copy(U.listed[*n].busid, U.record + 256, 32);
            U.listed[*n].speed = be32(U.record + 296);
            ++*n;
        }
    }
    return e;
}

static void
list_close(void)
{
    if (U.listing)
        link_close(&U.list);
    U.listing = 0;
}

/* The exported devices into U.listed; their number, or LIST_GONE / LIST_FAILED. */
static int
list_devices(void)
{
    for (;;) {
        int kept = U.listing, n = 0, e = 0;

        if (!kept) {
            e = link_connect(&U.list);
            U.listing = e == 0;
        }
        if (e == 0)
            e = read_list(&n);
        if (e == 0) {
            U.failures = 0;
            COUNT(lists);
            return n;
        }
        list_close();
        /* usbipd may have closed the kept connection since the last list (it restarted, or dropped an idle one): ask again on a new one before
         * counting a failure. */
        if (!kept || (e != FB_EPROTO && e != FB_ECONNRESET && e != FB_EPIPE))
            return list_failure(e);
    }
}

/* ---- the table ------------------------------------------------------------------------------------ */

static void
hold_off(const char *busid)                      /* lock held */
{
    lkl_u64 now = OPS->time();
    struct holdoff *h = &U.hold[0];
    unsigned i;

    for (i = 0; i < HOLDOFF_MAX; i++) {
        if (same_busid(U.hold[i].busid, busid)) {
            h = &U.hold[i];
            break;
        }
        if (U.hold[i].until < h->until)
            h = &U.hold[i];
    }
    copy(h->busid, busid, 32);
    h->until = now + HOLDOFF_NS;
}

static int
held_off(const char *busid)                      /* lock held */
{
    lkl_u64 now = OPS->time();
    unsigned i;

    for (i = 0; i < HOLDOFF_MAX; i++)
        if (U.hold[i].until > now && same_busid(U.hold[i].busid, busid))
            return 1;
    return 0;
}

static unsigned
speed_class(lkl_u32 speed)
{
    return speed >= 5;                           /* USB_SPEED_SUPER and up sit on vhci's USB3 root hub */
}

static int
class_full(lkl_u32 speed)                        /* lock held */
{
    unsigned i, n = 0;

    for (i = 0; i < SLOTS; i++)
        n += U.imp[i].state == IMP_LIVE && speed_class(U.imp[i].speed) == speed_class(speed);
    return n >= CLASS_MAX;
}

/* The listed device should be imported now: not live, not held off, a port of its speed and a free entry.  One whose root hub is full is left with
 * usbipd until a port frees: importing it would only claim it and give it back. */
static struct import *
wanted(const char *busid, lkl_u32 speed)
{
    struct import *slot = NULL;
    unsigned i, live = 0;
    int have = 0;

    lkl_host_hlock_lock(U.lock);
    for (i = 0; i < SLOTS; i++) {
        if (U.imp[i].state == IMP_FREE) {
            if (slot == NULL)
                slot = &U.imp[i];
        } else if (U.imp[i].state == IMP_LIVE) {
            live++;
            have |= same_busid(U.imp[i].busid, busid);
        }
    }
    if (have || live >= IMPORT_MAX || class_full(speed) || held_off(busid))
        slot = NULL;
    lkl_host_hlock_unlock(U.lock);
    return slot;                                 /* only this thread fills free entries */
}

static void
import_device(struct import *slot, const char *busid)
{
    lkl_u8 request[32] = { 0 };
    struct link l;
    lkl_u32 busnum = 0, devnum = 0, speed = 0;
    int e, one = 1, full = 0;

    copy(request, busid, 31);
    e = link_connect(&l);
    if (e == 0) {
        e = link_ask(&l, OP_REQ_IMPORT, OP_REP_IMPORT, request, sizeof(request));
        if (e == 0)
            e = recv_all(l.so, U.record, DEVICE_BYTES);
        busnum = be32(U.record + 288);
        devnum = be32(U.record + 292);
        speed = be32(U.record + 296);
        if (e == 0 && (speed < 1 || speed > 6))
            e = FB_EPROTO;
        if (e == 0) {
            lkl_host_hlock_lock(U.lock);
            full = class_full(speed);
            lkl_host_hlock_unlock(U.lock);
        }
        if (e == 0 && !full)
            e = KI->kern_ioctl(cur_td(), l.fd, FB_FIONBIO, &one);
        if (e != 0 || full)
            link_close(&l);
    }
    if (e == 0 && !full) {
        slot->link = l;
        slot->want[0] = slot->want[1] = 0;
        KI->soupcall_set(l.so, KB->k_SO_RCV, usb_upcall, slot);
        KI->soupcall_set(l.so, KB->k_SO_SND, usb_upcall, (char *)slot + 1);
    }
    lkl_host_hlock_lock(U.lock);
    if (e != 0 || full) {                        /* full: the list gave another speed than the import */
        hold_off(busid);
    } else {
        slot->state = IMP_LIVE;
        COUNT(live);
        slot->reported = slot->detach_sent = 0;
        slot->devid = busnum << 16 | (devnum & 0xffff);
        slot->speed = speed;
        slot->handle = ++U.handles * SLOTS + (unsigned long)(slot - U.imp);
        copy(slot->busid, request, 32);
    }
    lkl_host_hlock_unlock(U.lock);
    if (e != 0) {
        COUNT(import_failed);
        __atomic_store_n(&U.st.last_error, (lkl_u32)e, __ATOMIC_RELAXED);
    } else if (!full) {
        COUNT(imports);
        raise_guest();
    }
}

/* Entries whose device is no longer listed (count < 0: usbipd is gone) become GONE; the ones the guest never saw, or has released, are closed. */
static void
retire(int count)
{
    unsigned i;
    int j, notify = 0;

    for (i = 0; i < SLOTS; i++) {
        struct import *m = &U.imp[i];
        int close;

        lkl_host_hlock_lock(U.lock);
        if (m->state == IMP_LIVE) {
            for (j = 0; j < count && !same_busid(U.listed[j].busid, m->busid); j++)
                ;
            if (j >= count) {
                m->state = IMP_GONE;
                UNCOUNT(live);
                COUNT(gone);
                notify |= m->reported;
            }
        }
        if (m->state == IMP_GONE && !m->reported)
            m->state = IMP_CLOSING;              /* the guest's POLL skips it */
        close = m->state == IMP_CLOSING;         /* or the guest has released it */
        lkl_host_hlock_unlock(U.lock);
        if (close) {
            import_close(m);
            lkl_host_hlock_lock(U.lock);
            m->state = IMP_FREE;
            lkl_host_hlock_unlock(U.lock);
        }
    }
    if (notify)
        raise_guest();
}

static void
usb_main(void *unused)
{
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("usbip.worker"));

    (void)unused;
    int j;

    for (;;) {
        lkl_u32 seen = __atomic_load_n(&U.kick, __ATOMIC_SEQ_CST);
        int count;

        if (__atomic_load_n(&U.stop, __ATOMIC_ACQUIRE) || lkl_host_is_dead())
            break;
        count = list_devices();
        if (count != LIST_FAILED) {
            __atomic_store_n(&U.st.connected, count >= 0, __ATOMIC_RELAXED);
            retire(count);
        }
        for (j = 0; j < count && !__atomic_load_n(&U.stop, __ATOMIC_ACQUIRE) && !lkl_host_is_dead(); j++) {
            struct import *slot = wanted(U.listed[j].busid, U.listed[j].speed);

            if (slot != NULL)
                import_device(slot, U.listed[j].busid);
        }
        (void)lkl_mw_wait_ms_teardown(&mw, &U.kick, seen, count == LIST_GONE ? WAITING_MS : CONNECTED_MS);
    }
    list_close();
    __atomic_store_n(&U.up, 0, __ATOMIC_SEQ_CST);
    while ((j = (int)__atomic_load_n(&U.inflight, __ATOMIC_SEQ_CST)) != 0)      /* none of these blocks */
        (void)lkl_host_wait_ms_teardown(&U.inflight, (lkl_u32)j, 1);
    for (j = 0; j < (int)SLOTS; j++)
        if (U.imp[j].state != IMP_FREE) {
            import_close(&U.imp[j]);
            U.imp[j].state = IMP_FREE;
        }
    __atomic_store_n(&U.st.live, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&U.st.connected, 0, __ATOMIC_RELAXED);
}

/* ---- the guest's door ----------------------------------------------------------------------------- */

static int
next_event(struct lkl_host_usb_request *r)
{
    unsigned i;

    lkl_host_hlock_lock(U.lock);
    r->event = LKL_HOST_USB_EVENT_NONE;
    for (i = 0; i < SLOTS; i++) {                                           /* detaches first: they free ports */
        struct import *m = &U.imp[i];

        if (m->state != IMP_GONE || !m->reported || m->detach_sent)
            continue;
        m->detach_sent = 1;
        r->event = LKL_HOST_USB_EVENT_DETACH;
        r->handle = m->handle;
        copy(r->busid, m->busid, sizeof(r->busid));
        COUNT(detaches);
        break;
    }
    for (i = 0; r->event == LKL_HOST_USB_EVENT_NONE && i < SLOTS; i++) {
        struct import *m = &U.imp[i];

        if (m->state != IMP_LIVE || m->reported)
            continue;
        m->reported = 1;
        r->event = LKL_HOST_USB_EVENT_ATTACH;
        r->handle = m->handle;
        r->devid = m->devid;
        r->speed = m->speed;
        copy(r->busid, m->busid, sizeof(r->busid));
        COUNT(attaches);
    }
    lkl_host_hlock_unlock(U.lock);
    return 0;
}

static int
released(unsigned long handle)
{
    unsigned i;
    int found = 0;

    lkl_host_hlock_lock(U.lock);
    for (i = 0; i < SLOTS && !found; i++) {
        struct import *m = &U.imp[i];

        if ((m->state == IMP_LIVE || m->state == IMP_GONE) && m->reported && m->handle == handle) {
            if (m->state == IMP_LIVE) {          /* the guest let go of a device that is still exported: a bad connection, or a manual detach */
                hold_off(m->busid);
                UNCOUNT(live);
            }
            m->state = IMP_CLOSING;
            found = 1;
        }
    }
    lkl_host_hlock_unlock(U.lock);
    if (found) {
        COUNT(closed);
        __atomic_add_fetch(&U.kick, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake(&U.kick);
    }
    return 0;
}

/* The connection the guest holds under this handle. */
static struct import *
held(unsigned long handle)
{
    struct import *m = &U.imp[handle % SLOTS];
    lkl_u32 state = __atomic_load_n(&m->state, __ATOMIC_ACQUIRE);

    return (state == IMP_LIVE || state == IMP_GONE) && m->reported && m->handle == handle ? m : NULL;
}

/* One non-blocking transfer.  Bytes moved, or a negative Linux errno. */
static int
transfer(struct import *m, int out, struct lkl_host_usb_request *r)
{
    int again;

    for (again = 0;; again = 1) {
        lkl_u8 uiob[160] __attribute__((aligned(8)));
        struct fb_iovec iov[16];
        int flags = FB_MSG_DONTWAIT, e;
        unsigned i;
        long got;

        if (r->iovcnt > 16)
            return -LX_EINVAL;
        for (i = 0; i < r->iovcnt; i++) {        /* the call uses the list up */
            iov[i].base = r->iov[i].base;
            iov[i].len = r->iov[i].len;
        }
        zero(uiob, sizeof(uiob));
        *(void **)(uiob + KB->uio_uio_iov) = iov;
        *(int *)(uiob + KB->uio_uio_iovcnt) = (int)r->iovcnt;
        *(long *)(uiob + KB->uio_uio_resid) = (long)r->length;
        *(int *)(uiob + KB->uio_uio_segflg) = UIOSEG_SYS;
        *(int *)(uiob + KB->uio_uio_rw) = out ? UIO_WR : UIO_RD;
        *(void **)(uiob + KB->uio_uio_td) = cur_td();
        e = out ? KI->sosend(m->link.so, NULL, uiob, NULL, NULL, flags | FB_MSG_NOSIGNAL, cur_td()) :
                  KI->soreceive(m->link.so, NULL, uiob, NULL, NULL, &flags);
        got = (long)r->length - *(long *)(uiob + KB->uio_uio_resid);
        if (got > 0 || e == 0)
            return (int)got;
        if (e == LKL_SOSEND_NOMBUF)
            return -LX_ENOBUFS;
        if (e != FB_EWOULDBLOCK)
            return -LX_ECONNRESET;
        if (again)
            return -LX_EAGAIN;
        __atomic_store_n(&m->want[out], 1, __ATOMIC_SEQ_CST);     /* then look once more: what came before the flag raised nothing */
    }
}

int
lkl_usbip_host_op(void *opaque, int operation, struct lkl_host_usb_request *r)
{
    int result = 0;

    (void)opaque;
    if (r == NULL)
        return -LX_EINVAL;
    __atomic_add_fetch(&U.inflight, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&U.up, __ATOMIC_SEQ_CST)) {
        result = -LX_ENODEV;
    } else if (operation == LKL_HOST_USB_START) {
        unsigned i;

        __atomic_store_n(&U.irq, r->irq, __ATOMIC_RELEASE);
        lkl_host_hlock_lock(U.lock);
        for (i = 0; i < SLOTS; i++)
            if (U.imp[i].state == IMP_LIVE)
                U.imp[i].reported = 0;
        lkl_host_hlock_unlock(U.lock);
        raise_guest();                           /* the imports made before the glue started */
    } else if (operation == LKL_HOST_USB_POLL) {
        result = next_event(r);
    } else if (operation == LKL_HOST_USB_READY) {
        r->event = __atomic_exchange_n(&U.events, 0, __ATOMIC_SEQ_CST);
        r->traffic = __atomic_exchange_n(&U.traffic, 0, __ATOMIC_SEQ_CST);
    } else if (operation == LKL_HOST_USB_CLOSED) {
        result = released(r->handle);
    } else {
        struct import *m = held(r->handle);

        if (m == NULL)
            result = -LX_ENODEV;
        else if (operation == LKL_HOST_USB_SEND || operation == LKL_HOST_USB_RECV)
            result = transfer(m, operation == LKL_HOST_USB_SEND, r);
        else if (operation == LKL_HOST_USB_SHUTDOWN)
            (void)KI->so_shutdown(m->link.so, 2, cur_td());
        else
            result = -LX_EINVAL;
    }
    __atomic_sub_fetch(&U.inflight, 1, __ATOMIC_SEQ_CST);
    return result;
}

/* ---- lifecycle ------------------------------------------------------------------------------------ */

int
lkl_usbip_init(void)
{
    if (__atomic_load_n(&U.up, __ATOMIC_ACQUIRE))
        return LKL_EALREADY;
    zero(&U, sizeof(U));
    U.term = (lkl_u32)(OPS->time() / 1000000000ull) + 1;      /* cores from before this send 0 */
    U.lock = lkl_host_hlock_alloc();
    if (U.lock == NULL)
        return LKL_ENOMEM;
    U.src = lkl_host_irq_src_alloc(usb_irq, NULL, NULL);
    if (U.src < 0) {
        lkl_host_hlock_free(U.lock);
        return LKL_ENOMEM;
    }
    __atomic_store_n(&U.up, 1, __ATOMIC_SEQ_CST);
    U.tid = OPS->thread_create(usb_main, NULL);
    if (U.tid == 0) {
        __atomic_store_n(&U.up, 0, __ATOMIC_SEQ_CST);
        lkl_host_irq_src_free(U.src);
        lkl_host_hlock_free(U.lock);
        return LKL_ENOMEM;
    }
    lkl_core_host_ops.host_usb = lkl_usbip_host_op;
    return 0;
}

int
lkl_usbip_fini(void)
{
    if (U.lock == NULL)
        return 0;
    __atomic_store_n(&U.stop, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&U.kick, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&U.kick);
    if (U.tid != 0) {
        if (lkl_host_thread_join_bounded(U.tid, 100) != 0)
            return LKL_EBUSY;
        U.tid = 0;
    }
    if (__atomic_load_n(&U.inflight, __ATOMIC_SEQ_CST) != 0)
        return LKL_EBUSY;                        /* a guest thread is on its way out of a call that found nothing up */
    __atomic_store_n(&U.irq, 0, __ATOMIC_RELEASE);
    lkl_host_irq_src_free(U.src);
    lkl_host_hlock_free(U.lock);
    U.lock = NULL;
    return 0;
}

void
lkl_usbip_snapshot(struct lkl_snap_usbip *out)
{
#define LOAD(f) out->f = __atomic_load_n(&U.st.f, __ATOMIC_RELAXED)
    zero(out, sizeof(*out));                     /* counters read without the lock: it may already be torn down */
    LOAD(connected); LOAD(lists); LOAD(refused); LOAD(list_failed); LOAD(imports); LOAD(import_failed);
    LOAD(attaches); LOAD(detaches); LOAD(gone); LOAD(closed); LOAD(live); LOAD(last_error);
#undef LOAD
}

#endif /* LKL_TARGET_USBIP */
