/*
 * ps5_netprobe_host.c - host test of core/target/ps5/ps5_netprobe.c (the console probe of the bridge/device adapters) against a FAKE KERNEL wired into a struct lkl_kimports.
 *
 * The fake models exactly what the probe asks about, with the FreeBSD semantics the adapters promise (docs/ps5_ad/{shmkq,shmmap,fdnet,bridgenet}.md):
 *   - shared-memory objects (size, kmappings, EBUSY on a shrink below a live mapping, exact-entry shm_unmap, two mappings of one object aliasing the same memory: memfd + MAP_SHARED);
 *   - an fd table in the Sony layout (td -> proc +0x48 -> filedesc -> table: u32 nfiles, 0x30-byte entries at +8, the close-on-exec byte at entry + 0x28 = table + fd * 0x30 + 0x30) with
 *     file objects and reference counts (fget / fdrop / close; a double drop or a drop below zero is a violation);
 *   - AF_UNIX stream socketpairs: byte queues, SOCK_NONBLOCK, EOF after the peer closes, EPIPE (+ SIGPIPE in the thread's td_siglist unless SO_NOSIGPIPE / MSG_NOSIGNAL), a receive upcall;
 *   - control mbufs: m_get2, kern_sendit consumes them (SCM_RIGHTS: the message holds a file reference), soreceive EXTERNALIZES the right into a new descriptor of the receiving thread's table
 *     and returns a fresh control chain with the descriptor number (FreeBSD unp_externalize), m_freem;
 *   - a kqueue with oneshot read registrations, an EVFILT_USER wake-up (consumed silently), 0-timeout polls and timed waits on a fake clock.
 * It counts VIOLATIONS of the kernel's rules (wrong td, user-segment uio, blocking read on an empty blocking socket, a wait with no timeout, a file dropped below zero, a shm object freed while
 * mapped, a ring line over the 200-byte limit, ...) and LEAKS (files, descriptors, sockets, mappings, objects, mbufs, kqueues, armed upcalls).
 *
 * Tests: the clean run (result 0, the ordered ring lines, no leak); FAULT INJECTION at every kernel call of the probe (the right result code, the right failing ring line, nothing after it, full
 * cleanup) and the same with a second fault in the release path; behavioural faults of the fake (one per check); missing imports / kabi fields; a rerun.  The ring text of the clean run and of every
 * faulty run is dumped (argv[1]) so tests/ps5_netprobe_host.py can check ps5/expected/netprobe.ring against it.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "ps5_netprobe.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_host.h"
static void bind_golden_table(const char *path)
{
    unsigned char *data;
    long n;
    FILE *file = fopen(path, "rb");
    if (!file || fseek(file, 0, SEEK_END) != 0 || (n = ftell(file)) <= 0 || fseek(file, 0, SEEK_SET) != 0 ||
        (data = malloc((size_t)n)) == NULL || fread(data, 1, (size_t)n, file) != (size_t)n ||
        ps5_fw_bind(data, (ps5_u64)n) != 0) {
        fprintf(stderr, "failed to bind golden firmware table: %s\n", path);
        exit(2);
    }
    free(data);
    fclose(file);
}

struct lkl_keep lkl_keep;
struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
struct lkl_host_operations lkl_core_host_ops;

static int checks, failures, violations;
static char ctx[96];
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d [%s]: %s\n", __FILE__, __LINE__, ctx, #c); } } while (0)
#define CHECK_EQ(a, b) do { unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); checks++; if (_a != _b) { failures++; printf("FAIL %s:%d [%s]: %s == %s (%#llx vs %#llx)\n", __FILE__, __LINE__, ctx, #a, #b, _a, _b); } } while (0)
#define VIOLATE(msg) do { violations++; if (violations < 40) printf("VIOLATION %s:%d [%s]: %s\n", __FILE__, __LINE__, ctx, msg); } while (0)

/* the result codes are the console contract (docs/ps5_ad/netprobe.md): pinned as literals */
_Static_assert(PS5_NETPROBE_OK == 0 && PS5_NETPROBE_IMPORTS == 1 && PS5_NETPROBE_SHM == 2 && PS5_NETPROBE_PAIR == 3 && PS5_NETPROBE_RIGHTS == 4 && PS5_NETPROBE_KQ == 5 &&
               PS5_NETPROBE_UPCALL == 6 && PS5_NETPROBE_RUNG == 100, "result codes");

/* ================================================================== the ring ================================================================== */
static char ring[1 << 16];
static size_t ringlen;

int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(ring + ringlen, sizeof(ring) - ringlen, fmt, ap);
    va_end(ap);
    {   /* the core's lkl_printf formats into a 200-byte buffer (core/host/host_log.c): a longer line is cut.  A kernel pointer prints 4 characters longer than a host one. */
        int np = 0;
        const char *q;

        for (q = fmt; *q; q++)
            if (q[0] == '%' && q[1] == 'p')
                np++;
        if (n > 118)                          /* LKL_LOG_PAYLOAD: a line of at most 118 bytes (newline included) is ONE ring entry, so another thread's line cannot interleave with it */
            VIOLATE("ring line over one ring entry (118 bytes)");
        if (np != 0)
            VIOLATE("the probe prints a pointer (variable across runs)");
    }
    if (n > 0 && ringlen + (size_t)n < sizeof(ring))
        ringlen += (size_t)n;
    return n;
}

static int ring_nlines(void)
{
    int n = 0;
    size_t i;

    for (i = 0; i < ringlen; i++)
        n += ring[i] == '\n';
    return n;
}

#define MAXL 200
static char *rl[MAXL];
static int nrl;
static char ringcopy[1 << 16];

static void ring_split(void)
{
    char *p, *save = NULL;

    memcpy(ringcopy, ring, ringlen);
    ringcopy[ringlen] = 0;
    nrl = 0;
    for (p = strtok_r(ringcopy, "\n", &save); p && nrl < MAXL; p = strtok_r(NULL, "\n", &save))
        rl[nrl++] = p;
}

/* parse "ps5: netprobe <n> <name> <ok|FAIL> ...": 1 when it is a check line */
static int parse_line(const char *l, int *n, char *name, char *st)
{
    char s[16], nm[48];
    int k;

    if (sscanf(l, "ps5: netprobe %d %47s %15s", &k, nm, s) != 3)
        return 0;
    *n = k;
    strcpy(name, nm);
    strcpy(st, s);
    return 1;
}

/* ================================================================== the fake kernel ================================================================== */
#define NFD 64
#define NFILE 64
#define NOBJ 16
#define NSOCK 32
#define NKQ 8
#define NMBUF 16
#define NMAP 16
#define DT_SOCKET 2
#define DT_KQUEUE 5
#define DT_SHM 8
#define EBADF_ 9
#define ENOENT_ 2
#define EIO_ 5
#define ENOMEM_ 12
#define EBUSY_ 16
#define EINVAL_ 22
#define EMFILE_ 24
#define EAGAIN_ 35
#define EPIPE_ 32
#define OBJ_SIZE (16ull * 16384)

struct shmobj { int live, refs, kmappings, memfd; unsigned long long size; };
struct file { void *data; int type, refs, live; };           /* f_data FIRST: kab->file_f_data == 0 */
struct msg { unsigned char d[16]; int len, off; struct file *rights; };
struct sock {
    int live, peer_closed, nonblock, nosigpipe, nq, armed;
    struct sock *peer;
    struct msg q[8];
    int (*fn)(void *so, void *arg, int waitflag);
    void *arg;
};
struct kq { int live, user; struct { int used, fd; unsigned long cookie; } reg[4]; };
struct mbuf { struct mbuf *next; void *nextpkt; unsigned char *data; int len; int live; unsigned char buf[96]; };
struct mapping { int used; struct shmobj *o; void *base; size_t size; };
struct iov_ { void *base; unsigned long len; };

_Static_assert(offsetof(struct mbuf, next) == 0 && offsetof(struct mbuf, data) == 16 && offsetof(struct mbuf, len) == 24, "mbuf offsets of the kabi");

