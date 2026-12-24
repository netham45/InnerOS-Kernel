/*
 * ps5_sony_mock.h - ONE mock "Sony 10.60 kernel" at the RAW-entry level, shared by every PS5 adapter package of tests/ps5_bridge_presenter_host.c.
 *
 * The adapters (core/target/ps5/ps5_ad_{fdnet,bridgenet,shmkq,shmmap}.c) and the survey's one_to_one raw imports call functions at `text + raw offset`.  This header maps a
 * fake kernel text at SK_TEXT and puts a 12-byte trampoline (movabs rax, mock; jmp rax) at every raw offset the adapters and the import table use, so the REAL ps5_tables_build()
 * binds them exactly as on the console and every call lands in a function of this file with the Sony call shape and the Sony memory layout the adapters read:
 *   struct thread  td+8 proc, td+0x140 ucred, td+0x408 retval, proc+0x148 mutex word
 *   struct file    f_data +0, f_ops +8, f_type +0x20 (u16), f_flag +0x24, f_count +0x28
 *   struct socket  options +8, flags +0x10/+0x12, so_pcb +0x18, so_proto +0x28, rcv sockbuf +0x88, snd sockbuf +0x1d0 (mutex +0x68, flags +0xf0, upcall fn +0x108, arg +0x110)
 *   struct uio     iov 0, iovcnt 8, offset 0x10, resid 0x18, segflg 0x20, rw 0x24, td 0x28      struct mbuf  next 0, nextpkt 8, data 0x10, len 0x18
 *   struct kqueue  lock +0x18, refcnt +0x20, state +0xb0      struct shmfd  size +0, object +8, kmappings +0x20      vm_object lock +0x18, type +0x9d
 *   struct vm_page (0x78) phys +0x30, wire +0x58, busy +0x5c, queue +0x66, valid +0x6c, dirty +0x70, 16 KiB pages
 * What it models: a descriptor table per process, files with reference counts, AF_UNIX stream sockets with byte queues (records), SCM_RIGHTS internalise/externalise, sockbuf upcalls fired
 * the way 0x9244c0 does (mutex held, CFI range check, handler = the route's landing), a kqueue (read filter on sockets, EVFILT_USER) with kqueue_scan's kevent_copyout EFAULT flush, shared-memory
 * objects whose 16 KiB pages are frames of one memfd ("flat fake physical memory"), kva windows (mmap) with pmap_qenter/qremove/kextract over them.
 * Every contract the adapters rely on is CHECKED here: a violation is counted and reported (SK_VIOL), never papered over.
 */
#ifndef PS5_SONY_MOCK_H
#define PS5_SONY_MOCK_H

#define _GNU_SOURCE
#include <limits.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SK_TEXT        0x300000000ull          /* fake kernel text base (also the data base: `data == text`) */
#define SK_TEXT_SIZE   0x3c50000ull
#define SK_LAND        0xe00000ull             /* landing trampolines for the CFI thunk slots (a free text range) */

/* FreeBSD errno numbers */
#define SKE_PERM 1
#define SKE_NOENT 2
#define SKE_INTR 4
#define SKE_BADF 9
#define SKE_NOMEM 12
#define SKE_FAULT 14
#define SKE_BUSY 16
#define SKE_NOTDIR 20
#define SKE_INVAL 22
#define SKE_MFILE 24
#define SKE_NOTTY 25
#define SKE_SPIPE 29
#define SKE_PIPE 32
#define SKE_AGAIN 35
#define SKE_NOTSOCK 38
#define SKE_PROTOTYPE 41
#define SKE_NOPROTOOPT 42
#define SKE_OPNOTSUPP 45
#define SKE_AFNOSUPPORT 47
#define SKE_ADDRINUSE 48
#define SKE_CONNRESET 54
#define SKE_ISCONN 56
#define SKE_NOTCONN 57
#define SKE_CONNREFUSED 61
#define SKE_NAMETOOLONG 63

#define SK_FREAD 1
#define SK_FWRITE 2
#define SK_FNONBLOCK 4
#define SK_DTYPE_VNODE 1
#define SK_DTYPE_SOCKET 2
#define SK_DTYPE_KQUEUE 5
#define SK_DTYPE_SHM 8
#define SK_DTYPE_UNIX 0xf

#define SK_MAXFD 2048
#define SK_PAGE 0x4000ull                      /* 16 KiB vm pages */

static int sk_viol;
static char sk_viol_msg[16][200];
static pthread_mutex_t sk_viol_mu = PTHREAD_MUTEX_INITIALIZER;
static void sk_violation(const char *fn, int line, const char *fmt, ...)
{
    va_list ap;
    char b[160];

    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&sk_viol_mu);
    if (sk_viol < 16)
        snprintf(sk_viol_msg[sk_viol], sizeof(sk_viol_msg[0]), "%s:%d: %s", fn, line, b);
    sk_viol++;
    pthread_mutex_unlock(&sk_viol_mu);
}
#define SK_VIOL(...) sk_violation(__func__, __LINE__, __VA_ARGS__)
#define SK_VIOL_IF(c) do { if (c) SK_VIOL("%s", #c); } while (0)

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- memory */
typedef uint64_t sk_u64;
typedef uint32_t sk_u32;
#define P64(p, off) (*(volatile sk_u64 *)((unsigned char *)(p) + (off)))
#define P32(p, off) (*(volatile sk_u32 *)((unsigned char *)(p) + (off)))
#define P16(p, off) (*(volatile uint16_t *)((unsigned char *)(p) + (off)))
#define P8(p, off)  (*(volatile uint8_t *)((unsigned char *)(p) + (off)))
#define PI32(p, off) (*(volatile int32_t *)((unsigned char *)(p) + (off)))

static pthread_mutex_t G = PTHREAD_MUTEX_INITIALIZER;     /* the kernel's one big lock: every model structure changes under it */
static pthread_cond_t Gcv;
static unsigned char *sk_text;
static sk_u64 sk_kernel_pml4[512] __attribute__((aligned(4096)));
static int sk_mapped_pages[SK_TEXT_SIZE / 4096 + 1];

static long long sk_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* wait on Gcv (G held) until `deadline_ms` (absolute monotonic ms, <0 = forever); returns 1 when the deadline passed */
static int sk_wait(long long deadline_ms)
{
    struct timespec ts;
    long long left;

    if (deadline_ms < 0) {
        pthread_cond_wait(&Gcv, &G);
        return 0;
    }
    left = deadline_ms - sk_now_ms();
    if (left <= 0)
        return 1;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += left / 1000;
    ts.tv_nsec += (left % 1000) * 1000000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(&Gcv, &G, &ts);
    return sk_now_ms() >= deadline_ms;
}

static void sk_map_pages(sk_u64 off, sk_u64 len, int prot)
{
    sk_u64 a = off & ~0xfffull, e = (off + len + 0xfff) & ~0xfffull;

    if (mprotect(sk_text + a, e - a, prot) != 0) {
        perror("mprotect");
        abort();
    }
    for (; a < e; a += 4096)
        sk_mapped_pages[a / 4096] = 1;
}

static void sk_text_init(void)
{
    void *p = mmap((void *)SK_TEXT, SK_TEXT_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);

    if (p != (void *)SK_TEXT) {
        perror("fake kernel text");
        abort();
    }
    sk_text = p;
}

static const char *sk_stub_name[SK_TEXT_SIZE / 16 + 1];
/* movabs rax, fn; jmp rax at text + off */
static void sk_stub(sk_u64 off, void *fn, const char *name)
{
    unsigned char *c;
    sk_u64 v = (sk_u64)(uintptr_t)fn;

    sk_map_pages(off, 16, PROT_READ | PROT_WRITE | PROT_EXEC);
    c = sk_text + off;
    if (c[0] != 0)
        SK_VIOL("raw offset %llx stubbed twice (%s)", (unsigned long long)off, name);
    c[0] = 0x48;
    c[1] = 0xb8;
    memcpy(c + 2, &v, 8);
    c[10] = 0xff;
    c[11] = 0xe0;
    sk_stub_name[off / 16] = name;
}
static int sk_has_stub(sk_u64 va)
{
    sk_u64 off;

    if (va < SK_TEXT || va >= SK_TEXT + SK_TEXT_SIZE)
        return 0;
    off = va - SK_TEXT;
    return sk_mapped_pages[off / 4096] && sk_text[off] == 0x48 && sk_text[off + 1] == 0xb8;
}
static const char *sk_stub_at(sk_u64 va) { return va >= SK_TEXT && va < SK_TEXT + SK_TEXT_SIZE ? sk_stub_name[(va - SK_TEXT) / 16] : NULL; }