static unsigned char td_raw[0x800] __attribute__((aligned(16)));
static unsigned char proc_raw[0x400] __attribute__((aligned(16)));
static unsigned char fdp_raw[0x100] __attribute__((aligned(16)));
static unsigned char fdt_raw[8 + 0x30 * NFD + 64] __attribute__((aligned(16)));
static struct file files[NFILE];
static struct shmobj objs[NOBJ];
static struct sock socks[NSOCK];
static struct kq kqs[NKQ];
static struct mbuf mbufs[NMBUF];
static struct mapping maps[NMAP];
static void *last_unmapped;
static long long fake_ms, slept;

#define TD ((void *)td_raw)
#define W32(p, off) (*(unsigned *)((unsigned char *)(p) + (off)))
#define W64(p, off) (*(unsigned long long *)((unsigned char *)(p) + (off)))

/* behavioural faults of the fake: one per check of the probe (the expected failing line is in the table of test_bugs) */
enum {
    B_NONE, B_INFO0_SIZE, B_INFO0_RO, B_NO_TRUNC, B_MAP_NO_ALIAS, B_MAP_SAME, B_NO_EBUSY, B_UNMAP_ANYSIZE, B_UNMAP_TWICE, B_KMAP_BOOL, B_SHRINK_STUCK, B_UNMAP_DEAD,
    B_NO_CLOEXEC, B_ONE_CLOEXEC, B_WRITE_SHORT, B_READ_WRONG, B_NO_EOF, B_NO_EPIPE, B_SIGPIPE_QUEUED,
    B_RIGHTS_DROPPED, B_RIGHTS_LEVEL, B_RIGHTS_TWO, B_RIGHTS_NOT_SHM, B_RIGHTS_OTHER_SHM, B_SEND_RETVAL, B_RECV_BYTE, B_CTL_NODATA,
    B_KQ_POLL_EVENT, B_KQ_NO_EVENT, B_KQ_COOKIE, B_KQ_TWO, B_KQ_ERROR, B_KQ_NO_WAKE, B_KQ_WAKE_EVENT, B_KQ_DEL_ENOENT,
    B_UP_NEVER, B_UP_TWICE, B_UP_WAITFLAG, B_UP_ARG, B_UP_NOCLEAR, B_UP_EARLY,
    B_MAP_LAST_ALIAS, B_SHRINK_NOOP, B_RIGHTS_TWO_MBUF, B_RIGHTS_MANY, B_KQ_NODATA, B_UP_SO,
    B_COUNT
};
static int bug;

/* fault injection (a call number over every injectable import call), and a second fault in the release path */
static int inj_at, inj_n, inj2_k, inj2_seen, injected1, close_leaks, unmap_hits, ncalls;
static struct { const char *who; int line; } ilog[1024];

static int INJ(const char *who, int relclass)
{
    int hit = 0;

    inj_n++;
    ncalls++;
    if (inj_n < 1024) {
        ilog[inj_n].who = who;
        ilog[inj_n].line = ring_nlines();
    }
    if (inj_at == inj_n) {
        hit = 1;
        injected1 = 1;
    } else if (injected1 && relclass && inj2_k != 0 && ++inj2_seen == inj2_k) {
        hit = 1;
    }
    return hit;
}

static void need_td(void *td, const char *who)
{
    (void)who;
    if (td != TD)
        VIOLATE("an import was called with a td that is not the probe's own thread");
}

static struct file *falloc_(int type, void *data)
{
    int i;

    for (i = 0; i < NFILE; i++)
        if (!files[i].live) {
            files[i].live = 1;
            files[i].type = type;
            files[i].data = data;
            files[i].refs = 0;
            return &files[i];
        }
    return NULL;
}

static struct file *fdt_file(int fd)
{
    return *(struct file **)(fdt_raw + 8 + 0x30 * fd);
}

static void fdt_set(int fd, struct file *f, int cloexec)
{
    unsigned char *e = fdt_raw + 8 + 0x30 * fd;

    memset(e, 0, 0x30);
    *(struct file **)e = f;
    if (f) {
        e[0x28] = (unsigned char)(cloexec & 1);
        e[0x27] = e[0x29] = (unsigned char)((cloexec & 1) ^ 1);        /* decoys: a read one byte off sees the opposite value */
    }
}

static int fd_install(struct file *f, int cloexec)
{
    int fd;

    for (fd = 3; fd < NFD; fd++)
        if (fdt_file(fd) == NULL) {
            fdt_set(fd, f, cloexec);
            f->refs++;
            return fd;
        }
    return -1;
}

static struct sock *sock_of(struct file *f)
{
    return f && f->type == DT_SOCKET ? (struct sock *)f->data : NULL;
}

static void wake(struct sock *s)
{
    if (!s->armed || !s->fn || bug == B_UP_NEVER)
        return;
    s->fn(bug == B_UP_SO ? (void *)((char *)s + 8) : (void *)s, bug == B_UP_ARG ? (void *)((char *)s->arg + 1) : s->arg, bug == B_UP_WAITFLAG ? 2 : 1);
    if (bug == B_UP_TWICE)
        s->fn(s, s->arg, 1);
}

static void file_unref(struct file *f);

static void sock_destroy(struct sock *s)
{
    int i;
    struct sock *p = s->peer;

    for (i = 0; i < s->nq; i++)
        if (s->q[i].rights)
            file_unref(s->q[i].rights);
    s->nq = 0;
    if (s->armed && bug != B_UP_NOCLEAR)
        VIOLATE("a socket was closed with its upcall still armed (soupcall_clear missing on an exit path)");
    s->live = 0;
    if (p) {
        p->peer = NULL;
        p->peer_closed = 1;
        wake(p);                                  /* EOF wakes the peer's receive upcall */
    }
    s->peer = NULL;
}

static void file_unref(struct file *f)
{
    if (--f->refs < 0) {
        VIOLATE("a file reference dropped below zero (double fdrop / close)");
        f->refs = 0;
        return;
    }
    if (f->refs != 0)
        return;
    f->live = 0;
    if (f->type == DT_SOCKET) {
        sock_destroy((struct sock *)f->data);
    } else if (f->type == DT_KQUEUE) {
        ((struct kq *)f->data)->live = 0;
    } else if (f->type == DT_SHM) {
        struct shmobj *o = (struct shmobj *)f->data;

        if (--o->refs == 0) {
            if (o->kmappings != 0)
                VIOLATE("a shm object freed while it is still mapped (the probe dropped its file before shm_unmap)");
            o->live = 0;
            close(o->memfd);
        }
    }
}

static struct shmobj *obj_new(void)
{
    int i;

    for (i = 0; i < NOBJ; i++)
        if (!objs[i].live) {
            memset(&objs[i], 0, sizeof(objs[i]));
            objs[i].live = 1;
            objs[i].memfd = memfd_create("netprobe", 0);
            return &objs[i];
        }
    return NULL;
}

static struct file *shm_file_new(void)
{
    struct shmobj *o = obj_new();
    struct file *f;

    if (!o)
        return NULL;
    f = falloc_(DT_SHM, o);
    if (!f) {
        o->live = 0;
        close(o->memfd);
        return NULL;
    }
    o->refs = 1;
    return f;
}

static struct mbuf *mbuf_new(void)
{
    int i;

    for (i = 0; i < NMBUF; i++)
        if (!mbufs[i].live) {
            memset(&mbufs[i], 0, sizeof(mbufs[i]));
            mbufs[i].live = 1;
            mbufs[i].data = mbufs[i].buf;
            return &mbufs[i];
        }
    return NULL;
}

static void clock_tick(void)
{
    fake_ms++;
}

/* ---- imports ---- */
static int k_shm_create(void *td, int *fdp)
{
    struct file *f;
    int fd;

    need_td(td, "shm_create");
    if (INJ("shm_create", 0))
        return EMFILE_;
    f = shm_file_new();
    if (!f)
        return ENOMEM_;
    fd = fd_install(f, 1);
    if (fd < 0) {
        file_unref(f);
        return EMFILE_;
    }
    *fdp = fd;
    W64(td, kab->thread_td_retval) = (unsigned long long)fd;
    return 0;
}

static int k_fget(void *td, int fd, const void *rights, void **fpp)
{
    struct file *f;

    need_td(td, "fget");
    (void)rights;
    *fpp = NULL;
    if (INJ("fget", 0))
        return EBADF_;
    if (fd < 0 || fd >= NFD || !(f = fdt_file(fd)))
        return EBADF_;
    f->refs++;
    *fpp = f;
    return 0;
}

static int k_fdrop(void *fp, void *td)
{
    need_td(td, "fdrop");
    ncalls++;                                     /* not injectable: the core ignores its result */
    file_unref((struct file *)fp);
    return 0;
}

static int k_close(void *td, int fd)
{
    struct file *f;

    need_td(td, "kern_close");
    f = (fd >= 0 && fd < NFD) ? fdt_file(fd) : NULL;
    if (INJ("kern_close", 1)) {
        if (f)
            close_leaks++;                        /* the failed close leaves the descriptor (and everything behind it) alive */
        return EIO_;
    }
    if (!f)
        return EBADF_;
    fdt_set(fd, NULL, 0);
    file_unref(f);
    return 0;
}

static int k_shm_file_info(void *fp, unsigned long long *size, unsigned *flags)
{
    struct file *f = fp;
    struct shmobj *o;

    if (INJ("shm_file_info", 0))
        return EIO_;
    if (!f || f->type != DT_SHM)
        return EINVAL_;
    o = f->data;
    *size = o->size + (bug == B_INFO0_SIZE && o->size == 0 ? 7 : 0);
    *flags = bug == B_INFO0_RO ? 0 : 1;
    return 0;
}

static int k_ftruncate(void *td, int fd, long long length)
{
    struct file *f;
    struct shmobj *o;

    need_td(td, "kern_ftruncate");
    if (INJ("kern_ftruncate", 0))
        return EIO_;
    f = (fd >= 0 && fd < NFD) ? fdt_file(fd) : NULL;
    if (!f || f->type != DT_SHM)
        return EBADF_;
    o = f->data;
    if (length < 0)
        return EINVAL_;
    if ((unsigned long long)length < o->size && ((o->kmappings > 0 && bug != B_NO_EBUSY) || bug == B_SHRINK_STUCK))
        return EBUSY_;
    if (bug == B_SHRINK_NOOP && (unsigned long long)length < o->size)
        return 0;                                          /* reports success, keeps the size */
    if (bug == B_NO_TRUNC)
        return 0;
    if ((unsigned long long)length > o->size && ftruncate(o->memfd, length) != 0)
        return ENOMEM_;
    o->size = (unsigned long long)length;
    return 0;
}

static int k_shm_map(void *fp, unsigned long size, long long offset, void **memp)
{
    struct file *f = fp;
    struct shmobj *o;
    int i, nmap = 0;
    void *base;

    if (INJ("shm_map", 0))
        return ENOMEM_;
    if (!f || f->type != DT_SHM || !memp)
        return EINVAL_;
    o = f->data;
    if (offset != 0 || size != OBJ_SIZE || size > o->size)
        VIOLATE("shm_map outside the probe's contract (offset 0, the whole 256 KiB object)");
    for (i = 0; i < NMAP; i++)
        nmap += maps[i].used && maps[i].o == o;
    for (i = 0; i < NMAP && maps[i].used; i++)
        ;
    if (i == NMAP)
        return ENOMEM_;
    if (bug == B_MAP_SAME && nmap == 1) {
        for (nmap = 0; nmap < NMAP; nmap++)
            if (maps[nmap].used && maps[nmap].o == o)
                break;
        base = maps[nmap].base;
    } else if (bug == B_MAP_NO_ALIAS && nmap == 1) {
        base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    } else {
        base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, o->memfd, 0);
        if (bug == B_MAP_LAST_ALIAS && nmap == 1 && base != MAP_FAILED)       /* the last page of the second window shows page 0 */
            mmap((char *)base + size - 16384, 16384, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, o->memfd, 0);
    }
    if (base == MAP_FAILED)
        return ENOMEM_;
    maps[i].used = 1;
    maps[i].o = o;
    maps[i].base = base;
    maps[i].size = size;
    o->kmappings++;
    *memp = base;
    return 0;
}

static int k_shm_unmap(void *fp, void *mem, unsigned long size)
{
    struct file *f = fp;
    int i;

    if (INJ("shm_unmap", 1)) {
        unmap_hits++;
        return EIO_;
    }
    if (bug == B_UNMAP_DEAD)
        return EIO_;
    if (!f || f->type != DT_SHM)
        return EINVAL_;
    for (i = 0; i < NMAP; i++)
        if (maps[i].used && maps[i].o == f->data && maps[i].base == mem && (maps[i].size == size || bug == B_UNMAP_ANYSIZE))
            break;
    if (i == NMAP)
        return (bug == B_UNMAP_TWICE && mem == last_unmapped && size == OBJ_SIZE) ? 0 : EINVAL_;
    last_unmapped = mem;
    maps[i].used = 0;
    if (bug == B_KMAP_BOOL)
        maps[i].o->kmappings = 0;
    else
        maps[i].o->kmappings--;
    munmap(mem, maps[i].size);
    return 0;
}

/* ---- sockets ---- */
static int check_uio(void *td, void *uio, int rw, unsigned long *len, struct iov_ **iov)
{
    unsigned char *u = uio;

    if (*(void **)(u + kab->uio_uio_td) != td || *(int *)(u + kab->uio_uio_segflg) != 1 || *(int *)(u + kab->uio_uio_rw) != rw ||
        *(int *)(u + kab->uio_uio_iovcnt) != 1 || *(long *)(u + kab->uio_uio_resid) < 0) {
        VIOLATE("uio is not a kernel-segment, one-iovec uio of the right direction owned by the probe's thread");
        return 0;
    }
    *iov = *(void **)(u + kab->uio_uio_iov);
    *len = (unsigned long)*(long *)(u + kab->uio_uio_resid);
    if ((*iov)->len != *len)
        VIOLATE("uio_resid differs from the iovec length");
    return 1;
}

static int sock_send(void *td, struct sock *s, const unsigned char *d, int n, int flags, struct file *rights)
{
    struct sock *p = s->peer;
    struct msg *m;

    if (p == NULL) {
        if (rights)
            file_unref(rights);
        if (!s->nosigpipe && !(flags & 0x20000) && bug != B_NO_EPIPE)
            W32(td, kab->thread_td_siglist) |= 1u << 12;
        if (bug == B_SIGPIPE_QUEUED)
            W32(td, kab->thread_td_siglist) |= 1u << 12;
        return bug == B_NO_EPIPE ? 0 : EPIPE_;
    }
    if (p->nq == 8) {
        if (rights)
            file_unref(rights);
        return EAGAIN_;
    }
    m = &p->q[p->nq++];
    memset(m, 0, sizeof(*m));
    memcpy(m->d, d, (size_t)n);
    m->len = n;
    m->rights = rights;
    wake(p);
    return 0;
}

static int k_socketpair(void *td, int domain, int type, int protocol, int *rsv)
{
    struct sock *a = NULL, *b = NULL;
    struct file *fa, *fb;
    int i, fda, fdb;

    need_td(td, "kern_socketpair");
    if (INJ("kern_socketpair", 0))
        return EMFILE_;
    if (domain != 1 || type != (1 | 0x20000000 | 0x10000000) || protocol != 0)
        VIOLATE("kern_socketpair called with other than AF_UNIX, SOCK_STREAM|NONBLOCK|CLOEXEC, 0");
    for (i = 0; i < NSOCK; i++)
        if (!socks[i].live) {
            if (!a)
                a = &socks[i];
            else if (!b)
                b = &socks[i];
        }
    if (!a || !b)
        return ENOMEM_;
    memset(a, 0, sizeof(*a));
    memset(b, 0, sizeof(*b));
    a->live = b->live = 1;
    a->nonblock = b->nonblock = 1;
    a->peer = b;
    b->peer = a;
    fa = falloc_(DT_SOCKET, a);
    fb = falloc_(DT_SOCKET, b);
    fda = fd_install(fa, bug != B_NO_CLOEXEC);
    fdb = fd_install(fb, bug != B_NO_CLOEXEC && bug != B_ONE_CLOEXEC);
    rsv[0] = fda;
    rsv[1] = fdb;
    return 0;
}