/* An 8-byte CFI thunk slot: `e9 rel32` to a landing trampoline that jumps to `fn` */
static int sk_thunk_next;
static void sk_cfi_thunk(sk_u64 slot_off, void *fn, const char *name)
{
    sk_u64 land = SK_LAND + 16u * (sk_u64)sk_thunk_next++;
    int32_t rel = (int32_t)(land - (slot_off + 5));

    sk_stub(land, fn, name);
    sk_map_pages(slot_off, 8, PROT_READ | PROT_WRITE | PROT_EXEC);
    sk_text[slot_off] = 0xe9;
    memcpy(sk_text + slot_off + 1, &rel, 4);
    sk_text[slot_off + 5] = sk_text[slot_off + 6] = sk_text[slot_off + 7] = 0xcc;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- lock words */
/* A mutex / rwlock word: 0 = free, else the owner's token.  Non-recursive; the unlock checks the owner (a violation when it is not the caller). */
static __thread char sk_tok_anchor;
static sk_u64 sk_tok(void) { return (sk_u64)(uintptr_t)&sk_tok_anchor; }
static void sk_lw_lock(volatile void *w)
{
    sk_u64 me = sk_tok(), z = 0;
    volatile sk_u64 *p = (volatile sk_u64 *)w;
    int spins = 0;

    if (__atomic_load_n(p, __ATOMIC_RELAXED) == me)
        SK_VIOL("recursive lock of word %p", w);
    while (!__atomic_compare_exchange_n(p, &z, me, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        z = 0;
        if (++spins > 64)
            usleep(50);
        else
            sched_yield();
    }
}
static void sk_lw_unlock(volatile void *w)
{
    volatile sk_u64 *p = (volatile sk_u64 *)w;

    if (__atomic_load_n(p, __ATOMIC_RELAXED) != sk_tok())
        SK_VIOL("unlock of word %p not held by this thread (owner %llx)", w, (unsigned long long)*p);
    __atomic_store_n(p, 0, __ATOMIC_RELEASE);
}
static int sk_lw_held(volatile void *w) { return __atomic_load_n((volatile sk_u64 *)w, __ATOMIC_RELAXED) == sk_tok(); }

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- objects */
struct sk_file;
struct sk_proc;
struct sk_so;
struct sk_dir;

struct sk_fdent { struct sk_file *fp; int cloexec; };
struct sk_proc {
    unsigned char raw[0x200];                                 /* +0x148: the process mutex word */
    struct sk_fdent fds[SK_MAXFD];
    const char *name;
    int nopen;
};

struct sk_file {
    unsigned char hdr[0x40];                                  /* Sony layout, see the file header */
    int magic;                                                /* 0xf11e alive, 0xdead destroyed */
    int model_type;
    unsigned id;
};
#define F_DATA(f)  P64(f, 0)
#define F_OPS(f)   P64(f, 8)
#define F_TYPE(f)  P16(f, 0x20)
#define F_FLAG(f)  P32(f, 0x24)
#define F_COUNT(f) PI32(f, 0x28)

static struct sk_proc sk_proc_ctl, sk_proc_lkl, sk_proc_srv, sk_proc_srv2;
static struct { unsigned char raw[0x100]; } sk_cred;
static long sk_files_live, sk_files_total, sk_socks_live, sk_mbufs_live, sk_shmfd_live, sk_kq_live, sk_knotes_live, sk_dirs_live, sk_sigpipes, sk_tdsignals;
static long sk_calls[0x1000];                                 /* per raw entry call counters, indexed by the order of registration */

/* td: a per-thread 0x800 byte block.  The host layer reads its kstack / tid / state through the kabi offsets below (chosen here, these are not Sony facts). */
#define SK_TD_TID     0x500
#define SK_TD_KSTACK  0x508
#define SK_TD_KPAGES  0x510
#define SK_TD_STATE   0x514
static __thread unsigned char sk_td_raw[0x800] __attribute__((aligned(16)));
static int sk_next_tid = 100;
static void *sk_curthread(void)
{
    unsigned char *td = sk_td_raw;

    if (P64(td, 8) == 0) {
        P64(td, 8) = (sk_u64)(uintptr_t)&sk_proc_ctl;
        P64(td, 0x140) = (sk_u64)(uintptr_t)&sk_cred;
        PI32(td, SK_TD_TID) = __atomic_add_fetch(&sk_next_tid, 1, __ATOMIC_SEQ_CST);
        P64(td, SK_TD_KSTACK) = 0x1000;
        PI32(td, SK_TD_KPAGES) = 8;
        PI32(td, SK_TD_STATE) = 4;
    }
    return td;
}
static void sk_set_proc(struct sk_proc *p)
{
    unsigned char *td = sk_curthread();

    P64(td, 8) = (sk_u64)(uintptr_t)p;
}
static struct sk_proc *sk_proc_of(void *td) { return (struct sk_proc *)(uintptr_t)P64(td, 8); }
static void sk_retval(void *td, sk_u64 v) { P64(td, 0x408) = v; }

/* ---- file table (G held unless named _locked-free) ---- */
static struct sk_file *sk_file_new(void)
{
    struct sk_file *f = calloc(1, sizeof(*f));

    f->magic = 0xf11e;
    f->id = (unsigned)__atomic_add_fetch(&sk_files_total, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&sk_files_live, 1, __ATOMIC_RELAXED);
    return f;
}
static int sk_fd_install(struct sk_proc *p, struct sk_file *fp, int cloexec)   /* G held; takes its own reference */
{
    int i;

    for (i = 0; i < SK_MAXFD; i++)
        if (p->fds[i].fp == NULL) {
            p->fds[i].fp = fp;
            p->fds[i].cloexec = cloexec;
            F_COUNT(fp)++;
            p->nopen++;
            return i;
        }
    return -1;
}
static struct sk_file *sk_fd_lookup(struct sk_proc *p, int fd)
{
    if (fd < 0 || fd >= SK_MAXFD)
        return NULL;
    return p->fds[fd].fp;
}

static void sk_file_destroy(struct sk_file *f);                 /* G held */
/* drop one reference (G held); destroys at zero */
static void sk_fdrop_locked(struct sk_file *f)
{
    if (f->magic != 0xf11e) {
        SK_VIOL("fdrop of a destroyed file %p", (void *)f);
        return;
    }
    if (F_COUNT(f) <= 0) {
        SK_VIOL("fdrop with count %d", F_COUNT(f));
        return;
    }
    if (--F_COUNT(f) == 0)
        sk_file_destroy(f);
}
static void sk_fhold_locked(struct sk_file *f)
{
    if (f->magic != 0xf11e)
        SK_VIOL("fhold of a destroyed file");
    F_COUNT(f)++;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- mbufs */
struct sk_mbuf {
    unsigned char hdr[0x80];                                  /* next 0, nextpkt 8, data 0x10, len 0x18 */
    unsigned char buf[256];
};
static void *sk_m_get2(int size, int how, short type, int flags)
{
    struct sk_mbuf *m;

    SK_VIOL_IF(how != 2 && how != 0x401);                     /* M_WAITOK (the Sony sendit); the core asks with M_NOWAIT | M_USE_RESERVE */
    SK_VIOL_IF(type != 14);                                   /* MT_CONTROL */
    SK_VIOL_IF(flags != 0);
    if (size <= 0 || size > (int)sizeof(m->buf))
        return NULL;
    m = calloc(1, sizeof(*m));
    P64(m, 0x10) = (sk_u64)(uintptr_t)m->buf;
    PI32(m, 0x18) = 0;
    __atomic_add_fetch(&sk_mbufs_live, 1, __ATOMIC_RELAXED);
    return m;
}
static void sk_m_freem(void *mv)
{
    struct sk_mbuf *m = mv, *n;

    for (; m != NULL; m = n) {
        n = (struct sk_mbuf *)(uintptr_t)P64(m, 0);
        free(m);
        __atomic_sub_fetch(&sk_mbufs_live, 1, __ATOMIC_RELAXED);
    }
}

/* m_uiotombuf(uio, how, len, align, flags): the core builds each send's chain itself.  One mbuf holds the whole chain; m_pkthdr.len is `len` here. */
struct sk_chain { sk_u64 next; long len; unsigned char *data; };
static long sk_gather(void *uio, long limit, unsigned char **out);
static void *sk_m_uiotombuf(void *uio, int how, int len, int align, int flags)
{
    struct sk_chain *m;

    SK_VIOL_IF((how & 0x2) != 0 || (how & 0x1) == 0);         /* never M_WAITOK */
    SK_VIOL_IF(flags != 0x2);                                 /* M_PKTHDR */
    SK_VIOL_IF(len < 0 || (align != 0 && align != 0x60));
    m = calloc(1, sizeof(*m));
    m->len = sk_gather(uio, len, &m->data);
    __atomic_add_fetch(&sk_mbufs_live, 1, __ATOMIC_RELAXED);
    return m;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- sockets */
struct sk_rec {
    struct sk_rec *next;
    unsigned char *buf;
    size_t len, off, cap;
    struct sk_file **files;                                   /* SCM_RIGHTS in flight: one reference each */
    int nfiles;
};
struct sk_dir {
    char name[16][108];
    struct sk_so *so[16];
};
#define SO_HDR 0x440
struct sk_so {
    unsigned char hdr[SO_HDR];
    int state;                                                /* 0 fresh, 1 bound, 2 listening, 3 connected, 4 disconnected */
    struct sk_so *peer;
    char name[108];
    struct sk_dir *dir;
    struct sk_rec *rq_head, *rq_tail;
    size_t rq_bytes, rcv_cap, snd_cap;
    int peer_closed, shut_rd, shut_wr, so_error, nbio, closed;
    long rcvtimeo_ms, sndtimeo_ms;
    struct sk_so *acceptq[64];
    int nacc, backlog;
    struct sk_file *file;
    long long created_ms;
    unsigned long bytes_in, bytes_out;
};
#define SO_OPTIONS(so) P32(so, 8)
#define SO_FLAGS10(so) P32(so, 0x10)
#define SO_FLAGS12(so) P8(so, 0x12)
#define SB_OFF(which)  ((which) == 1 ? 0x88u : 0x1d0u)
#define SB_LOCKW(so, which) ((volatile void *)((unsigned char *)(so) + SB_OFF(which) + 0x68))
#define SB_FLAGS(so, which) P16(so, SB_OFF(which) + 0xf0)
#define SB_FN(so, which)    P64(so, SB_OFF(which) + 0x108)
#define SB_ARG(so, which)   P64(so, SB_OFF(which) + 0x110)

struct sk_pr { unsigned char pad[0x12]; unsigned char flags; unsigned char pad2[0x20]; };
static struct sk_pr sk_proto_stream = { { 0 }, 4, { 0 }, };    /* PR_CONNREQUIRED at +0x12 */

static struct sk_so *sk_so_new(void)
{
    struct sk_so *so = calloc(1, sizeof(*so));

    so->rcv_cap = so->snd_cap = 8192;                           /* net.local.stream.recvspace / sendspace */
    P64(so, 0x18) = (sk_u64)(uintptr_t)so;                      /* so_pcb: any non-NULL pointer (the unp) */
    P64(so, 0x28) = (sk_u64)(uintptr_t)&sk_proto_stream;
    P32(so, 0x29c) = 8192;                                      /* so_snd: sb_hiwat, sb_mbmax, sb_lowat */
    P32(so, 0x2ac) = 8192 * 8;
    P32(so, 0x2b4) = 2048;
    so->created_ms = sk_now_ms();
    __atomic_add_fetch(&sk_socks_live, 1, __ATOMIC_RELAXED);
    return so;
}

/* ---- wake path: 0x9244c0.  Entered with nothing held; takes the sockbuf mutex, runs the armed upcall under it, releases it. ---- */
static sk_u64 sk_upcall_lo = SK_TEXT + 0x2b7670ull;
static long sk_wakes, sk_wake_upcalls, sk_wake_noupcall;
static int (*sk_landing_handler)(unsigned id, unsigned long long *h);   /* the CFI fake: handler behind a route (set by the test) */
static void sk_soupcall_clear_raw(void *so, int which);                 /* mock of 0x534cc0 */
static void sk_sb_wake(struct sk_so *so, int which)
{
    sk_u64 fn;

    __atomic_add_fetch(&sk_wakes, 1, __ATOMIC_RELAXED);
    sk_lw_lock(SB_LOCKW(so, which));
    fn = SB_FN(so, which);
    if ((SB_FLAGS(so, which) & 0x20) != 0 && fn != 0) {
        sk_u64 d = fn - sk_upcall_lo, rot = (d >> 3) | (d << 61);
        unsigned long long h = 0;
        int ret;

        if (rot >= 0xa5) {
            SK_VIOL("wake path: callback %llx is not a CFI thunk of the upcall table (ud2 on the console)", (unsigned long long)fn);
        } else if (sk_landing_handler == NULL || sk_landing_handler(6 /* PS5_ROUTE_UPCALL */, &h) != 1 || h == 0) {
            SK_VIOL("wake path: callback %llx is a table thunk but its landing is not routed", (unsigned long long)fn);
        } else {
            __atomic_add_fetch(&sk_wake_upcalls, 1, __ATOMIC_RELAXED);
            ret = ((int (*)(void *, void *, int))(uintptr_t)h)(so, (void *)(uintptr_t)SB_ARG(so, which), 1);       /* waitflag = 1 */
            if (ret == 1)
                sk_soupcall_clear_raw(so, 1);                   /* SU_ISCONNECTED: the wake path clears the RECEIVE upcall itself (0x924565) */
        }
    } else {
        __atomic_add_fetch(&sk_wake_noupcall, 1, __ATOMIC_RELAXED);
    }
    sk_lw_unlock(SB_LOCKW(so, which));
}

/* the wakeups owed after G is released */
struct sk_wq { struct sk_so *so[16]; int which[16]; int n; };
static __thread struct sk_wq sk_wq;
static void sk_wq_add(struct sk_so *so, int which)
{
    int i;

    for (i = 0; i < sk_wq.n; i++)
        if (sk_wq.so[i] == so && sk_wq.which[i] == which)
            return;
    if (sk_wq.n < 16) {
        sk_wq.so[sk_wq.n] = so;
        sk_wq.which[sk_wq.n++] = which;
    } else {
        SK_VIOL("wake queue overflow");
    }
}
static void sk_wq_run(void)
{
    struct sk_wq q = sk_wq;
    int i;

    sk_wq.n = 0;
    pthread_cond_broadcast(&Gcv);                             /* kqueue waiters and blocked readers re-evaluate */
    for (i = 0; i < q.n; i++)
        sk_sb_wake(q.so[i], q.which[i]);
}
#define SK_LOCK() pthread_mutex_lock(&G)
#define SK_UNLOCK() do { pthread_mutex_unlock(&G); sk_wq_run(); } while (0)

/* ---- the directory namespace ---- */
static struct sk_dir sk_cwd_dir;
static struct sk_dir *sk_dir_new(void)
{
    struct sk_dir *d = calloc(1, sizeof(*d));

    __atomic_add_fetch(&sk_dirs_live, 1, __ATOMIC_RELAXED);
    return d;
}
static int sk_dir_find(struct sk_dir *d, const char *name)
{
    int i;

    for (i = 0; i < 16; i++)
        if (d->so[i] != NULL && strcmp(d->name[i], name) == 0)
            return i;
    return -1;
}

/* records */
static void sk_rec_free(struct sk_rec *r)
{
    int i;

    for (i = 0; i < r->nfiles; i++)
        sk_fdrop_locked(r->files[i]);                          /* unp_dispose: undelivered descriptors are closed */
    free(r->files);
    free(r->buf);
    free(r);
}

/* A socket goes away (G held).  Its peer sees EOF (or ECONNRESET when it dies with unread data); undelivered rights are closed. */
static void sk_so_destroy(struct sk_so *so)
{
    struct sk_rec *r;
    int i;

    if (so->closed)
        return;
    so->closed = 1;
    if ((SB_FLAGS(so, 1) & 0x20) != 0 || (SB_FLAGS(so, 2) & 0x20) != 0)
        SK_VIOL("socket closed with an upcall still armed (flags rcv %x snd %x): its record leaks", SB_FLAGS(so, 1), SB_FLAGS(so, 2));
    if (so->dir != NULL) {
        for (i = 0; i < 16; i++)
            if (so->dir->so[i] == so)
                so->dir->so[i] = NULL;
        so->dir = NULL;
    }
    for (i = 0; i < so->nacc; i++)
        sk_so_destroy(so->acceptq[i]);
    so->nacc = 0;
    if (so->peer != NULL) {
        struct sk_so *p = so->peer;

        p->peer = NULL;
        p->peer_closed = 1;
        if (so->rq_bytes != 0)
            p->so_error = SKE_CONNRESET;                       /* model rule: dying with unread data resets the peer (Linux does; see the doc) */
        sk_wq_add(p, 1);
        sk_wq_add(p, 2);
        so->peer = NULL;
    }
    while ((r = so->rq_head) != NULL) {
        so->rq_head = r->next;
        sk_rec_free(r);
    }
    so->rq_tail = NULL;
    so->rq_bytes = 0;
    so->state = 4;
    __atomic_sub_fetch(&sk_socks_live, 1, __ATOMIC_RELAXED);
}

/* readiness of the read filter (G held) */
static int sk_so_readable(struct sk_so *so, long *bytes, int *eof)
{
    *bytes = (long)so->rq_bytes;
    *eof = so->peer_closed || so->shut_rd || so->closed;
    if (so->state == 2)
        return so->nacc > 0;
    return so->rq_bytes != 0 || *eof || so->so_error != 0;
}

/* gather a kernel iov (UIO_SYSSPACE) into a buffer */
struct sk_iov { void *base; unsigned long len; };
static size_t sk_uio_total(void *uio)
{
    return (size_t)P64(uio, 0x18);
}

/* ---- send (G held): data + optional rights to the peer.  Returns bytes accepted (>= 0) or -errno. ---- */
/* The sender's so_snd counters, which the core's send reads for a chain's length: what the peer still holds, against its receive buffer. */
static void sk_snd_sync(struct sk_so *receiver)
{
    struct sk_so *so = receiver->peer;

    if (so == NULL)
        return;
    P32(so, 0x298) = P32(so, 0x2a0) = (sk_u32)receiver->rq_bytes;               /* sb_ccc, sb_mbcnt */
    P32(so, 0x29c) = (sk_u32)receiver->rcv_cap;                                 /* sb_hiwat */
    P32(so, 0x2ac) = (sk_u32)receiver->rcv_cap * 8;                             /* sb_mbmax */
}
/* whole: a chain the caller built is queued whole once there is any room. */
static long sk_so_send(struct sk_so *so, const unsigned char *buf, size_t len, struct sk_file **files, int nfiles, int dontwait, int whole)
{
    struct sk_so *p;
    long long deadline;
    size_t space, n;
    struct sk_rec *r;

    if (so->state != 3 && so->state != 4)
        return -SKE_NOTCONN;
    deadline = (!so->nbio && !dontwait && so->sndtimeo_ms > 0) ? sk_now_ms() + so->sndtimeo_ms : -1;
    for (;;) {
        if (so->so_error != 0) {
            int e = so->so_error;

            so->so_error = 0;
            return -e;
        }
        p = so->peer;
        if (so->shut_wr || p == NULL || p->closed || p->shut_rd)
            return -SKE_PIPE;
        space = p->rcv_cap > p->rq_bytes ? p->rcv_cap - p->rq_bytes : 0;
        if (space != 0 || len == 0)
            break;
        if (so->nbio || dontwait)
            return -SKE_AGAIN;
        if (sk_wait(deadline) && deadline >= 0)
            return -SKE_AGAIN;
    }
    n = len < space ? len : space;
    if ((whole || nfiles != 0) && n < len && n != 0)
        n = len;                                               /* rights ride with their record: the record goes whole */
    if (nfiles != 0 || p->rq_tail == NULL || p->rq_tail->nfiles != 0 || 1) {
        /* a message with rights starts a new record; plain data merges into the last record when it has no rights yet to deliver */
    }
    if (nfiles == 0 && p->rq_tail != NULL && p->rq_tail->nfiles == 0) {
        r = p->rq_tail;
        r->buf = realloc(r->buf, r->len + n + 1);
        memcpy(r->buf + r->len, buf, n);
        r->len += n;
    } else {
        r = calloc(1, sizeof(*r));
        r->buf = malloc(n + 1);
        memcpy(r->buf, buf, n);
        r->len = n;
        if (nfiles != 0) {
            r->files = calloc((size_t)nfiles, sizeof(*r->files));
            memcpy(r->files, files, (size_t)nfiles * sizeof(*files));
            r->nfiles = nfiles;
        }
        if (p->rq_tail != NULL)
            p->rq_tail->next = r;
        else
            p->rq_head = r;
        p->rq_tail = r;
    }
    p->rq_bytes += n;
    sk_snd_sync(p);
    so->bytes_out += n;
    p->bytes_in += n;
    sk_wq_add(p, 1);
    return (long)n;
}

/* ---- receive (G held): up to `cap` bytes of ONE record, its rights (only on the first read of the record).  Returns bytes (0 = EOF) or -errno. ---- */
static long sk_so_recv(struct sk_so *so, unsigned char *out, size_t cap, struct sk_file ***filesp, int *nfilesp, int dontwait)
{
    long long deadline;
    struct sk_rec *r;
    size_t n;

    if (filesp != NULL) {
        *filesp = NULL;
        *nfilesp = 0;
    }
    if (so->state == 2 || so->state == 0 || so->state == 1)
        return -SKE_NOTCONN;
    deadline = (!so->nbio && !dontwait && so->rcvtimeo_ms > 0) ? sk_now_ms() + so->rcvtimeo_ms : -1;
    for (;;) {
        r = so->rq_head;
        if (r != NULL)
            break;
        if (so->so_error != 0) {
            int e = so->so_error;

            so->so_error = 0;
            return -e;
        }
        if (so->peer_closed || so->shut_rd || so->peer == NULL)
            return 0;
        if (so->nbio || dontwait)
            return -SKE_AGAIN;
        if (sk_wait(deadline) && deadline >= 0)
            return -SKE_AGAIN;
    }
    n = r->len - r->off < cap ? r->len - r->off : cap;
    if (filesp != NULL && r->nfiles != 0 && r->off == 0) {
        *filesp = r->files;                                   /* ownership moves to the caller (externalise) */
        *nfilesp = r->nfiles;
        r->files = NULL;
        r->nfiles = 0;
    }
    memcpy(out, r->buf + r->off, n);
    r->off += n;
    so->rq_bytes -= n;
    sk_snd_sync(so);
    if (r->off == r->len) {
        so->rq_head = r->next;
        if (so->rq_head == NULL)
            so->rq_tail = NULL;
        sk_rec_free(r);
    }
    if (so->peer != NULL)
        sk_wq_add(so->peer, 2);                                /* the sender's send buffer has room again */
    return (long)n;
}

/* ---- kqueue model ---- */
struct sk_knote {
    struct sk_knote *next;
    int filter;                                               /* -1 read, -11 user */
    sk_u64 ident;
    unsigned flags;
    sk_u64 udata;
    struct sk_proc *proc;
    struct sk_file *fp;                                       /* read filter: a reference */
    int triggered;
};
struct sk_kq {
    unsigned char hdr[0x100];                                 /* lock +0x18, refcnt +0x20, state +0xb0 */
    struct sk_knote *kn;
    int scanning;
};
static struct sk_kq *sk_kqs[64];

/* readiness of a knote (G held): 1 = deliver; fills data/flags */
static int sk_kn_ready(struct sk_knote *kn, long *data, unsigned *evflags)
{
    *data = 0;
    *evflags = 0;
    if (kn->filter == -11)
        return kn->triggered;
    if (kn->fp == NULL)
        return 0;
    if (F_TYPE(kn->fp) == SK_DTYPE_UNIX || F_TYPE(kn->fp) == SK_DTYPE_SOCKET) {
        struct sk_so *so = (struct sk_so *)(uintptr_t)F_DATA(kn->fp);
        int eof;
        int r;

        if (so == NULL)
            return 0;
        r = sk_so_readable(so, data, &eof);
        if (eof)
            *evflags |= 0x8000;
        if (so->so_error != 0)
            *evflags |= 0x8000;
        return r;
    }
    return 0;
}

static void sk_kq_knote_drop(struct sk_kq *kq, struct sk_knote *kn)   /* G held; unlinks and frees */
{
    struct sk_knote **pp;

    for (pp = &kq->kn; *pp != NULL; pp = &(*pp)->next)
        if (*pp == kn) {
            *pp = kn->next;
            break;
        }
    if (kn->fp != NULL)
        sk_fdrop_locked(kn->fp);
    free(kn);
    __atomic_sub_fetch(&sk_knotes_live, 1, __ATOMIC_RELAXED);
}

/* ---- shared-memory objects over one memfd of frames ---- */
#define SK_PA_BASE   0x200000000ull
#define SK_MAXFRAMES 16384
static int sk_memfd = -1;
static unsigned char *sk_dmap;                                /* the whole memfd mapped once ("DMAP"): the mock's own view of any frame */
static struct sk_page *sk_frames[SK_MAXFRAMES];
static int sk_frames_used;
static int sk_free_frames[SK_MAXFRAMES], sk_nfree;
static long sk_frames_live, sk_objs_live, sk_pages_wired, sk_kva_live, sk_kva_total, sk_qenter_groups, sk_obj_kmappings;
struct sk_obj;
struct sk_page {
    unsigned char hdr[0x78];
    struct sk_obj *obj;
    sk_u64 idx;
    int frame, in_obj, freed;
    unsigned mapcount;
};
#define PG_PHYS(m)  P64(m, 0x30)
#define PG_WIRE(m)  P32(m, 0x58)
#define PG_BUSY(m)  P32(m, 0x5c)
#define PG_QUEUE(m) P8(m, 0x66)
#define PG_VALID(m) P32(m, 0x6c)
#define PG_DIRTY(m) P32(m, 0x70)

struct sk_obj {
    unsigned char hdr[0x100];                                 /* lock +0x18, type +0x9d */
    struct sk_page **pg;
    size_t npg;
    struct sk_shmfd *shmfd;
    long allocated;
};
struct sk_shmfd {
    unsigned char hdr[0x40];                                  /* size +0, object +8, kmappings +0x20 */
    struct sk_obj *obj;
    int destroyed;
};
#define SHM_SIZE(s) P64(s, 0)
#define SHM_KMAP(s) PI32(s, 0x20)
static struct { unsigned char pad[0x38]; sk_u64 haspage, unswapped; } sk_pagerops;

static struct sk_page *sk_frame_alloc(struct sk_obj *o, sk_u64 idx)       /* G held */
{
    struct sk_page *m;
    int fr;

    if (sk_nfree > 0) {
        fr = sk_free_frames[--sk_nfree];
        m = sk_frames[fr];
    } else {
        if (sk_frames_used >= SK_MAXFRAMES)
            return NULL;
        fr = sk_frames_used++;
        m = calloc(1, sizeof(*m));
        m->frame = fr;
        sk_frames[fr] = m;
    }
    memset(m->hdr, 0, sizeof(m->hdr));
    m->obj = o;
    m->idx = idx;
    m->in_obj = 1;
    m->freed = 0;
    m->mapcount = 0;
    PG_PHYS(m) = SK_PA_BASE + (sk_u64)fr * SK_PAGE;
    PG_BUSY(m) = 1;
    PG_QUEUE(m) = 0xff;
    memset(sk_dmap + (sk_u64)fr * SK_PAGE, 0xdd, SK_PAGE);       /* stale contents: only a zero-fill / page-in makes them valid */
    __atomic_add_fetch(&sk_frames_live, 1, __ATOMIC_RELAXED);
    return m;
}
static void sk_frame_free(struct sk_page *m)                    /* G held */
{
    if (m->freed) {
        SK_VIOL("double free of frame %d", m->frame);
        return;
    }
    m->freed = 1;
    m->in_obj = 0;
    if (m->obj != NULL && m->idx < m->obj->npg && m->obj->pg[m->idx] == m)
        m->obj->pg[m->idx] = NULL;
    sk_free_frames[sk_nfree++] = m->frame;
    __atomic_sub_fetch(&sk_frames_live, 1, __ATOMIC_RELAXED);
}
static unsigned char *sk_frame_host(struct sk_page *m) { return sk_dmap + (sk_u64)m->frame * SK_PAGE; }

static struct sk_page *sk_obj_page(struct sk_obj *o, sk_u64 idx, int create)    /* G held */
{
    if (idx >= o->npg) {
        size_t n = o->npg ? o->npg : 16;

        if (!create)
            return NULL;
        while (n <= idx)
            n *= 2;
        o->pg = realloc(o->pg, n * sizeof(*o->pg));
        memset(o->pg + o->npg, 0, (n - o->npg) * sizeof(*o->pg));
        o->npg = n;
    }
    return o->pg[idx];
}

/* a user-space style view of the whole object (the test server's mmap): resident pages are mapped, missing ones are created zero-filled and valid */
static unsigned char *sk_shm_view(struct sk_file *fp, size_t *sizep)
{
    struct sk_shmfd *s;
    struct sk_obj *o;
    size_t size, npages, i;
    unsigned char *base;

    SK_LOCK();
    s = (struct sk_shmfd *)(uintptr_t)F_DATA(fp);
    o = s->obj;
    size = (size_t)SHM_SIZE(s);
    npages = (size + SK_PAGE - 1) / SK_PAGE;
    base = mmap(NULL, npages * SK_PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    for (i = 0; i < npages; i++) {
        struct sk_page *m = sk_obj_page(o, i, 1);

        if (m == NULL) {
            m = sk_frame_alloc(o, i);
            o->pg[i] = m;
            memset(sk_frame_host(m), 0, SK_PAGE);
            PG_VALID(m) = 0xffffffffu;
            PG_DIRTY(m) = 0xffffffffu;
            PG_QUEUE(m) = 1;
        }
        if (mmap(base + i * SK_PAGE, SK_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, sk_memfd, (off_t)((sk_u64)m->frame * SK_PAGE)) == MAP_FAILED)
            abort();
    }
    SK_UNLOCK();
    if (sizep != NULL)
        *sizep = size;
    return base;
}
static void sk_shm_unview(unsigned char *base, size_t size)
{
    munmap(base, ((size + SK_PAGE - 1) / SK_PAGE) * SK_PAGE);
}

/* kva windows: real host address space, 16 KiB aligned; pages mapped by pmap_qenter alias the frames */
struct sk_kvarec { sk_u64 va, size; int live; };
static struct sk_kvarec sk_kva[8192];
static int sk_kva_n;
#define SK_KMAP_N 65536
static struct sk_page *sk_kmap_tab[SK_KMAP_N];              /* hashed by group address */
static unsigned sk_kmap_h(sk_u64 va) { return (unsigned)((va >> 14) * 0x9e3779b1u) & (SK_KMAP_N - 1); }
static sk_u64 sk_kmap_key[SK_KMAP_N];
static void sk_kmap_put(sk_u64 va, struct sk_page *m)
{
    unsigned h = sk_kmap_h(va);

    while (sk_kmap_tab[h] != NULL && sk_kmap_key[h] != va)
        h = (h + 1) & (SK_KMAP_N - 1);
    sk_kmap_tab[h] = m;
    sk_kmap_key[h] = va;
}
static struct sk_page *sk_kmap_get(sk_u64 va)
{
    unsigned h = sk_kmap_h(va);

    while (sk_kmap_tab[h] != NULL || sk_kmap_key[h] != 0) {
        if (sk_kmap_key[h] == va)
            return sk_kmap_tab[h];
        h = (h + 1) & (SK_KMAP_N - 1);
    }
    return NULL;
}
static void sk_kmap_del(sk_u64 va)                              /* keeps the key as a tombstone (tab NULL) */
{
    unsigned h = sk_kmap_h(va);

    while (sk_kmap_tab[h] != NULL || sk_kmap_key[h] != 0) {
        if (sk_kmap_key[h] == va) {
            sk_kmap_tab[h] = NULL;
            return;
        }
        h = (h + 1) & (SK_KMAP_N - 1);
    }
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- file destroy */
static void sk_kq_destroy(struct sk_kq *kq)
{
    while (kq->kn != NULL)
        sk_kq_knote_drop(kq, kq->kn);
    __atomic_sub_fetch(&sk_kq_live, 1, __ATOMIC_RELAXED);
}
static void sk_shmfd_destroy(struct sk_shmfd *s)
{
    struct sk_obj *o = s->obj;
    size_t i;

    if (SHM_KMAP(s) != 0)
        SK_VIOL("shm object freed while %d kernel mappings are live", SHM_KMAP(s));
    for (i = 0; i < o->npg; i++)
        if (o->pg[i] != NULL) {
            if (PG_WIRE(o->pg[i]) != 0)
                SK_VIOL("shm object freed with a wired page (index %zu, wire %u)", i, PG_WIRE(o->pg[i]));
            sk_frame_free(o->pg[i]);
        }
    s->destroyed = 1;
    __atomic_sub_fetch(&sk_shmfd_live, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&sk_objs_live, 1, __ATOMIC_RELAXED);
}
static void sk_file_destroy(struct sk_file *f)
{
    f->magic = 0xdead;
    switch (F_TYPE(f)) {
    case SK_DTYPE_UNIX:
    case SK_DTYPE_SOCKET:
        if (F_DATA(f) != 0)
            sk_so_destroy((struct sk_so *)(uintptr_t)F_DATA(f));
        break;
    case SK_DTYPE_KQUEUE:
        sk_kq_destroy((struct sk_kq *)(uintptr_t)F_DATA(f));
        break;
    case SK_DTYPE_SHM:
        sk_shmfd_destroy((struct sk_shmfd *)(uintptr_t)F_DATA(f));
        break;
    case SK_DTYPE_VNODE:
        __atomic_sub_fetch(&sk_dirs_live, 1, __ATOMIC_RELAXED);
        break;
    default:
        break;
    }
    __atomic_sub_fetch(&sk_files_live, 1, __ATOMIC_RELAXED);
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- descriptor syscalls (internal, G held where named) */
static int sk_close_fd(struct sk_proc *p, int fd)               /* G held */
{
    struct sk_file *fp = sk_fd_lookup(p, fd);
    int k;

    if (fp == NULL)
        return SKE_BADF;
    p->fds[fd].fp = NULL;
    p->nopen--;
    for (k = 0; k < 64; k++)                                    /* knote_fdclose */
        if (sk_kqs[k] != NULL) {
            struct sk_knote *kn, *nx;

            for (kn = sk_kqs[k]->kn; kn != NULL; kn = nx) {
                nx = kn->next;
                if (kn->filter == -1 && kn->proc == p && kn->ident == (sk_u64)fd)
                    sk_kq_knote_drop(sk_kqs[k], kn);
            }
        }
    sk_fdrop_locked(fp);
    return 0;
}

/* ---- sockets: connect / bind / listen / accept (G held) ---- */
static int sk_so_connect(struct sk_so *c, struct sk_dir *d, const char *name)
{
    int i;
    struct sk_so *l, *s2;

    if (c->state == 3)
        return SKE_ISCONN;
    i = sk_dir_find(d, name);
    if (i < 0)
        return SKE_NOENT;
    l = d->so[i];
    if (l->state != 2 || l->nacc >= l->backlog || l->nacc >= 64)
        return SKE_CONNREFUSED;
    s2 = sk_so_new();
    s2->state = 3;
    s2->peer = c;
    c->peer = s2;
    c->state = 3;
    l->acceptq[l->nacc++] = s2;
    sk_wq_add(l, 1);
    return 0;
}

/* a sockaddr_un in kernel memory {len, family, path[]} -> name */
static int sk_sun_name(const unsigned char *sa, char *out, size_t cap)
{
    size_t n;

    if (sa == NULL || sa[1] != 1 || sa[0] < 3)
        return SKE_INVAL;
    n = (size_t)sa[0] - 2;
    if (n > 104 || n >= cap)
        return SKE_NAMETOOLONG;
    memcpy(out, sa + 2, n);
    out[n] = 0;
    n = strnlen(out, n);
    out[n] = 0;
    return 0;
}
static struct sk_dir *sk_dir_of(struct sk_proc *p, int dirfd, int *err)    /* G held */
{
    struct sk_file *f;

    if (dirfd == -100)
        return &sk_cwd_dir;
    f = sk_fd_lookup(p, dirfd);
    if (f == NULL) {
        *err = SKE_BADF;
        return NULL;
    }
    if (F_TYPE(f) != SK_DTYPE_VNODE) {
        *err = SKE_NOTDIR;
        return NULL;
    }
    return (struct sk_dir *)(uintptr_t)F_DATA(f);
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- SCM_RIGHTS */
struct sk_cmsg_hdr { sk_u32 len; int level; int type; int pad; };
/* internalise (sender side, G held): control mbuf -> files with references.  0 or errno; the mbuf is NOT freed here. */
static int sk_internalize(struct sk_proc *p, void *control, struct sk_file ***filesp, int *nfilesp)
{
    struct sk_mbuf *m = control;
    unsigned char *d = (unsigned char *)(uintptr_t)P64(m, 0x10);
    int len = PI32(m, 0x18), n, i;
    struct sk_file **files;
    sk_u32 clen;
    int level, type;

    *filesp = NULL;
    *nfilesp = 0;
    if (P64(m, 0) != 0)
        return SKE_INVAL;                                       /* one cmsg per control chain here */
    if (len < 16)
        return SKE_INVAL;
    memcpy(&clen, d, 4);
    memcpy(&level, d + 4, 4);
    memcpy(&type, d + 8, 4);
    if (level != 0xffff || type != 1 || clen < 20 || (int)clen > len || ((clen - 16) % 4) != 0 || (clen - 16) / 4 > 16)
        return SKE_INVAL;
    n = (int)(clen - 16) / 4;
    files = calloc((size_t)n, sizeof(*files));
    for (i = 0; i < n; i++) {
        int fd;
        struct sk_file *f;

        memcpy(&fd, d + 16 + 4 * i, 4);
        f = sk_fd_lookup(p, fd);
        if (f == NULL) {
            while (i-- > 0)
                sk_fdrop_locked(files[i]);
            free(files);
            return SKE_BADF;
        }
        sk_fhold_locked(f);
        files[i] = f;
    }
    *filesp = files;
    *nfilesp = n;
    return 0;
}
/* externalise (receiver side, G held): install every in-flight file into p's table (the in-flight reference becomes the table's) and build the control mbuf. */
static void *sk_externalize(struct sk_proc *p, struct sk_file **files, int nfiles)
{
    struct sk_mbuf *m;
    unsigned char *d;
    sk_u32 len = 16u + 4u * (sk_u32)nfiles, space = (len + 7u) & ~7u;
    int level = 0xffff, type = 1, i;

    m = calloc(1, sizeof(*m));
    __atomic_add_fetch(&sk_mbufs_live, 1, __ATOMIC_RELAXED);
    d = m->buf;
    P64(m, 0x10) = (sk_u64)(uintptr_t)d;
    memcpy(d, &len, 4);
    memcpy(d + 4, &level, 4);
    memcpy(d + 8, &type, 4);
    for (i = 0; i < nfiles; i++) {
        int fd = sk_fd_install(p, files[i], 0);

        sk_fdrop_locked(files[i]);                              /* the install took a reference; the in-flight one goes */
        if (fd < 0)
            fd = -1;
        memcpy(d + 16 + 4 * i, &fd, 4);
    }
    PI32(m, 0x18) = (int)space;
    return m;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- the raw entries */
#define SK_CNT(name) /* counted by the registration table */

/* ---- fget / fdrop family ---- */
static int sk_r_fget(void *td, int fd, void **out, int mode)
{
    struct sk_file *f;

    if (out == NULL) {
        SK_VIOL("fget without an output pointer");
        return SKE_INVAL;
    }
    *out = NULL;
    SK_LOCK();
    f = sk_fd_lookup(sk_proc_of(td), fd);
    if (f == NULL || (mode == 1 && !(F_FLAG(f) & SK_FREAD)) || (mode == 2 && !(F_FLAG(f) & SK_FWRITE)) || mode < 0 || mode > 2) {
        if (mode < 0 || mode > 2)
            SK_VIOL("fget mode %d", mode);
        SK_UNLOCK();
        return SKE_BADF;
    }
    sk_fhold_locked(f);
    *out = f;
    SK_UNLOCK();
    return 0;
}
static int sk_r_fdrop(void *fp, void *td)
{
    (void)td;
    SK_LOCK();
    sk_fdrop_locked(fp);
    SK_UNLOCK();
    return 0;
}
static int sk_r_fdrop_last(void *fp, void *td)                  /* _fdrop: the caller's inline `lock xadd -1` brought the count to 0 */
{
    struct sk_file *f = fp;

    (void)td;
    SK_LOCK();
    if (f->magic != 0xf11e || F_COUNT(f) != 0)
        SK_VIOL("_fdrop of file %p with count %d (magic %x)", fp, F_COUNT(f), f->magic);
    else
        sk_file_destroy(f);
    SK_UNLOCK();
    return 0;
}
static int sk_r_close(void *td, int fd)
{
    int e;

    SK_LOCK();
    e = sk_close_fd(sk_proc_of(td), fd);
    SK_UNLOCK();
    return e;
}
static int sk_r_finstall(void *td, void *fp, int *fdp, int flags, void *fcaps)
{
    int fd;

    SK_VIOL_IF(fcaps != NULL);
    SK_LOCK();
    fd = sk_fd_install(sk_proc_of(td), fp, (flags & 0x100000) != 0);
    SK_UNLOCK();
    if (fd < 0)
        return SKE_MFILE;
    *fdp = fd;
    return 0;
}
static int sk_r_falloc(void *td, void **fpp, int *fdp, int flags, int tag, void *fcaps)
{
    struct sk_file *f;
    int fd;

    SK_VIOL_IF(tag != 0xb && tag != 6 && tag != 0);
    SK_VIOL_IF(fcaps != NULL);
    f = sk_file_new();
    F_COUNT(f) = 1;                                             /* the caller's reference; the table takes its own */
    SK_LOCK();
    fd = sk_fd_install(sk_proc_of(td), f, (flags & 0x100000) != 0);
    if (fd < 0) {
        F_COUNT(f) = 0;
        sk_file_destroy(f);
        SK_UNLOCK();
        return SKE_MFILE;
    }
    SK_UNLOCK();
    *fpp = f;
    *fdp = fd;
    return 0;
}
static int sk_r_fdclose(void *td, void *fp, int fd)
{
    struct sk_proc *p = sk_proc_of(td);
    int e = 0;

    SK_LOCK();
    if (sk_fd_lookup(p, fd) != fp) {
        SK_VIOL("fdclose(fd %d) names another file", fd);
        e = SKE_BADF;
    } else {
        e = sk_close_fd(p, fd);
    }
    SK_UNLOCK();
    return e;
}
static void sk_r_finit(void *fp, int flags, int type, void *data, void *ops)
{
    SK_VIOL_IF(ops != (void *)(uintptr_t)(SK_TEXT + 0x1a96688ull));
    F_FLAG(fp) = (sk_u32)flags;
    F_TYPE(fp) = (uint16_t)type;
    F_DATA(fp) = (sk_u64)(uintptr_t)data;
    F_OPS(fp) = (sk_u64)(uintptr_t)ops;
    if (type == SK_DTYPE_UNIX || type == SK_DTYPE_SOCKET)
        ((struct sk_so *)data)->file = fp;
}

/* ---- socket creation ---- */
static int sk_r_getsock(void *td, int fd, const sk_u64 *rights, void **fpp, sk_u32 *flagsp, void *caps)
{
    struct sk_file *f;

    SK_VIOL_IF(rights == NULL || fpp == NULL);
    SK_VIOL_IF(flagsp != NULL || caps != NULL);
    if (rights != NULL && rights[1] != 0x0400000000000000ull)
        SK_VIOL("getsock rights record word 1 = %llx", (unsigned long long)rights[1]);
    *fpp = NULL;
    SK_LOCK();
    f = sk_fd_lookup(sk_proc_of(td), fd);
    if (f == NULL) {
        SK_UNLOCK();
        return SKE_BADF;
    }
    if (F_TYPE(f) != SK_DTYPE_SOCKET && F_TYPE(f) != SK_DTYPE_UNIX && F_TYPE(f) != 0x12) {
        SK_UNLOCK();
        return SKE_NOTSOCK;
    }
    sk_fhold_locked(f);
    *fpp = f;
    SK_UNLOCK();
    return 0;
}
static int sk_r_socket_body(void *td, const sk_u64 *a)
{
    unsigned domain = (unsigned)a[0], type = (unsigned)a[1];
    struct sk_so *so;
    struct sk_file *f;
    struct sk_proc *p = sk_proc_of(td);
    int fd;

    SK_VIOL_IF((a[0] >> 32) != 0 || (a[1] >> 32) != 0 || (a[2] >> 32) != 0);
    SK_VIOL_IF((type & 0x10000000u) != 0);                     /* SOCK_CLOEXEC: the body cannot honour it, the adapter must refuse */
    if (domain != 1)
        return SKE_AFNOSUPPORT;
    if ((type & 0xff) != 1)
        return SKE_PROTOTYPE;
    so = sk_so_new();
    f = sk_file_new();
    SK_LOCK();
    F_COUNT(f) = 1;
    F_TYPE(f) = SK_DTYPE_UNIX;
    F_FLAG(f) = SK_FREAD | SK_FWRITE | ((type & 0x20000000u) ? SK_FNONBLOCK : 0);
    F_DATA(f) = (sk_u64)(uintptr_t)so;
    F_OPS(f) = SK_TEXT + 0x1a96688ull;
    so->file = f;
    so->nbio = (type & 0x20000000u) != 0;
    fd = sk_fd_install(p, f, 0);
    F_COUNT(f)--;                                               /* the table's reference only */
    SK_UNLOCK();
    if (fd < 0)
        return SKE_MFILE;
    sk_retval(td, (sk_u64)(unsigned)fd);
    return 0;
}
static int sk_r_listen_body(void *td, const sk_u64 *a)
{
    struct sk_file *f;
    int e = 0;

    SK_LOCK();
    f = sk_fd_lookup(sk_proc_of(td), (int)a[0]);
    if (f == NULL || (F_TYPE(f) != SK_DTYPE_UNIX && F_TYPE(f) != SK_DTYPE_SOCKET)) {
        e = f == NULL ? SKE_BADF : SKE_NOTSOCK;
    } else {
        struct sk_so *so = (struct sk_so *)(uintptr_t)F_DATA(f);

        if (so->state != 1)
            e = SKE_INVAL;
        else {
            so->state = 2;
            so->backlog = (int)a[1] > 64 ? 64 : (int)a[1] < 1 ? 1 : (int)a[1];
        }
    }
    SK_UNLOCK();
    return e;
}
static int sk_accept_common(struct sk_proc *p, int fd, int nowait, long timeout_ms, struct sk_file **fpp, int *newfd)
{
    struct sk_file *lf;
    struct sk_so *l, *s2;
    struct sk_file *f;
    long long deadline = timeout_ms >= 0 ? sk_now_ms() + timeout_ms : -1;
    int nfd;

    SK_LOCK();
    lf = sk_fd_lookup(p, fd);
    if (lf == NULL || (F_TYPE(lf) != SK_DTYPE_UNIX && F_TYPE(lf) != SK_DTYPE_SOCKET)) {
        SK_UNLOCK();
        return lf == NULL ? SKE_BADF : SKE_NOTSOCK;
    }
    l = (struct sk_so *)(uintptr_t)F_DATA(lf);
    if (l->state != 2) {
        SK_UNLOCK();
        return SKE_INVAL;
    }
    while (l->nacc == 0) {
        if (nowait || l->closed) {
            SK_UNLOCK();
            return SKE_AGAIN;
        }
        if (sk_wait(deadline) && deadline >= 0 && l->nacc == 0) {
            SK_UNLOCK();
            return SKE_AGAIN;
        }
    }
    s2 = l->acceptq[0];
    memmove(l->acceptq, l->acceptq + 1, (size_t)(l->nacc - 1) * sizeof(l->acceptq[0]));
    l->nacc--;
    f = sk_file_new();
    F_COUNT(f) = 1;
    F_TYPE(f) = SK_DTYPE_UNIX;
    F_FLAG(f) = SK_FREAD | SK_FWRITE;
    F_DATA(f) = (sk_u64)(uintptr_t)s2;
    F_OPS(f) = SK_TEXT + 0x1a96688ull;
    s2->file = f;
    nfd = sk_fd_install(p, f, 0);
    if (fpp != NULL)
        *fpp = f;                                               /* count 2: the table's and the caller's */
    else
        F_COUNT(f)--;
    SK_UNLOCK();
    if (nfd < 0)
        return SKE_MFILE;
    *newfd = nfd;
    return 0;
}
static int sk_r_accept4(void *td, int fd, void **name, sk_u32 *namelen, int flags, void **fpp)
{
    int e, nfd = -1;
    struct sk_file *f = NULL;

    SK_VIOL_IF(flags != 1);                                     /* ACCEPT4_INHERIT */
    if (fpp != NULL)
        *fpp = NULL;
    e = sk_accept_common(sk_proc_of(td), fd, 1, 0, fpp != NULL ? &f : NULL, &nfd);
    if (e != 0)
        return e;
    if (name != NULL)
        *name = NULL;
    if (namelen != NULL)
        *namelen = 0;
    if (fpp != NULL)
        *fpp = f;
    sk_retval(td, (sk_u64)(unsigned)nfd);
    return 0;
}

static int sk_r_kern_connectat(void *td, int dirfd, int fd, void *sa)
{
    struct sk_file *f;
    char name[108];
    int e = 0;
    struct sk_dir *d;
    struct sk_proc *p = sk_proc_of(td);

    e = sk_sun_name(sa, name, sizeof(name));
    if (e != 0)
        return e;
    SK_LOCK();
    f = sk_fd_lookup(p, fd);
    d = f != NULL ? sk_dir_of(p, dirfd, &e) : NULL;
    if (f == NULL)
        e = SKE_BADF;
    else if (d != NULL)
        e = sk_so_connect((struct sk_so *)(uintptr_t)F_DATA(f), d, name);
    SK_UNLOCK();
    return e;
}
static int sk_r_kern_bindat(void *td, int dirfd, int fd, void *sa)
{
    struct sk_file *f;
    char name[108];
    int e = 0, i;
    struct sk_dir *d;
    struct sk_proc *p = sk_proc_of(td);

    e = sk_sun_name(sa, name, sizeof(name));
    if (e != 0)
        return e;
    SK_LOCK();
    f = sk_fd_lookup(p, fd);
    d = f != NULL ? sk_dir_of(p, dirfd, &e) : NULL;
    if (f == NULL) {
        e = SKE_BADF;
    } else if (d != NULL) {
        struct sk_so *so = (struct sk_so *)(uintptr_t)F_DATA(f);

        if (sk_dir_find(d, name) >= 0) {
            e = SKE_ADDRINUSE;
        } else {
            for (i = 0; i < 16 && d->so[i] != NULL; i++)
                ;
            if (i == 16) {
                e = SKE_NOMEM;
            } else {
                d->so[i] = so;
                snprintf(d->name[i], sizeof(d->name[i]), "%s", name);
                so->dir = d;
                so->state = 1;
            }
        }
    }
    SK_UNLOCK();
    return e;
}

/* ---- socket options ---- */
struct sk_sockopt { sk_u32 dir, level, name, pad; sk_u64 val, valsize, td; };
static int sk_r_sosetopt(void *sov, void *soptv, void *td)
{
    struct sk_so *so = sov;
    struct sk_sockopt *s = soptv;
    const unsigned char *v = (const unsigned char *)(uintptr_t)s->val;
    int x;

    (void)td;
    SK_VIOL_IF(s->dir != 1);
    SK_VIOL_IF(s->td != 0);                                     /* every core caller passes UIO_SYSSPACE: val is a kernel pointer */
    if (s->level != 0xffff)
        return SKE_NOPROTOOPT;
    SK_LOCK();
    switch (s->name) {
    case 0x1001:                                                /* SO_SNDBUF */
    case 0x1002:                                                /* SO_RCVBUF */
        if (s->valsize != 4) {
            SK_UNLOCK();
            return SKE_INVAL;
        }
        memcpy(&x, v, 4);
        if (x <= 0) {
            SK_UNLOCK();
            return SKE_INVAL;
        }
        if (s->name == 0x1001)
            so->snd_cap = (size_t)x;
        else
            so->rcv_cap = (size_t)x;
        break;
    case 0x1005:                                                /* SO_SNDTIMEO */
    case 0x1006: {                                              /* SO_RCVTIMEO: struct timeval (amd64) */
        long long sec, usec;

        if (s->valsize != 16) {
            SK_UNLOCK();
            return SKE_INVAL;
        }
        memcpy(&sec, v, 8);
        memcpy(&usec, v + 8, 8);
        if (s->name == 0x1005)
            so->sndtimeo_ms = (long)(sec * 1000 + usec / 1000);
        else
            so->rcvtimeo_ms = (long)(sec * 1000 + usec / 1000);
        break;
    }
    case 0x800:                                                 /* SO_NOSIGPIPE */
        memcpy(&x, v, 4);
        if (x)
            SO_OPTIONS(so) |= 0x800;
        else
            SO_OPTIONS(so) &= ~0x800u;
        break;
    default:
        SK_UNLOCK();
        return SKE_NOPROTOOPT;
    }
    SK_UNLOCK();
    return 0;
}
static int sk_r_sogetopt(void *sov, void *soptv)
{
    struct sk_so *so = sov;
    struct sk_sockopt *s = soptv;
    int x;

    SK_VIOL_IF(s->dir != 0);
    SK_VIOL_IF(s->td != 0);
    if (s->level != 0xffff)
        return SKE_NOPROTOOPT;
    switch (s->name) {
    case 0x1008: x = 1; break;                                  /* SO_TYPE: SOCK_STREAM */
    case 0x1001: x = (int)so->snd_cap; break;
    case 0x1002: x = (int)so->rcv_cap; break;
    case 0x800: x = (SO_OPTIONS(so) & 0x800) != 0; break;
    default: return SKE_NOPROTOOPT;
    }
    if (s->valsize >= 4 && s->val != 0) {
        memcpy((void *)(uintptr_t)s->val, &x, 4);
        s->valsize = 4;
    }
    return 0;
}

/* ---- shutdown / send / receive ---- */
static int sk_r_soshutdown(void *sov, int how)
{
    struct sk_so *so = sov;

    SK_LOCK();
    if (so->state != 3) {
        SK_UNLOCK();
        return SKE_NOTCONN;
    }
    if (how == 0 || how == 2) {
        so->shut_rd = 1;
        if (so->peer != NULL)
            sk_wq_add(so->peer, 2);
        sk_wq_add(so, 1);
    }
    if (how == 1 || how == 2) {
        so->shut_wr = 1;
        if (so->peer != NULL) {
            so->peer->peer_closed = 1;
            sk_wq_add(so->peer, 1);
        }
    }
    SK_UNLOCK();
    return 0;
}

static long sk_gather(void *uio, long limit, unsigned char **out)
{
    struct sk_iov *iov = (struct sk_iov *)(uintptr_t)P64(uio, 0);
    int n = (int)P64(uio, 8), i;
    size_t total = (size_t)P64(uio, 0x18), pos = 0;
    unsigned char *b;

    SK_VIOL_IF(P32(uio, 0x20) != 1);                            /* UIO_SYSSPACE: a kernel thread has no user buffers */
    SK_VIOL_IF(P32(uio, 0x24) != 1);                            /* uio_rw = UIO_WRITE */
    if (total > (size_t)limit)
        total = (size_t)limit;
    b = malloc(total + 1);
    for (i = 0; i < n && pos < total; i++) {                    /* uiomove: the uio and its iovecs move past what was taken */
        size_t k = iov[i].len < total - pos ? iov[i].len : total - pos;

        memcpy(b + pos, iov[i].base, k);
        pos += k;
        iov[i].base = (char *)iov[i].base + k;
        iov[i].len -= k;
        if (iov[i].len == 0) {
            P64(uio, 0) = (sk_u64)(uintptr_t)&iov[i + 1];
            P64(uio, 8) -= 1;
        }
    }
    P64(uio, 0x18) -= (sk_u64)pos;
    *out = b;
    return (long)pos;
}
static int sk_r_sosend(void *sov, void *to, void *uio, void *top, void *control, int flags, void *td)
{
    struct sk_so *so = sov;
    unsigned char *buf = NULL;
    long total, sent = 0;
    struct sk_file **files = NULL;
    int nfiles = 0, e = 0, first = 1;
    int dontwait = (flags & 0x80) != 0;

    struct sk_chain *chain = top;

    /* the core hands over a chain it built (sosend's own allocation may sleep): never a uio */
    SK_VIOL_IF(to != NULL || top == NULL || uio != NULL || td != sk_curthread());
    buf = chain->data;
    total = chain->len;
    free(chain);
    __atomic_sub_fetch(&sk_mbufs_live, 1, __ATOMIC_RELAXED);
    SK_LOCK();
    if (control != NULL) {
        e = sk_internalize(sk_proc_of(td), control, &files, &nfiles);
        if (e != 0) {
            SK_UNLOCK();
            sk_m_freem(control);
            free(buf);
            return e;
        }
    }
    while (sent < total || (total == 0 && first && nfiles != 0)) {
        long n = sk_so_send(so, buf + sent, (size_t)(total - sent), first ? files : NULL, first ? nfiles : 0, dontwait, 1);

        if (n < 0) {
            e = (int)-n;
            break;
        }
        if (first && nfiles != 0)
            files = NULL, nfiles = 0;                           /* handed to the record */
        first = 0;
        sent += n;
        if (n == 0 && total == 0)
            break;
        if (sent < total && (so->nbio || dontwait)) {
            e = SKE_AGAIN;                                      /* partial: the Sony sosend returns EWOULDBLOCK after moving bytes */
            break;
        }
    }
    if (files != NULL) {                                        /* rights that never reached a record */
        int i;

        for (i = 0; i < nfiles; i++)
            sk_fdrop_locked(files[i]);
        free(files);
    }
    SK_UNLOCK();
    if (control != NULL)
        sk_m_freem(control);
    free(buf);
    return e;
}
static int sk_r_soreceive(void *sov, void **psa, void *uio, void **mp0, void **controlp, int *flagsp)
{
    struct sk_so *so = sov;
    struct sk_iov *iov = (struct sk_iov *)(uintptr_t)P64(uio, 0);
    size_t resid = (size_t)P64(uio, 0x18), pos = 0;
    int nfiles = 0, dontwait = flagsp != NULL && (*flagsp & 0x80) != 0, i, n;
    struct sk_file **files = NULL;
    unsigned char *tmp;
    long r;

    SK_VIOL_IF(psa != NULL || mp0 != NULL);
    SK_VIOL_IF(P32(uio, 0x20) != 1);                            /* a kernel-space receive */
    SK_VIOL_IF(P32(uio, 0x24) != 0);                            /* UIO_READ */
    if (controlp != NULL)
        *controlp = NULL;
    tmp = malloc(resid + 1);
    SK_LOCK();
    r = sk_so_recv(so, tmp, resid, &files, &nfiles, dontwait);
    if (r < 0) {
        SK_UNLOCK();
        free(tmp);
        return (int)-r;
    }
    if (nfiles != 0) {
        if (controlp != NULL) {
            *controlp = sk_externalize(sk_proc_of(P64(uio, 0x28) ? (void *)(uintptr_t)P64(uio, 0x28) : sk_curthread()), files, nfiles);
        } else {
            for (i = 0; i < nfiles; i++)
                sk_fdrop_locked(files[i]);
        }
        free(files);
    }
    SK_UNLOCK();
    n = (int)P64(uio, 8);
    for (i = 0; i < n && pos < (size_t)r; i++) {
        size_t k = iov[i].len < (size_t)r - pos ? iov[i].len : (size_t)r - pos;

        memcpy(iov[i].base, tmp + pos, k);
        pos += k;
    }
    free(tmp);
    P64(uio, 0x18) = (sk_u64)(resid - (size_t)r);
    return 0;
}

static int sk_r_kern_ioctl(void *td, int fd, unsigned long com, void *data)
{
    struct sk_file *f;
    int e = 0;

    SK_LOCK();
    f = sk_fd_lookup(sk_proc_of(td), fd);
    if (f == NULL) {
        SK_UNLOCK();
        return SKE_BADF;
    }
    if (com == 0x8004667eul) {                                  /* FIONBIO */
        int on = *(int *)data;

        if (on)
            F_FLAG(f) |= SK_FNONBLOCK;
        else
            F_FLAG(f) &= ~(sk_u32)SK_FNONBLOCK;
        if (F_TYPE(f) == SK_DTYPE_UNIX || F_TYPE(f) == SK_DTYPE_SOCKET)
            ((struct sk_so *)(uintptr_t)F_DATA(f))->nbio = on != 0;
    } else if (com == 0x4004667ful) {                           /* FIONREAD */
        if (F_TYPE(f) == SK_DTYPE_UNIX || F_TYPE(f) == SK_DTYPE_SOCKET)
            *(int *)data = (int)((struct sk_so *)(uintptr_t)F_DATA(f))->rq_bytes;
        else
            e = SKE_NOTTY;
    } else {
        e = SKE_NOTTY;
    }
    SK_UNLOCK();
    return e;
}

/* ---- socketpair pieces ---- */
static int sk_r_socreate(int domain, void **out, int type, int protocol, void *cred, void *td)
{
    (void)protocol;
    (void)td;
    SK_VIOL_IF(cred != (void *)&sk_cred);
    if (domain != 1)
        return SKE_AFNOSUPPORT;
    if (type != 1)
        return SKE_PROTOTYPE;
    *out = sk_so_new();
    return 0;
}
static int sk_r_soclose(void *so)
{
    SK_LOCK();
    sk_so_destroy(so);
    SK_UNLOCK();
    return 0;
}
static int sk_r_soconnect2(void *a, void *b)
{
    struct sk_so *x = a, *y = b;

    SK_LOCK();
    x->peer = y;
    y->peer = x;
    x->state = y->state = 3;
    SK_UNLOCK();
    return 0;
}
static void sk_r_unp_peercred(void *td, void *c, void *s, void *l)
{
    (void)td;
    (void)s;
    SK_VIOL_IF(c == NULL || c != l);
}

/* read / write dispatchers (sys_readv / sys_writev tails) */
static int sk_r_dofileread(void *td, int fd, void *fp, void *uio, long long off, int flags)
{
    struct sk_file *f = fp;
    int e;
    size_t resid = (size_t)P64(uio, 0x18);

    SK_VIOL_IF(off != -1 || flags != 0);
    SK_VIOL_IF(sk_fd_lookup(sk_proc_of(td), fd) != f);
    P32(uio, 0x24) = 0;
    P64(uio, 0x28) = (sk_u64)(uintptr_t)td;
    if (resid == 0) {
        sk_retval(td, 0);
        return 0;
    }
    if (F_TYPE(f) != SK_DTYPE_UNIX && F_TYPE(f) != SK_DTYPE_SOCKET)
        return SKE_OPNOTSUPP;
    e = sk_r_soreceive((void *)(uintptr_t)F_DATA(f), NULL, uio, NULL, NULL, &(int){ 0 });
    if (e == 0)
        sk_retval(td, resid - (size_t)P64(uio, 0x18));
    return e;
}
static int sk_r_dofilewrite(void *td, int fd, void *fp, void *uio, long long off, int flags)
{
    struct sk_file *f = fp;
    struct sk_chain *chain;
    int e;
    size_t resid = (size_t)P64(uio, 0x18);

    SK_VIOL_IF(off != -1 || flags != 0);
    SK_VIOL_IF(sk_fd_lookup(sk_proc_of(td), fd) != f);
    P32(uio, 0x24) = 1;
    P64(uio, 0x28) = (sk_u64)(uintptr_t)td;
    if (F_TYPE(f) != SK_DTYPE_UNIX && F_TYPE(f) != SK_DTYPE_SOCKET)
        return SKE_OPNOTSUPP;
    chain = calloc(1, sizeof(*chain));
    chain->len = sk_gather(uio, LONG_MAX, &chain->data);
    __atomic_add_fetch(&sk_mbufs_live, 1, __ATOMIC_RELAXED);
    e = sk_r_sosend((void *)(uintptr_t)F_DATA(f), NULL, NULL, chain, NULL, 0, td);
    if (e != 0)
        P64(uio, 0x18) = resid;
    if (e == SKE_PIPE && !(SO_OPTIONS((void *)(uintptr_t)F_DATA(f)) & 0x800))
        __atomic_add_fetch(&sk_sigpipes, 1, __ATOMIC_RELAXED);
    if (e == 0)
        sk_retval(td, resid - (size_t)P64(uio, 0x18));
    return e;
}
static int sk_r_preadv(void *td, int fd, void *uio, long long off)
{
    (void)uio;
    (void)off;
    SK_LOCK();
    {
        struct sk_file *f = sk_fd_lookup(sk_proc_of(td), fd);
        int e = f == NULL ? SKE_BADF : SKE_SPIPE;

        SK_UNLOCK();
        return e;
    }
}
static int sk_r_pwritev(void *td, int fd, void *uio, long long off)
{
    return sk_r_preadv(td, fd, uio, off);
}

/* ---- tdsignal / mutex entries / wakeup ---- */
static void sk_r_tdsignal(void *td, int sig)
{
    struct sk_proc *p = sk_proc_of(td);

    SK_VIOL_IF(!sk_lw_held(p->raw + 0x148));                    /* the adapter holds the process mutex around tdsignal */
    __atomic_add_fetch(&sk_tdsignals, 1, __ATOMIC_RELAXED);
    if (sig == 13)
        __atomic_add_fetch(&sk_sigpipes, 1, __ATOMIC_RELAXED);
}
static void sk_r_mtx_lock(void *w, int opts, const char *file, int line)
{
    SK_VIOL_IF(opts != 0 || file != NULL || line != 0);
    sk_lw_lock(w);
}
static void sk_r_mtx_unlock(void *w, int opts, const char *file, int line)
{
    SK_VIOL_IF(opts != 0 || file != NULL || line != 0);
    sk_lw_unlock(w);
}
static void sk_r_wakeup(void *chan)
{
    (void)chan;
    SK_LOCK();
    SK_UNLOCK();
}
static void sk_soupcall_clear_raw(void *sov, int which)                 /* 0x534cc0: no call, no lock: the caller holds the sockbuf mutex */
{
    struct sk_so *so = sov;

    SK_VIOL_IF(which != 1 && which != 2);
    if (which != 1 && which != 2)
        return;
    SK_VIOL_IF(!sk_lw_held(SB_LOCKW(so, which)));
    SB_FN(so, which) = 0;
    SB_ARG(so, which) = 0;
    SB_FLAGS(so, which) &= (uint16_t)~0x20;
}
static void sk_r_soupcall_clear(void *so, int which) { sk_soupcall_clear_raw(so, which); }
static void sk_r_cap_rights_init(int version, sk_u64 *r, ...)
{
    SK_VIOL_IF(version != 0);
    r[0] = 0x0200000000000000ull;                               /* the empty set cap_rights_init(&r) writes (dis 0x3089fe-0x308a05) */
    r[1] = 0x0400000000000000ull;
}

/* ---- shared memory: shm_open body, ftruncate ---- */
static int sk_r_shm_open_body(void *td, const sk_u64 *a)
{
    struct sk_shmfd *s;
    struct sk_obj *o;
    struct sk_file *f;
    int fd;

    SK_VIOL_IF(a[0] != 1ull || a[1] != 2ull || a[2] != 0x180ull);
    s = calloc(1, sizeof(*s));
    o = calloc(1, sizeof(*o));
    s->obj = o;
    o->shmfd = s;
    P64(s, 8) = (sk_u64)(uintptr_t)o;
    P8(o, 0x9d) = 2;                                            /* OBJT_SWAP */
    f = sk_file_new();
    SK_LOCK();
    F_COUNT(f) = 0;
    F_TYPE(f) = SK_DTYPE_SHM;
    F_FLAG(f) = SK_FREAD | SK_FWRITE;
    F_DATA(f) = (sk_u64)(uintptr_t)s;
    __atomic_add_fetch(&sk_shmfd_live, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&sk_objs_live, 1, __ATOMIC_RELAXED);
    fd = sk_fd_install(sk_proc_of(td), f, 0);
    SK_UNLOCK();
    if (fd < 0)
        return SKE_MFILE;
    sk_retval(td, (sk_u64)(unsigned)fd);
    return 0;
}
static int sk_shm_truncate(struct sk_shmfd *s, long long len)               /* G held: shm_dotruncate */
{
    struct sk_obj *o = s->obj;
    size_t i, keep;

    if ((sk_u64)len == SHM_SIZE(s))
        return 0;
    if ((sk_u64)len < SHM_SIZE(s)) {
        if (SHM_KMAP(s) != 0)
            return SKE_BUSY;                                    /* dis 0x818563: the object cannot shrink while kernel-mapped */
        keep = ((size_t)len + SK_PAGE - 1) / SK_PAGE;
        for (i = keep; i < o->npg; i++)
            if (o->pg[i] != NULL) {
                if (PG_WIRE(o->pg[i]) != 0)
                    SK_VIOL("truncate frees a wired page");
                sk_frame_free(o->pg[i]);
            }
    }
    SHM_SIZE(s) = (sk_u64)len;
    return 0;
}
static int sk_r_ftruncate(void *td, int fd, long long len)
{
    struct sk_file *f;
    int e;

    SK_LOCK();
    f = sk_fd_lookup(sk_proc_of(td), fd);
    if (f == NULL) {
        SK_UNLOCK();
        return SKE_BADF;
    }
    if (len < 0 || !(F_FLAG(f) & SK_FWRITE)) {
        SK_UNLOCK();
        return SKE_INVAL;
    }
    if (F_TYPE(f) != SK_DTYPE_SHM) {
        SK_UNLOCK();
        return SKE_INVAL;
    }
    e = sk_shm_truncate((struct sk_shmfd *)(uintptr_t)F_DATA(f), len);
    SK_UNLOCK();
    return e;
}

/* ---- vm / pmap entries used by shm_map ---- */
static struct sk_obj *sk_obj_of_lockaddr(void *a) { return (struct sk_obj *)((unsigned char *)a - 0x18); }
static void sk_r_rw_wlock(void *lock, const char *file, int line)
{
    SK_VIOL_IF(file != NULL || line != 0);
    sk_lw_lock(lock);
}
static void sk_r_rw_wunlock(void *lock, const char *file, int line)
{
    SK_VIOL_IF(file != NULL || line != 0);
    sk_lw_unlock(lock);
}
static void *sk_page_lock_word(struct sk_page *m)
{
    return sk_text + 0x3bdc640ull + ((PG_PHYS(m) >> 21) & 0xff) * 0x40 + 0x18;     /* (pa >> 21) % 256 locks, 0x40 apart: written independently of the adapter's `& 0x3fc0` */
}
static int sk_page_lock_held(struct sk_page *m) { return sk_lw_held(sk_page_lock_word(m)); }
static struct sk_shmfd *sk_shmfd_of_obj(struct sk_obj *o) { return o->shmfd; }

static void *sk_r_page_lookup(void *op, sk_u64 idx)
{
    struct sk_obj *o = op;
    void *m;

    SK_VIOL_IF(!sk_lw_held(o->hdr + 0x18));
    SK_LOCK();
    m = idx < o->npg ? o->pg[idx] : NULL;
    SK_UNLOCK();
    return m;
}
static void *sk_r_page_grab(void *op, sk_u64 idx, int flags)
{
    struct sk_obj *o = op;
    struct sk_page *m;

    SK_VIOL_IF(!sk_lw_held(o->hdr + 0x18));
    SK_VIOL_IF(flags != 0 && flags != 0x8000);                  /* VM_ALLOC_NOWAIT: NULL instead of vm_wait */
    SK_VIOL_IF(SHM_KMAP(sk_shmfd_of_obj(o)) < 1);               /* the shrink is already blocked while pages are taken */
    SK_LOCK();
    m = sk_obj_page(o, idx, 1);
    if (m == NULL) {
        m = sk_frame_alloc(o, idx);
        if (m == NULL) {
            SK_UNLOCK();
            return NULL;
        }
        o->pg[idx] = m;
        PG_VALID(m) = 0;
    }
    if (PG_BUSY(m) != 1)
        SK_VIOL("grab of a page that is busied (%x)", PG_BUSY(m));
    PG_BUSY(m) = 2;
    SK_UNLOCK();
    return m;
}
static int sk_r_haspage(void *op, sk_u64 idx, int *b, int *a)
{
    struct sk_obj *o = op;

    SK_VIOL_IF(!sk_lw_held(o->hdr + 0x18));
    SK_VIOL_IF(b != NULL || a != NULL);
    (void)idx;
    return 0;                                                   /* no swap backing: zero fill */
}
static void sk_r_unswapped(void *mp)
{
    struct sk_page *m = mp;

    SK_VIOL_IF(!sk_lw_held(m->obj->hdr + 0x18));
    SK_VIOL_IF(PG_DIRTY(m) != 0xffffffffu || PG_VALID(m) != 0xffffffffu);
}
static int sk_r_pager_getpages(void *op, void **ma, int count, void *rb, void *ra)
{
    (void)op;
    (void)ma;
    (void)rb;
    (void)ra;
    SK_VIOL("pager getpages called: this model has no swap backing (count %d)", count);
    return SKE_INVAL;
}
static void sk_r_page_zero_inv(void *mp, int setvalid)
{
    struct sk_page *m = mp;

    SK_VIOL_IF(!sk_lw_held(m->obj->hdr + 0x18) || setvalid != 1 || PG_BUSY(m) == 1);
    memset(sk_frame_host(m), 0, SK_PAGE);
    PG_VALID(m) = 0xffffffffu;
}
static void sk_r_page_wire(void *mp)
{
    struct sk_page *m = mp;

    SK_VIOL_IF(!sk_page_lock_held(m));
    SK_VIOL_IF(PG_VALID(m) != 0xffffffffu || PG_BUSY(m) == 1);
    if (PG_WIRE(m) == 0)
        PG_QUEUE(m) = 0xff;
    PG_WIRE(m)++;
    __atomic_add_fetch(&sk_pages_wired, 1, __ATOMIC_RELAXED);
}
static int sk_r_page_unwire(void *mp, int queue)
{
    struct sk_page *m = mp;

    SK_VIOL_IF(!sk_page_lock_held(m));
    SK_VIOL_IF(queue != 0);
    if (PG_WIRE(m) == 0) {
        SK_VIOL("unwire of an unwired page (frame %d)", m->frame);
        return 0;
    }
    SK_VIOL_IF(SHM_KMAP(sk_shmfd_of_obj(m->obj)) < 1);          /* the shrink block outlives the wiring */
    if (PG_WIRE(m) - 1 < m->mapcount)
        SK_VIOL("unwire of a page that is still mapped (wire %u, mapped %u)", PG_WIRE(m), m->mapcount);
    PG_WIRE(m)--;
    __atomic_sub_fetch(&sk_pages_wired, 1, __ATOMIC_RELAXED);
    if (PG_WIRE(m) != 0)
        return 0;
    PG_QUEUE(m) = (uint8_t)queue;
    return 1;
}
static void sk_r_page_free(void *mp)
{
    struct sk_page *m = mp;

    SK_VIOL_IF(!sk_page_lock_held(m) || PG_BUSY(m) == 1 || PG_WIRE(m) != 0);
    SK_LOCK();
    sk_frame_free(m);
    SK_UNLOCK();
}
static void sk_r_page_xunbusy(void *mp)
{
    struct sk_page *m = mp;

    SK_VIOL_IF(PG_BUSY(m) != (2u | 4u));
    PG_BUSY(m) = 1;
}
static sk_u64 sk_r_kva_alloc(sk_u64 size)
{
    void *p;
    sk_u64 a;

    SK_VIOL_IF(size == 0 || (size & (SK_PAGE - 1)) != 0);
    p = mmap(NULL, size + SK_PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        return 0;
    a = ((sk_u64)(uintptr_t)p + SK_PAGE - 1) & ~(SK_PAGE - 1);
    SK_LOCK();
    if (sk_kva_n < 8192) {
        sk_kva[sk_kva_n].va = a;
        sk_kva[sk_kva_n].size = size;
        sk_kva[sk_kva_n].live = 1;
        sk_kva_n++;
    }
    SK_UNLOCK();
    __atomic_add_fetch(&sk_kva_live, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&sk_kva_total, 1, __ATOMIC_RELAXED);
    return a;
}
static void sk_r_kva_free(sk_u64 va, sk_u64 size)
{
    int i, found = 0;

    SK_LOCK();
    for (i = 0; i < sk_kva_n; i++)
        if (sk_kva[i].live && sk_kva[i].va == va) {
            if (sk_kva[i].size != size)
                SK_VIOL("kva_free(%llx, %llx) but %llx were allocated", (unsigned long long)va, (unsigned long long)size, (unsigned long long)sk_kva[i].size);
            sk_kva[i].live = 0;
            found = 1;
            break;
        }
    SK_UNLOCK();
    if (!found) {
        SK_VIOL("kva_free of %llx: never allocated / freed twice", (unsigned long long)va);
        return;
    }
    {
        sk_u64 g;

        SK_LOCK();
        for (g = va; g < va + size; g += SK_PAGE)
            if (sk_kmap_get(g) != NULL)
                SK_VIOL("kva_free of a window with a mapped group at %llx", (unsigned long long)g);
        SK_UNLOCK();
    }
    munmap((void *)(uintptr_t)va, size);
    __atomic_sub_fetch(&sk_kva_live, 1, __ATOMIC_RELAXED);
}
static void sk_r_pmap_qenter(sk_u64 va, void **ma, int count)
{
    int i;

    SK_VIOL_IF((va & (SK_PAGE - 1)) != 0 || count < 1 || count > 32);
    SK_VIOL_IF(sk_lw_held(((struct sk_page *)ma[0])->obj->hdr + 0x18));          /* not under the object lock (dis 0x5609a2, 0x5609b3) */
    for (i = 0; i < count; i++) {
        struct sk_page *m = ma[i];
        sk_u64 g = va + (sk_u64)i * SK_PAGE;

        SK_VIOL_IF(PG_WIRE(m) == 0 || PG_VALID(m) != 0xffffffffu || PG_DIRTY(m) != 0xffffffffu || PG_BUSY(m) != 1);   /* wired, valid, dirty, unbusied before it is mapped */
        SK_VIOL_IF(SHM_KMAP(sk_shmfd_of_obj(m->obj)) < 1);
        SK_LOCK();
        if (sk_kmap_get(g) != NULL)
            SK_VIOL("qenter over a mapped group %llx", (unsigned long long)g);
        sk_kmap_put(g, m);
        m->mapcount++;
        SK_UNLOCK();
        if (mmap((void *)(uintptr_t)g, SK_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, sk_memfd, (off_t)((sk_u64)m->frame * SK_PAGE)) == MAP_FAILED)
            abort();
        __atomic_add_fetch(&sk_qenter_groups, 1, __ATOMIC_RELAXED);
    }
}
static void sk_r_pmap_qremove(sk_u64 va, int count)
{
    int i;

    SK_VIOL_IF((va & (SK_PAGE - 1)) != 0 || count < 1);
    for (i = 0; i < count; i++) {
        sk_u64 g = va + (sk_u64)i * SK_PAGE;
        struct sk_page *m;

        SK_LOCK();
        m = sk_kmap_get(g);
        if (m != NULL) {
            m->mapcount--;
            sk_kmap_del(g);
            __atomic_sub_fetch(&sk_qenter_groups, 1, __ATOMIC_RELAXED);
        }
        SK_UNLOCK();
        if (mmap((void *)(uintptr_t)g, SK_PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
            abort();
    }
}
static long sk_kextract_unmapped;
static sk_u64 sk_r_pmap_kextract(sk_u64 va)
{
    struct sk_page *m;

    SK_LOCK();
    m = sk_kmap_get(va & ~(SK_PAGE - 1));
    SK_UNLOCK();
    if (m == NULL) {
        __atomic_add_fetch(&sk_kextract_unmapped, 1, __ATOMIC_RELAXED);
        return 0;                                               /* the real one answers garbage: the core may only ask for what it mapped */
    }
    return PG_PHYS(m) | (va & (SK_PAGE - 1));
}
static void *sk_r_phys_to_vm_page(sk_u64 pa)
{
    sk_u64 fr;

    if (pa < SK_PA_BASE)
        return NULL;
    fr = (pa - SK_PA_BASE) / SK_PAGE;
    return fr < (sk_u64)sk_frames_used ? sk_frames[fr] : NULL;   /* the four 4 KiB pages of a 16 KiB group answer the same descriptor */
}

/* ---- kqueue ---- */
static int sk_r_kqueue_body(void *td, const sk_u64 *a)
{
    struct sk_kq *kq;
    struct sk_file *f;
    int fd, k;

    (void)a;
    kq = calloc(1, sizeof(*kq));
    P32(kq, 0x20) = 1;                                          /* kq_refcnt starts at 1 */
    f = sk_file_new();
    SK_LOCK();
    F_COUNT(f) = 0;
    F_TYPE(f) = SK_DTYPE_KQUEUE;
    F_FLAG(f) = SK_FREAD | SK_FWRITE;
    F_DATA(f) = (sk_u64)(uintptr_t)kq;
    __atomic_add_fetch(&sk_kq_live, 1, __ATOMIC_RELAXED);
    for (k = 0; k < 64 && sk_kqs[k] != NULL; k++)
        ;
    if (k < 64)
        sk_kqs[k] = kq;
    fd = sk_fd_install(sk_proc_of(td), f, 0);
    SK_UNLOCK();
    if (fd < 0)
        return SKE_MFILE;
    sk_retval(td, (sk_u64)(unsigned)fd);
    return 0;
}
struct sk_kev { sk_u64 ident; short filter; uint16_t flags; sk_u32 fflags; long long data; sk_u64 udata; };
static int sk_r_kqueue_register(void *kqv, void *kevv, void *td, int waitok)
{
    struct sk_kq *kq = kqv;
    struct sk_kev *kev = kevv;
    struct sk_knote *kn;
    struct sk_proc *p = sk_proc_of(td);
    int e = 0;

    SK_VIOL_IF(waitok != 1);
    SK_VIOL_IF(P32(kq, 0x20) < 2);                              /* acquired (referenced) by the caller */
    SK_VIOL_IF(sk_lw_held(kq->hdr + 0x18));                     /* registered with the kqueue lock released */
    SK_LOCK();
    for (kn = kq->kn; kn != NULL; kn = kn->next)
        if (kn->filter == kev->filter && kn->ident == kev->ident)
            break;
    if (kev->flags & 0x2) {                                     /* EV_DELETE */
        if (kn == NULL)
            e = SKE_NOENT;
        else
            sk_kq_knote_drop(kq, kn);
    } else if (kev->flags & 0x1) {                              /* EV_ADD */
        if (kev->filter == -1) {
            struct sk_file *f = sk_fd_lookup(p, (int)kev->ident);

            if (f == NULL)
                e = SKE_BADF;
            else if (F_TYPE(f) != SK_DTYPE_UNIX && F_TYPE(f) != SK_DTYPE_SOCKET)
                e = SKE_INVAL;
            else {
                if (kn != NULL)
                    sk_kq_knote_drop(kq, kn);
                kn = calloc(1, sizeof(*kn));
                kn->filter = -1;
                kn->ident = kev->ident;
                kn->flags = kev->flags;
                kn->udata = kev->udata;
                kn->proc = p;
                kn->fp = f;
                sk_fhold_locked(f);
                kn->next = kq->kn;
                kq->kn = kn;
                __atomic_add_fetch(&sk_knotes_live, 1, __ATOMIC_RELAXED);
                pthread_cond_broadcast(&Gcv);
            }
        } else if (kev->filter == -11) {
            if (kn == NULL) {
                kn = calloc(1, sizeof(*kn));
                kn->filter = -11;
                kn->ident = kev->ident;
                kn->flags = kev->flags;
                kn->udata = kev->udata;
                kn->proc = p;
                kn->next = kq->kn;
                kq->kn = kn;
                __atomic_add_fetch(&sk_knotes_live, 1, __ATOMIC_RELAXED);
            }
        } else {
            e = SKE_INVAL;
        }
    } else if (kev->filter == -11 && kn != NULL && (kev->fflags & 0x01000000u)) {      /* NOTE_TRIGGER */
        kn->triggered = 1;
        pthread_cond_broadcast(&Gcv);
    } else {
        e = SKE_INVAL;
    }
    SK_UNLOCK();
    return e;
}
static int sk_r_kqueue_scan(void *kqv, int maxev, void *opsv, const void *tsp, void *keva, void *td)
{
    struct sk_kq *kq = kqv;
    struct { sk_u64 arg, k_copyout, k_copyin; } *ops = opsv;
    struct sk_kev *k = keva;
    const long long *ts = tsp;
    long long deadline = -1;
    int n = 0;
    sk_u64 d, rot;

    SK_VIOL_IF(P32(kq, 0x20) < 2 || sk_lw_held(kq->hdr + 0x18));
    SK_VIOL_IF(maxev < 1 || maxev > 7);
    d = ops->k_copyout - (SK_TEXT + 0x2b7670ull);
    rot = (d >> 3) | (d << 61);
    SK_VIOL_IF(rot >= 0xa5);                                    /* the CFI range check of kevent_copyout's thunk */
    SK_VIOL_IF(ops->arg == 0 || ((sk_u64 *)(uintptr_t)ops->arg)[3] < 0x800000000000ull);       /* kernel-only destination: copyout must fault */
    if (ts != NULL)
        deadline = sk_now_ms() + ts[0] * 1000 + ts[1] / 1000000;
    SK_LOCK();
    for (;;) {
        struct sk_knote *kn, *nx;

        for (kn = kq->kn; kn != NULL && n < maxev; kn = nx) {
            long data;
            unsigned evf;

            nx = kn->next;
            if (sk_kn_ready(kn, &data, &evf)) {
                memset(&k[n], 0, sizeof(k[n]));
                k[n].ident = kn->ident;
                k[n].filter = (short)kn->filter;
                k[n].flags = (uint16_t)(kn->flags | evf);
                k[n].data = data;
                k[n].udata = kn->udata;
                n++;
                if (kn->filter == -11 && (kn->flags & 0x20))
                    kn->triggered = 0;                          /* EV_CLEAR */
                if (kn->flags & 0x10)
                    sk_kq_knote_drop(kq, kn);                   /* EV_ONESHOT */
            }
        }
        if (n > 0)
            break;
        if (deadline >= 0 && sk_now_ms() >= deadline)
            break;
        sk_wait(deadline);
    }
    SK_UNLOCK();
    sk_retval(td, (sk_u64)n);
    return n > 0 ? SKE_FAULT : 0;                               /* kevent_copyout's copyout of a kernel address fails: the events stay in the staging array */
}

static void sk_r_nanouptime(void *out)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    P64(out, 0) = (sk_u64)now.tv_sec;
    P64(out, 8) = (sk_u64)now.tv_nsec;
}
static void sk_r_nanotime(void *out)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    P64(out, 0) = (sk_u64)now.tv_sec;
    P64(out, 8) = (sk_u64)now.tv_nsec;
}

/* The priority hook (ps5_pri.c kthread_demote) lowers each core kthread as it starts, on the thread itself: the thread lock has nobody to exclude here. */
static void sk_r_thread_lock(void *td, int opts, const char *file, int line) { (void)opts; (void)file; (void)line; SK_VIOL_IF(td != sk_curthread()); }
static void sk_r_mtx_unlock_spin(void *lockword, int opts, const char *file, int line) { (void)lockword; (void)opts; (void)file; (void)line; }
static void sk_r_sched_prio(void *td, unsigned prio)
{
    SK_VIOL_IF(td != sk_curthread());
    P16(td, 0x3c2) = P16(td, 0x3c4) = (unsigned short)prio;     /* td_base_pri, td_priority */
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- registration */
struct sk_entry { sk_u64 off; void *fn; const char *name; };
static const struct sk_entry sk_entries[] = {
    { 0x749750, sk_r_fget, "fget" },
    { 0x749240, sk_r_fdrop, "fdrop" },
    { 0x746b00, sk_r_fdrop_last, "fdrop_last(_fdrop)" },
    { 0x7476a0, sk_r_close, "kern_close" },
    { 0x748140, sk_r_finstall, "finstall" },
    { 0x7482b0, sk_r_falloc, "falloc" },
    { 0x749440, sk_r_fdclose, "fdclose" },
    { 0x749730, sk_r_finit, "finit" },
    { 0x5556b0, sk_r_getsock, "getsock" },
    { 0x5557f0, sk_r_socket_body, "socket_body" },
    { 0x5566f0, sk_r_listen_body, "listen_body" },
    { 0x5567c0, sk_r_accept4, "accept4" },
    { 0x557240, sk_r_kern_connectat, "kern_connectat" },
    { 0x556500, sk_r_kern_bindat, "kern_bindat" },
    { 0x532790, sk_r_sosetopt, "sosetopt" },
    { 0x533780, sk_r_sogetopt, "sogetopt" },
    { 0x5324c0, sk_r_soshutdown, "soshutdown" },
    { 0x530ac0, sk_r_sosend, "sosend" },
    { 0x532430, sk_r_soreceive, "soreceive" },
    { 0x514690, sk_r_kern_ioctl, "kern_ioctl" },
    { 0x52e500, sk_r_socreate, "socreate" },
    { 0x52f6f0, sk_r_soclose, "soclose" },
    { 0x52ffa0, sk_r_soconnect2, "soconnect2" },
    { 0x98e3b0, sk_r_unp_peercred, "unp_peercred" },
    { 0x513a10, sk_r_dofileread, "dofileread" },
    { 0x514030, sk_r_dofilewrite, "dofilewrite" },
    { 0x513830, sk_r_preadv, "kern_preadv" },
    { 0x513e50, sk_r_pwritev, "kern_pwritev" },
    { 0x5877a0, sk_r_tdsignal, "tdsignal" },
    { 0x4eec40, sk_r_mtx_lock, "mtx_lock" },
    { 0x4ef1d0, sk_r_mtx_unlock, "mtx_unlock" },
    { 0x4efaf0, sk_r_thread_lock, "thread_lock_flags" },
    { 0x4ef760, sk_r_mtx_unlock_spin, "mtx_unlock_spin_flags" },
    { 0x6d0610, sk_r_sched_prio, "sched_prio" },
    { 0xc02780, sk_r_wakeup, "wakeup" },
    { 0xacd080, sk_r_nanotime, "nanotime" },
    { 0xaccdb0, sk_r_nanouptime, "nanouptime" },
    { 0x534cc0, sk_r_soupcall_clear, "soupcall_clear" },
    { 0x4689c0, sk_m_freem, "m_freem" },
    { 0x4683d0, sk_m_get2, "m_get2" },
    { 0xa1be00, sk_m_uiotombuf, "m_uiotombuf" },
    { 0x3089c0, sk_r_cap_rights_init, "cap_rights_init_" },
    { 0x514330, sk_r_ftruncate, "kern_ftruncate" },
    { 0x818ea0, sk_r_shm_open_body, "shm_open_body" },
    { 0x7ecec0, sk_r_rw_wlock, "rw_wlock" },
    { 0x7ed6d0, sk_r_rw_wunlock, "rw_wunlock" },
    { 0xb81750, sk_r_page_lookup, "vm_page_lookup" },
    { 0xb851f0, sk_r_page_grab, "vm_page_grab" },
    { 0xb849e0, sk_r_page_wire, "vm_page_wire" },
    { 0xb84a30, sk_r_page_unwire, "vm_page_unwire" },
    { 0xb812d0, sk_r_page_free, "vm_page_free" },
    { 0xb80e60, sk_r_page_xunbusy, "vm_page_xunbusy_slow" },
    { 0xb85760, sk_r_page_zero_inv, "vm_page_zero_invalid" },
    { 0x49bcb0, sk_r_pager_getpages, "vm_pager_get_pages" },
    { 0x52a8b0, sk_r_kva_alloc, "kva_alloc" },
    { 0x52a910, sk_r_kva_free, "kva_free" },
    { 0x8e3da0, sk_r_pmap_qenter, "pmap_qenter(raw)" },
    { 0x8e3ed0, sk_r_pmap_qremove, "pmap_qremove(raw)" },
    { 0x8e3450, sk_r_pmap_kextract, "pmap_kextract" },
    { 0x6346a0, sk_r_phys_to_vm_page, "PHYS_TO_VM_PAGE" },
    { 0x3612b0, sk_r_kqueue_body, "kqueue_body" },
    { 0x3608f0, sk_r_kqueue_register, "kqueue_register" },
    { 0x363db0, sk_r_kqueue_scan, "kqueue_scan" },
};

static void sk_kernel_init(void)
{
    unsigned i;
    pthread_condattr_t ca;

    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&Gcv, &ca);
    sk_text_init();
    for (i = 0; i < sizeof(sk_entries) / sizeof(sk_entries[0]); i++)
        sk_stub(sk_entries[i].off, sk_entries[i].fn, sk_entries[i].name);
    /* data: socket fileops table (address only), pager ops table, page locks */
    sk_map_pages(0x1a96688ull, 0x100, PROT_READ | PROT_WRITE);
    sk_map_pages(0x1aa04f0ull, 0x100, PROT_READ | PROT_WRITE);
    sk_map_pages(0x3bdc640ull, 0x4100, PROT_READ | PROT_WRITE);
    /* The real host RAM allocator guards KVA growth by walking kernel_pmap
     * +0x20.  Supply a mapped, empty PML4 rather than disabling that walk. */
    sk_map_pages(0x39b0ef8ull, 0x100, PROT_READ | PROT_WRITE);
    P64(sk_text + 0x39b0ef8ull, 0x20) = (sk_u64)(uintptr_t)sk_kernel_pml4;
    {   /* the i386 entries (ps5_ad_gdt / ps5_ad_ldt) bind only over their prologue bytes, and k_LDT_MAX reads max_ldt_segment (0x1aa2018): same bytes as tests/ps5_shim_host.c */
        static const unsigned char gp[14] = { 0x65, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0x48, 0x39, 0xf8, 0x74, 0x01 };
        static const unsigned char lap[8] = { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56 }, lsp[8] = { 0x55, 0x48, 0x89, 0xe5, 0x48, 0x8b, 0x47, 0x08 };

        sk_map_pages(0x4b8000ull, 0x2000, PROT_READ | PROT_WRITE);
        memcpy(sk_text + 0x4b8cf0ull, gp, sizeof(gp));
        memcpy(sk_text + 0x4b8c80ull, gp, sizeof(gp));
        memcpy(sk_text + 0x4b9390ull, lap, sizeof(lap));
        memcpy(sk_text + 0x4b9620ull, lsp, sizeof(lsp));
        sk_map_pages(0x1aa2000ull, 0x1000, PROT_READ | PROT_WRITE);
        PI32(sk_text + 0x1aa2000ull, 0x18) = 1024;
    }
    sk_cfi_thunk(0x2ac9e0ull, sk_r_haspage, "pgo_haspage");                 /* first of the 14 pgo_haspage thunks */
    sk_cfi_thunk(0x2b8120ull, sk_r_unswapped, "pgo_pageunswapped");          /* first of the 0x88a thunks */
    sk_pagerops.haspage = SK_TEXT + 0x2ac9e0ull;
    sk_pagerops.unswapped = SK_TEXT + 0x2b8120ull;
    P64(sk_text + 0x1aa04f0ull, 2 * 8) = (sk_u64)(uintptr_t)&sk_pagerops;   /* OBJT_SWAP = 2 */
    sk_map_pages(0x2b7670ull, 0xa5 * 8, PROT_READ);                         /* the upcall thunk table (never executed: the wake path reads the handler from the landing) */
    sk_memfd = memfd_create("sony-phys", 0);
    if (sk_memfd < 0 || ftruncate(sk_memfd, (off_t)SK_MAXFRAMES * (off_t)SK_PAGE) != 0)
        abort();
    sk_dmap = mmap(NULL, (size_t)SK_MAXFRAMES * SK_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, sk_memfd, 0);
    if (sk_dmap == MAP_FAILED)
        abort();
    sk_proc_ctl.name = "controller";
    sk_proc_lkl.name = "lkl";
    sk_proc_srv.name = "server";
    sk_proc_srv2.name = "server2";
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- test-side "FreeBSD process" API (the mock server) */
/* a directory descriptor in `p` (the controller hands it to the bridge / the GPU) */
static int sk_mkdir_fd(struct sk_proc *p, struct sk_dir **dout)
{
    struct sk_dir *d = sk_dir_new();
    struct sk_file *f = sk_file_new();
    int fd;

    SK_LOCK();
    F_COUNT(f) = 0;
    F_TYPE(f) = SK_DTYPE_VNODE;
    F_FLAG(f) = SK_FREAD;
    F_DATA(f) = (sk_u64)(uintptr_t)d;
    fd = sk_fd_install(p, f, 0);
    SK_UNLOCK();
    if (dout != NULL)
        *dout = d;
    return fd;
}
static int sk_srv_close(struct sk_proc *p, int fd)
{
    int e;

    SK_LOCK();
    e = sk_close_fd(p, fd);
    SK_UNLOCK();
    return e;
}
/* listen on `name` in dir `d`; returns the listening fd in p */
static int sk_srv_listen(struct sk_proc *p, struct sk_dir *d, const char *name)
{
    struct sk_so *so = sk_so_new();
    struct sk_file *f = sk_file_new();
    int fd, i;

    SK_LOCK();
    F_COUNT(f) = 0;
    F_TYPE(f) = SK_DTYPE_UNIX;
    F_FLAG(f) = SK_FREAD | SK_FWRITE;
    F_DATA(f) = (sk_u64)(uintptr_t)so;
    so->file = f;
    fd = sk_fd_install(p, f, 0);
    for (i = 0; i < 16 && d->so[i] != NULL; i++)
        ;
    if (i < 16 && sk_dir_find(d, name) < 0) {
        d->so[i] = so;
        snprintf(d->name[i], sizeof(d->name[i]), "%s", name);
        so->dir = d;
        so->state = 2;
        so->backlog = 16;
    } else {
        fd = -1;
    }
    SK_UNLOCK();
    return fd;
}
/* accept with a timeout: the new fd in p, or -errno */
static int sk_srv_accept(struct sk_proc *p, int lfd, long timeout_ms)
{
    int nfd = -1, e = sk_accept_common(p, lfd, 0, timeout_ms, NULL, &nfd);

    return e != 0 ? -e : nfd;
}
/* send data (+ optional descriptors of p) on a connected socket fd, blocking until everything is accepted or `timeout_ms` passes.  0 or -errno. */
static int sk_srv_send(struct sk_proc *p, int fd, const void *data, size_t len, const int *fds, int nfds, long timeout_ms)
{
    struct sk_file *f, **files = NULL;
    size_t sent = 0;
    long long deadline = sk_now_ms() + timeout_ms;
    int i, first = 1;

    SK_LOCK();
    f = sk_fd_lookup(p, fd);
    if (f == NULL || (F_TYPE(f) != SK_DTYPE_UNIX)) {
        SK_UNLOCK();
        return -SKE_BADF;
    }
    if (nfds != 0) {
        files = calloc((size_t)nfds, sizeof(*files));
        for (i = 0; i < nfds; i++) {
            files[i] = sk_fd_lookup(p, fds[i]);
            if (files[i] == NULL) {
                while (i-- > 0)
                    sk_fdrop_locked(files[i]);
                free(files);
                SK_UNLOCK();
                return -SKE_BADF;
            }
            sk_fhold_locked(files[i]);
        }
    }
    while (sent < len || (len == 0 && first)) {
        long n = sk_so_send((struct sk_so *)(uintptr_t)F_DATA(f), (const unsigned char *)data + sent, len - sent, first ? files : NULL, first ? nfds : 0, 1, 0);

        if (n == -SKE_AGAIN) {
            if (sk_now_ms() >= deadline)
                break;
            sk_wq_run();
            sk_wait(deadline);
            continue;
        }
        if (n < 0) {
            SK_UNLOCK();
            if (first && files != NULL) {
                SK_LOCK();
                for (i = 0; i < nfds; i++)
                    sk_fdrop_locked(files[i]);
                free(files);
                SK_UNLOCK();
            }
            return (int)n;
        }
        if (first && nfds != 0)
            files = NULL;
        first = 0;
        sent += (size_t)n;
        sk_wq_run();
        if (len == 0)
            break;
    }
    if (files != NULL) {
        for (i = 0; i < nfds; i++)
            sk_fdrop_locked(files[i]);
        free(files);
    }
    SK_UNLOCK();
    return sent == len ? 0 : -SKE_AGAIN;
}
/* receive up to cap bytes (one record); installs received descriptors in p (fds, up to maxfds).  Returns bytes, 0 = EOF, or -errno (EAGAIN after timeout_ms). */
static long sk_srv_recv(struct sk_proc *p, int fd, void *buf, size_t cap, int *fds, int maxfds, int *nfdsp, long timeout_ms)
{
    struct sk_file *f, **files = NULL;
    int nf = 0, i;
    long r;
    struct sk_so *so;
    long long deadline = sk_now_ms() + timeout_ms;

    if (nfdsp != NULL)
        *nfdsp = 0;
    SK_LOCK();
    f = sk_fd_lookup(p, fd);
    if (f == NULL || F_TYPE(f) != SK_DTYPE_UNIX) {
        SK_UNLOCK();
        return -SKE_BADF;
    }
    so = (struct sk_so *)(uintptr_t)F_DATA(f);
    for (;;) {
        r = sk_so_recv(so, buf, cap, &files, &nf, 1);
        if (r != -SKE_AGAIN || sk_now_ms() >= deadline)
            break;
        sk_wq_run();
        sk_wait(deadline);
    }
    if (r >= 0 && nf != 0) {
        for (i = 0; i < nf; i++) {
            int nfd = sk_fd_install(p, files[i], 0);

            sk_fdrop_locked(files[i]);
            if (fds != NULL && nfdsp != NULL && i < maxfds)
                fds[(*nfdsp)++] = nfd;
        }
        free(files);
    }
    SK_UNLOCK();
    return r;
}
static struct sk_file *sk_srv_file(struct sk_proc *p, int fd)           /* the file behind a descriptor (no reference; for identity checks) */
{
    struct sk_file *f;

    SK_LOCK();
    f = sk_fd_lookup(p, fd);
    SK_UNLOCK();
    return f;
}
/* the server creates a shared-memory object of `size` bytes (descriptor in p) */
static int sk_srv_shm_create(struct sk_proc *p, size_t size, int rdonly)
{
    sk_u64 a[3] = { 1, 2, 0x180 };
    unsigned char *td = sk_curthread();
    struct sk_proc *save = sk_proc_of(td);
    int fd, e;

    sk_set_proc(p);
    e = sk_r_shm_open_body(td, a);
    fd = (int)P64(td, 0x408);
    if (e == 0) {
        SK_LOCK();
        e = sk_shm_truncate((struct sk_shmfd *)(uintptr_t)F_DATA(p->fds[fd].fp), (long long)size);
        if (rdonly)
            F_FLAG(p->fds[fd].fp) = SK_FREAD;
        SK_UNLOCK();
    }
    sk_set_proc(save);
    return e == 0 ? fd : -e;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------------- audit */
struct sk_audit_s {
    long files, socks, mbufs, shmfd, kq, knotes, frames, wired, kva, qgroups, dirs, kmappings;
    int fds_ctl, fds_lkl, fds_srv, fds_srv2;
};
static void sk_audit(struct sk_audit_s *a)
{
    SK_LOCK();
    a->files = sk_files_live;
    a->socks = sk_socks_live;
    a->mbufs = sk_mbufs_live;
    a->shmfd = sk_shmfd_live;
    a->kq = sk_kq_live;
    a->knotes = sk_knotes_live;
    a->frames = sk_frames_live;
    a->wired = sk_pages_wired;
    a->kva = sk_kva_live;
    a->qgroups = sk_qenter_groups;
    a->dirs = sk_dirs_live;
    a->kmappings = sk_obj_kmappings;
    a->fds_ctl = sk_proc_ctl.nopen;
    a->fds_lkl = sk_proc_lkl.nopen;
    a->fds_srv = sk_proc_srv.nopen;
    a->fds_srv2 = sk_proc_srv2.nopen;
    SK_UNLOCK();
}

#endif /* PS5_SONY_MOCK_H */