static int k_setsockopt(void *td, int s, int level, int name, const void *val, int valseg, unsigned valsize)
{
    struct file *f;

    need_td(td, "kern_setsockopt");
    if (INJ("kern_setsockopt", 0))
        return EIO_;
    f = (s >= 0 && s < NFD) ? fdt_file(s) : NULL;
    if (!sock_of(f))
        return EBADF_;
    if (level != 0xffff || name != 0x800 || valseg != 1 || valsize != 4 || *(const int *)val != 1) {
        VIOLATE("kern_setsockopt is not SO_NOSIGPIPE = 1 with a kernel-segment int");
        return EINVAL_;
    }
    sock_of(f)->nosigpipe = 1;
    return 0;
}

static int k_writev(void *td, int fd, void *uio)
{
    struct file *f;
    struct iov_ *iov;
    unsigned long len;
    int e;

    need_td(td, "kern_writev");
    if (INJ("kern_writev", 0))
        return EIO_;
    f = (fd >= 0 && fd < NFD) ? fdt_file(fd) : NULL;
    if (!sock_of(f))
        return EBADF_;
    if (!check_uio(td, uio, 1, &len, &iov) || len > 16)
        return EINVAL_;
    e = sock_send(td, sock_of(f), iov->base, (int)len, 0, NULL);
    if (e == 0) {
        *(long *)((unsigned char *)uio + kab->uio_uio_resid) = bug == B_WRITE_SHORT ? 1 : 0;
        W64(td, kab->thread_td_retval) = len;
    }
    return e;
}

static int k_readv(void *td, int fd, void *uio)
{
    struct file *f;
    struct sock *s;
    struct iov_ *iov;
    unsigned long len, n;
    struct msg *m;

    need_td(td, "kern_readv");
    if (INJ("kern_readv", 0))
        return EIO_;
    f = (fd >= 0 && fd < NFD) ? fdt_file(fd) : NULL;
    s = sock_of(f);
    if (!s)
        return EBADF_;
    if (!check_uio(td, uio, 0, &len, &iov))
        return EINVAL_;
    if (s->nq == 0) {
        if (s->peer_closed)
            return bug == B_NO_EOF ? EAGAIN_ : 0;        /* EOF: 0 bytes, resid unchanged */
        if (!s->nonblock)
            VIOLATE("a blocking read on an empty blocking socket (would sleep for ever)");
        return EAGAIN_;
    }
    m = &s->q[0];
    n = (unsigned long)(m->len - m->off);
    if (n > len)
        n = len;
    memcpy(iov->base, m->d + m->off, n);
    if (bug == B_READ_WRONG)
        ((unsigned char *)iov->base)[0] ^= 0xff;
    m->off += (int)n;
    if (m->off == m->len) {
        if (m->rights)
            file_unref(m->rights);                       /* a plain read discards the rights */
        memmove(&s->q[0], &s->q[1], sizeof(s->q[0]) * (size_t)(s->nq - 1));
        s->nq--;
    }
    *(long *)((unsigned char *)uio + kab->uio_uio_resid) = (long)(len - n);
    W64(td, kab->thread_td_retval) = n;
    return 0;
}

static void *k_m_get2(int size, int how, short type, int flags)
{
    struct mbuf *m;

    if (INJ("m_get2", 0))
        return NULL;
    if (how != 2 || type != 14 || flags != 0 || size != 24)
        VIOLATE("m_get2 is not (24, M_WAITOK, MT_CONTROL, 0)");
    m = mbuf_new();
    if (m && bug == B_CTL_NODATA)
        m->data = NULL;
    return m;
}

static void k_m_freem(void *p)
{
    struct mbuf *m = p, *next;

    ncalls++;
    for (; m; m = next) {
        next = m->next;
        if (!m->live)
            VIOLATE("m_freem of a free mbuf");
        m->live = 0;
    }
}

struct fb_msghdr { void *name; unsigned namelen, pad0; struct iov_ *iov; int iovlen, pad1; void *control; unsigned controllen; int flags; };

static int k_sendit(void *td, int s, void *msghdr, int flags, void *control, int segflg)
{
    struct fb_msghdr *mh = msghdr;
    struct file *f, *rights = NULL;
    struct mbuf *m = control;
    int e = 0;

    need_td(td, "kern_sendit");
    if (segflg != 1 || flags != (0x80 | 0x20000) || mh->name || mh->iovlen != 1 || mh->iov->len != 1)
        VIOLATE("kern_sendit called with another shape than the core's (UIO_SYSSPACE, DONTWAIT|NOSIGNAL, one iovec of one byte)");
    if (INJ("kern_sendit", 0)) {
        if (m)
            k_m_freem(m);                              /* consumed whatever happens */
        return EIO_;
    }
    f = (s >= 0 && s < NFD) ? fdt_file(s) : NULL;
    if (!sock_of(f)) {
        if (m)
            k_m_freem(m);
        return EBADF_;
    }
    if (m) {
        unsigned clen, lvl;
        int type, rfd;

        if (m->len != 24 || !m->data)
            VIOLATE("the control mbuf is not 24 bytes with data");
        memcpy(&clen, m->data, 4);
        memcpy(&lvl, m->data + 4, 4);
        memcpy(&type, m->data + 8, 4);
        memcpy(&rfd, m->data + 16, 4);
        if (clen != 20 || lvl != 0xffff || type != 1)
            VIOLATE("the control message is not {cmsg_len 20, SOL_SOCKET, SCM_RIGHTS}");
        if (rfd < 0 || rfd >= NFD || !fdt_file(rfd))
            e = EBADF_;
        else if (bug != B_RIGHTS_DROPPED) {
            rights = fdt_file(rfd);
            rights->refs++;                              /* the message holds its own file reference */
        }
        k_m_freem(m);
    }
    if (e == 0)
        e = sock_send(td, sock_of(f), mh->iov->base, 1, flags, rights);
    else if (rights)
        file_unref(rights);
    if (e == 0)
        W64(td, kab->thread_td_retval) = bug == B_SEND_RETVAL ? 0 : 1;
    return e;
}

static int k_soreceive(void *so, void **psa, void *uio, void **mp0, void **controlp, int *flagsp)
{
    struct sock *s = so;
    struct iov_ *iov;
    unsigned long len, n;
    struct msg *m;
    struct mbuf *c;

    if (psa || mp0)
        VIOLATE("soreceive with a sockaddr or mbuf out pointer (the probe passes NULL)");
    if (INJ("soreceive", 0))
        return EIO_;
    if (!check_uio(TD, uio, 0, &len, &iov))
        return EINVAL_;
    if (s->nq == 0) {
        if (s->peer_closed)
            return 0;
        if (!s->nonblock && !(*flagsp & 0x80))
            VIOLATE("a blocking soreceive on an empty socket");
        return EAGAIN_;
    }
    m = &s->q[0];
    n = (unsigned long)(m->len - m->off);
    if (n > len)
        n = len;
    memcpy(iov->base, m->d + m->off, n);
    if (bug == B_RECV_BYTE)
        ((unsigned char *)iov->base)[0] ^= 0x11;
    m->off += (int)n;
    *(long *)((unsigned char *)uio + kab->uio_uio_resid) = (long)(len - n);
    if (m->rights) {
        struct file *r = m->rights;

        m->rights = NULL;
        if (controlp) {
            int nfds = 0, k, fds[8], extra = (bug == B_RIGHTS_TWO || bug == B_RIGHTS_TWO_MBUF) ? 1 : (bug == B_RIGHTS_MANY ? 5 : 0);

            if (bug == B_RIGHTS_NOT_SHM) {
                struct file *nf = falloc_(DT_KQUEUE, &kqs[NKQ - 1]);

                kqs[NKQ - 1].live = 1;
                file_unref(r);
                r = nf;
                r->refs = 1;                               /* the replacement carries the message's reference */
            } else if (bug == B_RIGHTS_OTHER_SHM) {
                struct file *nf = shm_file_new();

                file_unref(r);
                r = nf;
                r->refs = 1;
            }
            if (bug == B_RIGHTS_LEVEL) {
                file_unref(r);                             /* never installed */
            } else {
                fds[nfds++] = fd_install(r, 0);            /* externalize: the right becomes a descriptor of THIS thread's table */
                file_unref(r);                             /* the message's reference moved into the table's */
                for (k = 0; k < extra; k++) {
                    r->refs++;
                    fds[nfds++] = fd_install(r, 0);
                    file_unref(r);
                }
            }
            {
                struct mbuf *head = NULL, **tail = &head;
                int per = bug == B_RIGHTS_TWO_MBUF ? 1 : 8, done = 0;

                do {
                    int cnt = nfds - done < per ? nfds - done : per;
                    unsigned clen = bug == B_RIGHTS_LEVEL ? 20u : 16u + 4u * (unsigned)cnt, lvl = bug == B_RIGHTS_LEVEL ? 1u : 0xffffu;
                    int type = 1;

                    c = mbuf_new();
                    memset(c->buf, 0, sizeof(c->buf));
                    memcpy(c->buf, &clen, 4);
                    memcpy(c->buf + 4, &lvl, 4);
                    memcpy(c->buf + 8, &type, 4);
                    for (k = 0; k < cnt; k++)
                        memcpy(c->buf + 16 + 4 * k, &fds[done + k], 4);
                    c->len = (int)((clen + 7u) & ~7u);
                    *tail = c;
                    tail = &c->next;
                    done += cnt;
                } while (done < nfds);
                *controlp = head;
            }
        } else {
            file_unref(r);
        }
    }
    if (m->off == m->len) {
        memmove(&s->q[0], &s->q[1], sizeof(s->q[0]) * (size_t)(s->nq - 1));
        s->nq--;
    }
    return 0;
}

static void k_soupcall_set(void *so, int which, int (*func)(void *, void *, int), void *arg)
{
    struct sock *s = so;

    ncalls++;
    if (which != (int)kab->k_SO_RCV || !s->live)
        VIOLATE("soupcall_set on a dead socket / the send buffer");
    s->fn = func;
    s->arg = arg;
    s->armed = 1;
    if (bug == B_UP_EARLY)
        func(so, arg, 1);
}

static void k_soupcall_clear(void *so, int which)
{
    struct sock *s = so;

    ncalls++;
    if (which != (int)kab->k_SO_RCV)
        VIOLATE("soupcall_clear selector");
    if (!s->live)
        VIOLATE("soupcall_clear on a closed socket (use after free)");
    if (bug != B_UP_NOCLEAR) {
        s->armed = 0;
        s->fn = NULL;
        s->arg = NULL;
    }
}

static void k_nanouptime(void *ts)
{
    long long *t = ts;

    clock_tick();
    t[0] = fake_ms / 1000;
    t[1] = (fake_ms % 1000) * 1000000ll;
}

static int sock_readable(int fd, long long *bytes, unsigned *eof)
{
    struct sock *s = (fd >= 0 && fd < NFD) ? sock_of(fdt_file(fd)) : NULL;
    int i;

    *bytes = 0;
    *eof = 0;
    if (!s)
        return 0;
    for (i = 0; i < s->nq; i++)
        *bytes += s->q[i].len - s->q[i].off;
    *eof = s->peer_closed ? LKL_KQ_EV_EOF : 0;
    return *bytes > 0 || s->peer_closed;
}

static int k_kq_op(void *td, int op, int kqfd, int fd, void *udata, struct lkl_kq_event *ready, int nready, int timeout_ms)
{
    struct kq *k = NULL;
    struct file *f;
    int i, n = 0, woke = 0;

    need_td(td, "kq_op");
    if (INJ("kq_op", 0))
        return -EIO_;
    if (op == LKL_KQ_CREATE) {
        int fd2;

        for (i = 0; i < NKQ; i++)
            if (!kqs[i].live)
                break;
        if (i == NKQ)
            return -ENOMEM_;
        memset(&kqs[i], 0, sizeof(kqs[i]));
        kqs[i].live = 1;
        f = falloc_(DT_KQUEUE, &kqs[i]);
        fd2 = fd_install(f, 0);
        return fd2;
    }
    f = (kqfd >= 0 && kqfd < NFD) ? fdt_file(kqfd) : NULL;
    if (!f || f->type != DT_KQUEUE)
        return -EBADF_;
    k = f->data;
    switch (op) {
    case LKL_KQ_ADD_READ_ONESHOT:
        if (!sock_of((fd >= 0 && fd < NFD) ? fdt_file(fd) : NULL))
            return -EBADF_;
        for (i = 0; i < 4; i++)
            if (!k->reg[i].used || k->reg[i].fd == fd)
                break;
        if (i == 4)
            return -ENOMEM_;
        k->reg[i].used = 1;
        k->reg[i].fd = fd;
        k->reg[i].cookie = (unsigned long)udata;
        return 0;
    case LKL_KQ_DEL:
        for (i = 0; i < 4; i++)
            if (k->reg[i].used && k->reg[i].fd == fd) {
                k->reg[i].used = 0;
                return 0;
            }
        return bug == B_KQ_DEL_ENOENT ? -ENOENT_ : 0;       /* ENOENT (already delivered) is success */
    case LKL_KQ_WAKE:
        if (bug != B_KQ_NO_WAKE)
            k->user = 1;
        return 0;
    case LKL_KQ_WAIT:
        if (!ready || nready < 1 || nready > 8)
            return -EINVAL_;
        if (timeout_ms < 0)
            VIOLATE("kq_op WAIT without a timeout (the probe must be bounded)");
        if (timeout_ms > 2000)
            VIOLATE("kq_op WAIT longer than 2 s");
        for (i = 0; i < 4 && n < nready; i++) {
            long long bytes;
            unsigned eof;

            if (!k->reg[i].used || bug == B_KQ_NO_EVENT || !sock_readable(k->reg[i].fd, &bytes, &eof))
                continue;
            ready[n].udata = (void *)(k->reg[i].cookie ^ (bug == B_KQ_COOKIE ? 1ul : 0ul));
            ready[n].data = bug == B_KQ_NODATA ? 0 : bytes;
            ready[n].flags = eof | (bug == B_KQ_ERROR ? LKL_KQ_EV_ERROR : 0u);
            n++;
            if (bug == B_KQ_TWO && n < nready)
                { ready[n] = ready[n - 1]; n++; }
            k->reg[i].used = 0;                               /* EV_ONESHOT: delivered once */
        }
        if (k->user) {
            k->user = 0;                                      /* EV_CLEAR: consumed; the thunk skips the record */
            woke = 1;
            if (bug == B_KQ_WAKE_EVENT && n < nready) {
                ready[n].udata = NULL;
                ready[n].data = 0;
                ready[n].flags = 0;
                n++;
            }
        }
        if (n == 0 && timeout_ms == 0 && bug == B_KQ_POLL_EVENT) {
            ready[0].udata = (void *)0x1234ul;
            n = 1;
        }
        if (n == 0 && !woke)
            fake_ms += timeout_ms, slept += timeout_ms;      /* a timed wait that expires */
        return n;
    default:
        return -EINVAL_;
    }
}

/* ================================================================== harness ================================================================== */
#define IMP(x) { #x, offsetof(struct lkl_kimports, x) }
static const struct { const char *name; size_t off; } imports[] = {
    IMP(shm_create), IMP(shm_file_info), IMP(kern_ftruncate), IMP(shm_map), IMP(shm_unmap), IMP(fget), IMP(fdrop), IMP(kern_close), IMP(kern_socketpair), IMP(kern_setsockopt),
    IMP(kern_writev), IMP(kern_readv), IMP(m_get2), IMP(m_freem), IMP(kern_sendit), IMP(soreceive), IMP(kq_op), IMP(soupcall_set), IMP(soupcall_clear), IMP(nanouptime),
};
#define NIMPORTS (sizeof(imports) / sizeof(imports[0]))

static FILE *dump;

static void kernel_setup(void)
{
    int i;

    for (i = 0; i < NOBJ; i++)
        if (objs[i].live)
            close(objs[i].memfd);
    for (i = 0; i < NMAP; i++)
        if (maps[i].used)
            munmap(maps[i].base, maps[i].size);
    memset(td_raw, 0, sizeof(td_raw));
    memset(proc_raw, 0, sizeof(proc_raw));
    memset(fdp_raw, 0, sizeof(fdp_raw));
    memset(fdt_raw, 0, sizeof(fdt_raw));
    memset(files, 0, sizeof(files));
    memset(objs, 0, sizeof(objs));
    memset(socks, 0, sizeof(socks));
    memset(kqs, 0, sizeof(kqs));
    memset(mbufs, 0, sizeof(mbufs));
    memset(maps, 0, sizeof(maps));
    last_unmapped = NULL;
    fake_ms = 100000;
    slept = 0;
    bug = 0;
    inj_at = inj_n = inj2_k = inj2_seen = injected1 = close_leaks = unmap_hits = ncalls = 0;
    memset(ilog, 0, sizeof(ilog));
    ringlen = 0;

    memset(&lkl_core_kabi, 0, sizeof(lkl_core_kabi));
    memset(&lkl_core_imports, 0, sizeof(lkl_core_imports));
    lkl_core_kabi.thread_td_proc = 8;
    lkl_core_kabi.thread_td_retval = 0x408;
    lkl_core_kabi.thread_td_siglist = 0xa0;
    lkl_core_kabi.file_f_data = 0;
    lkl_core_kabi.mbuf_m_next = 0;
    lkl_core_kabi.mbuf_m_data = 16;
    lkl_core_kabi.mbuf_m_len = 24;
    lkl_core_kabi.uio_uio_iov = 0;
    lkl_core_kabi.uio_uio_iovcnt = 8;
    lkl_core_kabi.uio_uio_offset = 0x10;
    lkl_core_kabi.uio_uio_resid = 0x18;
    lkl_core_kabi.uio_uio_segflg = 0x20;
    lkl_core_kabi.uio_uio_rw = 0x24;
    lkl_core_kabi.uio_uio_td = 0x28;
    lkl_core_kabi.sizeof_uio = 0x30;
    lkl_core_kabi.k_UIO_SYSSPACE = 1;
    lkl_core_kabi.k_SO_RCV = 1;
    lkl_core_kabi.k_SO_SND = 2;
    lkl_core_imports.shm_create = k_shm_create;
    lkl_core_imports.shm_file_info = k_shm_file_info;
    lkl_core_imports.kern_ftruncate = k_ftruncate;
    lkl_core_imports.shm_map = k_shm_map;
    lkl_core_imports.shm_unmap = k_shm_unmap;
    lkl_core_imports.fget = k_fget;
    lkl_core_imports.fdrop = k_fdrop;
    lkl_core_imports.kern_close = k_close;
    lkl_core_imports.kern_socketpair = k_socketpair;
    lkl_core_imports.kern_setsockopt = k_setsockopt;
    lkl_core_imports.kern_writev = k_writev;
    lkl_core_imports.kern_readv = k_readv;
    lkl_core_imports.m_get2 = k_m_get2;
    lkl_core_imports.m_freem = k_m_freem;
    lkl_core_imports.kern_sendit = k_sendit;
    lkl_core_imports.soreceive = k_soreceive;
    lkl_core_imports.kq_op = k_kq_op;
    lkl_core_imports.soupcall_set = k_soupcall_set;
    lkl_core_imports.soupcall_clear = k_soupcall_clear;
    lkl_core_imports.nanouptime = k_nanouptime;

    W64(td_raw, 8) = (unsigned long long)(unsigned long)proc_raw;
    W64(proc_raw, 0x48) = (unsigned long long)(unsigned long)fdp_raw;
    W64(fdp_raw, 0) = (unsigned long long)(unsigned long)fdt_raw;
    W32(fdt_raw, 0) = NFD;
    for (i = 0; i < 3; i++) {                                      /* stdin / stdout / stderr of the process */
        struct file *f = falloc_(0, NULL);

        fdt_set(i, f, 0);
        f->refs = 1;
    }
}

/* what is still alive after a run (the three standard descriptors excluded); `why` names the first kind */
static int count_leaks(char *why)
{
    int n = 0, i, k;

    why[0] = 0;
#define LEAK(cnt, nm) do { k = (cnt); if (k && !why[0]) snprintf(why, 80, "%s=%d", nm, k); n += k; } while (0)
    k = 0;
    for (i = 3; i < NFD; i++)
        k += fdt_file(i) != NULL;
    LEAK(k, "fds");
    k = 0;
    for (i = 0; i < NFILE; i++)
        k += files[i].live;
    LEAK(k - 3, "files");
    k = 0;
    for (i = 0; i < NOBJ; i++)
        k += objs[i].live;
    LEAK(k, "shmobjs");
    k = 0;
    for (i = 0; i < NSOCK; i++)
        k += socks[i].live;
    LEAK(k, "sockets");
    k = 0;
    for (i = 0; i < NKQ; i++)
        k += kqs[i].live;
    LEAK(k, "kqueues");
    k = 0;
    for (i = 0; i < NMBUF; i++)
        k += mbufs[i].live;
    LEAK(k, "mbufs");
    k = 0;
    for (i = 0; i < NMAP; i++)
        k += maps[i].used;
    LEAK(k, "mappings");
    k = 0;
    for (i = 0; i < NSOCK; i++)
        k += socks[i].live && socks[i].armed;
    LEAK(k, "upcalls");
#undef LEAK
    return n;
}

static ps5_u32 run_probe(void)
{
    ps5_u32 r;

    ringlen = 0;
    r = ps5_netprobe(TD);
    ring[ringlen] = 0;
    ring_split();
    return r;
}

static void dump_ring(const char *label, ps5_u32 r)
{
    if (dump)
        fprintf(dump, "== %s result=%08x\n%s", label, r, ring);
}

/* the clean run: its lines and the ring line count at each injectable call */
static struct { int n; char name[48]; int ord; } clean[MAXL];
static int nclean, clean_calls;
static int clean_line_at[1024];
static char clean_who[1024][24];
static char clean_text[MAXL][200];
static int clean_nlines;

static int first_fail(int *n, char *name)
{
    int i, k;
    char st[16];

    for (i = 0; i < nrl; i++)
        if (parse_line(rl[i], &k, name, st) && !strcmp(st, "FAIL")) {
            *n = k;
            return i;
        }
    return -1;
}

static int count_fail_lines(void)
{
    int i, k, c = 0;
    char nm[48], st[16];

    for (i = 0; i < nrl; i++)
        c += parse_line(rl[i], &k, nm, st) && !strcmp(st, "FAIL");
    return c;
}

static int step_code(int n)
{
    return n == 0 ? PS5_NETPROBE_IMPORTS : n + 1;
}

static void test_clean(void)
{
    int i, last[6] = { -1, -1, -1, -1, -1, -1 }, ords[6] = { 0 };
    char why[96];
    ps5_u32 r;

    kernel_setup();
    snprintf(ctx, sizeof(ctx), "clean");
    r = run_probe();
    CHECK_EQ(r, 0);
    CHECK_EQ(count_leaks(why), 0);
    if (count_leaks(why))
        printf("  leak: %s\n", why);
    CHECK_EQ(nrl, 49);
    CHECK_EQ(slept, 0);
    CHECK(td_raw[0xa0 + 1] == 0 && (W32(td_raw, 0xa0) & (1u << 12)) == 0);          /* no SIGPIPE left pending */
    nclean = 0;
    for (i = 0; i < nrl && i < MAXL; i++) {
        int n;
        char name[48], st[16];

        strncpy(clean_text[i], rl[i], 199);
        if (parse_line(rl[i], &n, name, st)) {
            CHECK(!strcmp(st, "ok"));
            CHECK(n >= 0 && n <= 5 && n >= (nclean ? clean[nclean - 1].n : 0));        /* steps in order */
            clean[nclean].n = n;
            strcpy(clean[nclean].name, name);
            clean[nclean].ord = ++ords[n];
            last[n] = nclean;
            nclean++;
        } else {
            CHECK(!strcmp(rl[i], "ps5: netprobe done ok") && i == nrl - 1);
        }
    }
    clean_nlines = nrl;
    for (i = 1; i <= 5; i++) {                                  /* every step ends in its release line */
        const char *nm = clean[last[i]].name;
        size_t l = strlen(nm);

        CHECK(l > 8 && !strcmp(nm + l - 8, ".release"));
    }
    clean_calls = inj_n;
    for (i = 1; i <= inj_n && i < 1024; i++) {
        clean_line_at[i] = ilog[i].line;
        strncpy(clean_who[i], ilog[i].who, 23);
    }
    CHECK(clean_calls == 57);
    dump_ring("clean", r);

    /* a second run on the same (clean) kernel state: identical output */
    {
        char first[1 << 12];

        memcpy(first, ring, ringlen < sizeof(first) ? ringlen : sizeof(first) - 1);
        first[ringlen < sizeof(first) ? ringlen : sizeof(first) - 1] = 0;
        snprintf(ctx, sizeof(ctx), "rerun");
        r = run_probe();
        CHECK_EQ(r, 0);
        CHECK_EQ(count_leaks(why), 0);
        CHECK(!strcmp(first, ring));
    }
}

/* the expectations of a fault at call number i of the clean run: [step n, check name, ordinal] of the failing line */
static int expect_for_call(int i, int *n, const char **name, int *ord)
{
    int L = clean_line_at[i];

    if (L >= nclean)
        return 0;
    *n = clean[L].n;
    *name = clean[L].name;
    *ord = clean[L].ord;
    return 1;
}

static void check_failed_run(ps5_u32 r, int n, const char *name, int ord)
{
    int f, fn, i, k, lastn = 0;
    char fname[48], nm[48], st[16];
    char want[64];

    CHECK(r != 0);
    CHECK_EQ(r & 0xff, step_code(n));
    CHECK_EQ((r >> 8) & 0xff, ord);
    f = first_fail(&fn, fname);
    CHECK(f >= 0);
    if (f < 0)
        return;
    CHECK(fn == n && !strcmp(fname, name));
    snprintf(want, sizeof(want), "ps5: netprobe %d %s FAIL", n, name);
    CHECK(!strncmp(rl[f], want, strlen(want)));
    for (i = f + 1; i < nrl; i++)                                   /* nothing after the failure except the release of its own step and the final line */
        if (parse_line(rl[i], &k, nm, st)) {
            CHECK(k <= n);
            lastn = k;
        }
    (void)lastn;
    snprintf(want, sizeof(want), "ps5: netprobe done FAIL result=%08x", r);
    CHECK(nrl > 0 && !strcmp(rl[nrl - 1], want));
}

static void test_inject(void)
{
    int i;
    char why[96];

    for (i = 1; i <= clean_calls; i++) {
        int n, ord;
        const char *name;
        ps5_u32 r;

        kernel_setup();
        inj_at = i;
        snprintf(ctx, sizeof(ctx), "inject %d (%s)", i, clean_who[i]);
        r = run_probe();
        CHECK(injected1);
        if (!expect_for_call(i, &n, &name, &ord)) {
            CHECK(0);
            continue;
        }
        check_failed_run(r, n, name, ord);
        CHECK_EQ(count_fail_lines(), 1);                             /* one fault, one failing line */
        CHECK_EQ(count_leaks(why) > 0, close_leaks > 0);             /* only a close that the kernel refused may leave anything behind */
        CHECK(slept <= 2000);
        dump_ring(ctx, r);
    }
}

static void test_double_fault(void)
{
    int i, k;
    char why[96];

    for (i = 1; i <= clean_calls; i++)
        for (k = 1; k < 12; k++) {
            int n, ord;
            const char *name;
            ps5_u32 r;

            kernel_setup();
            inj_at = i;
            inj2_k = k;
            snprintf(ctx, sizeof(ctx), "inject %d (%s) + release fault %d", i, clean_who[i], k);
            r = run_probe();
            if (inj2_seen < k)
                break;                                                /* fewer than k release-class calls after the first fault */
            if (!expect_for_call(i, &n, &name, &ord)) {
                CHECK(0);
                continue;
            }
            CHECK(r != 0 && (r & 0xff) == (unsigned)step_code(n));
            CHECK_EQ((r >> 8) & 0xff, ord);
            {
                int leaked = count_leaks(why);

                if (close_leaks > 0)
                    CHECK(leaked > 0);                                /* a refused close leaves the descriptor */
                if (leaked > 0)
                    CHECK(close_leaks > 0 || unmap_hits >= 2);        /* nothing else may be left: the release path never skips a resource */
            }
            CHECK(slept <= 2000);
            snprintf(ctx + strlen(ctx), sizeof(ctx) - strlen(ctx), " ");
        }
}

static const struct { int bug; int n; const char *name; int leaky; const char *what; } bugs[] = {
    { B_INFO0_SIZE, 1, "shm.info0", 0, "a fresh object reports a size" },
    { B_INFO0_RO, 1, "shm.info0", 0, "the object is not writable" },
    { B_NO_TRUNC, 1, "shm.info", 0, "kern_ftruncate does not set the size" },
    { B_MAP_NO_ALIAS, 1, "shm.coherent", 0, "the second mapping does not see the first one's bytes" },
    { B_MAP_SAME, 1, "shm.map2", 0, "the second mapping is the same window" },
    { B_NO_EBUSY, 1, "shm.shrink_busy", 0, "a shrink succeeds under a live mapping" },
    { B_UNMAP_ANYSIZE, 1, "shm.unmap_part", 0, "shm_unmap accepts a part of the entry" },
    { B_UNMAP_TWICE, 1, "shm.unmap_twice", 0, "a second exact unmap succeeds" },
    { B_KMAP_BOOL, 1, "shm.shrink_busy2", 0, "the mapping count is a flag" },
    { B_SHRINK_STUCK, 1, "shm.shrink", 0, "the shrink stays EBUSY after every unmap" },
    { B_UNMAP_DEAD, 1, "shm.unmap_part", 1, "shm_unmap never works: the release must report the leak" },
    { B_NO_CLOEXEC, 2, "pair.cloexec", 0, "no close-on-exec flag on either end" },
    { B_ONE_CLOEXEC, 2, "pair.cloexec", 0, "close-on-exec on one end only" },
    { B_WRITE_SHORT, 2, "pair.write", 0, "the write leaves resid" },
    { B_READ_WRONG, 2, "pair.read", 0, "the read returns other bytes" },
    { B_NO_EOF, 2, "pair.eof", 0, "no EOF after the peer closed" },
    { B_NO_EPIPE, 2, "pair.epipe", 0, "a write to a closed peer succeeds" },
    { B_SIGPIPE_QUEUED, 2, "pair.epipe", 0, "EPIPE queues SIGPIPE despite SO_NOSIGPIPE" },
    { B_RIGHTS_DROPPED, 3, "rights.recv", 0, "the right is dropped in flight" },
    { B_RIGHTS_LEVEL, 3, "rights.chain", 0, "the control chain has no SCM_RIGHTS" },
    { B_RIGHTS_TWO, 3, "rights.chain", 0, "two descriptors arrive" },
    { B_RIGHTS_NOT_SHM, 3, "rights.file", 0, "the received file is not a DTYPE_SHM file" },
    { B_RIGHTS_OTHER_SHM, 3, "rights.file", 0, "another shm object arrives" },
    { B_SEND_RETVAL, 3, "rights.send", 0, "td_retval does not hold the byte count" },
    { B_RECV_BYTE, 3, "rights.recv", 0, "the data byte is corrupted" },
    { B_CTL_NODATA, 3, "rights.control", 0, "the control mbuf has no data pointer" },
    { B_KQ_POLL_EVENT, 4, "kq.poll0", 0, "an event with no data" },
    { B_KQ_NO_EVENT, 4, "kq.event", 0, "no event for a readable socket" },
    { B_KQ_COOKIE, 4, "kq.event", 0, "a wrong cookie" },
    { B_KQ_TWO, 4, "kq.event", 0, "the event twice" },
    { B_KQ_ERROR, 4, "kq.event", 0, "an error event" },
    { B_KQ_NO_WAKE, 4, "kq.wake", 0, "the wake does not end the wait (it times out)" },
    { B_KQ_WAKE_EVENT, 4, "kq.wake", 0, "the wake is reported as an event" },
    { B_KQ_DEL_ENOENT, 4, "kq.del", 0, "DEL of a delivered oneshot is an error" },
    { B_UP_NEVER, 5, "upcall.fire", 0, "the handler never runs" },
    { B_UP_TWICE, 5, "upcall.fire", 0, "the handler runs twice" },
    { B_UP_WAITFLAG, 5, "upcall.fire", 0, "waitflag is not 1" },
    { B_UP_ARG, 5, "upcall.fire", 0, "the argument is not the cookie" },
    { B_UP_NOCLEAR, 5, "upcall.clear", 0, "soupcall_clear does not disarm" },
    { B_UP_EARLY, 5, "upcall.arm", 0, "the handler runs at arm time" },
    { B_MAP_LAST_ALIAS, 1, "shm.coherent", 0, "the last page of the second window shows page 0" },
    { B_SHRINK_NOOP, 1, "shm.shrink", 0, "the final shrink reports success and keeps the size" },
    { B_RIGHTS_TWO_MBUF, 3, "rights.chain", 0, "the two descriptors arrive in two control mbufs" },
    { B_RIGHTS_MANY, 3, "rights.chain", 0, "six descriptors arrive in one control message" },
    { B_KQ_NODATA, 4, "kq.event", 0, "the event reports no readable bytes" },
    { B_UP_SO, 5, "upcall.fire", 0, "the handler gets another socket" },
};

static void test_bugs(void)
{
    size_t b;
    char why[96];

    for (b = 0; b < sizeof(bugs) / sizeof(bugs[0]); b++) {
        ps5_u32 r;
        int ord = 0, i, found = 0;

        kernel_setup();
        bug = bugs[b].bug;
        snprintf(ctx, sizeof(ctx), "bug %d: %s", bugs[b].bug, bugs[b].what);
        r = run_probe();
        for (i = 0; i < nclean; i++)
            if (clean[i].n == bugs[b].n && !strcmp(clean[i].name, bugs[b].name)) {
                ord = clean[i].ord;
                found = 1;
            }
        CHECK(found);
        check_failed_run(r, bugs[b].n, bugs[b].name, ord);
        if (bugs[b].leaky) {
            CHECK(count_leaks(why) > 0);
            CHECK(strstr(ring, ".release FAIL") != NULL);            /* the leak is reported, not hidden */
        } else {
            CHECK_EQ(count_leaks(why), 0);
        }
        CHECK(slept <= 2000);
        dump_ring(ctx, r);
    }
}

static void test_missing(void)
{
    size_t i;
    char why[96], want[96];

    for (i = 0; i < NIMPORTS; i++) {
        ps5_u32 r;

        kernel_setup();
        *(void **)((char *)&lkl_core_imports + imports[i].off) = NULL;
        snprintf(ctx, sizeof(ctx), "missing import %s", imports[i].name);
        r = run_probe();
        CHECK_EQ(r & 0xff, PS5_NETPROBE_IMPORTS);
        CHECK_EQ((r >> 8) & 0xff, 1);
        snprintf(want, sizeof(want), "ps5: netprobe 0 imports FAIL missing=%s", imports[i].name);
        CHECK(nrl >= 1 && !strcmp(rl[0], want));
        CHECK_EQ(ncalls, 0);                                          /* not one kernel call before the table is proven */
        CHECK_EQ(count_leaks(why), 0);
        dump_ring(ctx, r);
    }
#define ABS(field, nm) do { ps5_u32 r; kernel_setup(); lkl_core_kabi.field = LKL_KABI_ABSENT; snprintf(ctx, sizeof(ctx), "kabi " nm " absent"); r = run_probe(); \
        CHECK_EQ(r & 0xff, PS5_NETPROBE_IMPORTS); CHECK(strstr(ring, "missing=" nm) != NULL); CHECK_EQ(ncalls, 0); } while (0)
    ABS(thread_td_proc, "kabi.td_proc");
    ABS(thread_td_retval, "kabi.td_retval");
    ABS(file_f_data, "kabi.f_data");
    ABS(mbuf_m_next, "kabi.mbuf");
    ABS(mbuf_m_data, "kabi.mbuf");
    ABS(mbuf_m_len, "kabi.mbuf");
    ABS(uio_uio_iov, "kabi.uio");
    ABS(uio_uio_iovcnt, "kabi.uio");
    ABS(uio_uio_offset, "kabi.uio");
    ABS(uio_uio_resid, "kabi.uio");
    ABS(uio_uio_segflg, "kabi.uio");
    ABS(uio_uio_rw, "kabi.uio");
    ABS(uio_uio_td, "kabi.uio");
#undef ABS
    {
        ps5_u32 r;

        kernel_setup();
        lkl_core_kabi.sizeof_uio = 200;
        snprintf(ctx, sizeof(ctx), "sizeof_uio over the probe's buffer");
        r = run_probe();
        CHECK_EQ(r & 0xff, PS5_NETPROBE_IMPORTS);
        CHECK(strstr(ring, "missing=kabi.sizeof_uio") != NULL);
    }
}

static void test_table_and_signal(void)
{
    ps5_u32 r;
    char why[96];

    /* td_siglist absent: the SIGPIPE check is reported as not checkable, the probe still passes */
    kernel_setup();
    lkl_core_kabi.thread_td_siglist = LKL_KABI_ABSENT;
    snprintf(ctx, sizeof(ctx), "no td_siglist");
    r = run_probe();
    CHECK_EQ(r, 0);
    CHECK(strstr(ring, "pair.epipe ok rc=32 sigpipe=not-checkable") != NULL);
    /* a SIGPIPE pending before the probe: nothing can be concluded, nothing is blamed */
    kernel_setup();
    W32(td_raw, 0xa0) = 1u << 12;
    snprintf(ctx, sizeof(ctx), "sigpipe pending before");
    r = run_probe();
    CHECK_EQ(r, 0);
    CHECK(strstr(ring, "sigpipe=pending-before not-checkable") != NULL);
    /* the descriptor table is only as long as nfiles says: fd 4 is outside a 4-entry table, so the flag is not readable and the probe refuses to certify */
    kernel_setup();
    W32(fdt_raw, 0) = 4;
    snprintf(ctx, sizeof(ctx), "nfiles 4");
    r = run_probe();
    CHECK_EQ(r & 0xff, PS5_NETPROBE_PAIR);
    CHECK(strstr(ring, "pair.cloexec FAIL cloexec=1,-1") != NULL);
    CHECK_EQ(count_leaks(why), 0);
    /* no file table at all */
    kernel_setup();
    W64(fdp_raw, 0) = 0;
    snprintf(ctx, sizeof(ctx), "no table");
    r = run_probe();
    CHECK_EQ(r & 0xff, PS5_NETPROBE_PAIR);
    CHECK(strstr(ring, "pair.cloexec FAIL cloexec=-1,-1") != NULL);
    CHECK_EQ(count_leaks(why), 0);
    dump_ring(ctx, r);
    /* no filedesc behind the process, and no process behind the thread */
    kernel_setup();
    W64(proc_raw, 0x48) = 0;
    snprintf(ctx, sizeof(ctx), "no p_fd");
    r = run_probe();
    CHECK_EQ(r & 0xff, PS5_NETPROBE_PAIR);
    CHECK(strstr(ring, "pair.cloexec FAIL cloexec=-1,-1") != NULL);
    CHECK_EQ(count_leaks(why), 0);
    dump_ring(ctx, r);
    kernel_setup();
    W64(td_raw, 8) = 0;
    snprintf(ctx, sizeof(ctx), "no td_proc");
    r = run_probe();
    CHECK_EQ(r & 0xff, PS5_NETPROBE_PAIR);
    CHECK(strstr(ring, "pair.cloexec FAIL cloexec=-1,-1") != NULL);
    CHECK_EQ(count_leaks(why), 0);
    dump_ring(ctx, r);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    bind_golden_table(argv[2]);
    if (argc > 1) {
        dump = fopen(argv[1], "w");
        if (!dump) {
            perror(argv[1]);
            return 2;
        }
    }
    test_clean();
    test_inject();
    test_double_fault();
    test_bugs();
    test_missing();
    test_table_and_signal();
    if (dump)
        fclose(dump);
    printf("ps5_netprobe_host: %d checks, %d failures, %d violations, %d injectable calls\n", checks, failures, violations, clean_calls);
    return failures != 0 || violations != 0;
}
