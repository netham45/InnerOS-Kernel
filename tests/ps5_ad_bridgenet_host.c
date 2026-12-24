/*
 * ps5_ad_bridgenet_host.c - host test of core/target/ps5/ps5_ad_bridgenet.c against a scripted model of the Sony 10.60 entries (docs/ps5_ad/bridgenet.md).
 * The model keeps real objects (sockets, files with a reference count and a bad-file / socket ops marker, a descriptor table with close-on-exec bytes) and
 * enforces every argument contract the adapters rely on: socreate type without the flag bits and with td_ucred, falloc tag 0xb / flags O_CLOEXEC / fcaps NULL,
 * f_data before finit, soconnect2 order, unp_copy_peercred arguments, finit type 0xf / flags / ops, FIONBIO only on finit'd files, fget modes 1 and 2, the
 * dispatchers' offset -1 and flags 0, reference balance of every held file (the inlined drop calls the destructor exactly when the count reaches 0).  Every
 * failure point of kern_socketpair is injected and followed by a leak check (no socket, file or descriptor survives, rsv untouched).
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_bridgenet.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_kimports.h"

static int ring_lines;
int lkl_printf(const char *fmt, ...) { (void)fmt; ring_lines++; return 0; }

static int checks, failures;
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
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static int viol;                         /* model contract violations */
#define VIOL_IF(c) do { if (c) { viol++; printf("VIOLATION %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- objects ---- */
struct mproto {
    char pad[0x12];
    unsigned char flags;                 /* +0x12 (u16 in the kernel, the low byte holds PR_CONNREQUIRED) */
    char pad2[0x2d];
};
_Static_assert(__builtin_offsetof(struct mproto, flags) == 0x12, "proto layout");

struct mso {
    char pad0[0x18];
    void *so_pcb;                        /* +0x18 */
    char pad1[8];
    struct mproto *so_proto;             /* +0x28 */
    char pad2[0x100];
    int live, nbio, type, proto;         /* model state */
    int peer_set;                        /* soconnect2 done with this socket as the first argument */
    void *owner;                         /* the file that owns it after finit */
    char pcbmem[16];
};
_Static_assert(__builtin_offsetof(struct mso, so_pcb) == 0x18 && __builtin_offsetof(struct mso, so_proto) == 0x28, "socket layout");

struct mfile {
    void *f_data;                        /* +0 */
    void *f_ops;                         /* +8 */
    char pad[0x10];
    unsigned short f_type;               /* +0x20 */
    unsigned short pad2;
    unsigned int f_flag;                 /* +0x24 */
    int f_count;                         /* +0x28 */
    char pad3[0x20];
    int live, fd, cloexec, finited;      /* model state */
};
_Static_assert(__builtin_offsetof(struct mfile, f_type) == 0x20 && __builtin_offsetof(struct mfile, f_flag) == 0x24 && __builtin_offsetof(struct mfile, f_count) == 0x28, "file layout");

static unsigned char td_mem[0x600] __attribute__((aligned(16)));
static void *const TD = td_mem;
#define TD_RET (*(unsigned long long *)(td_mem + 0x408))
static unsigned char cred_mem[64];
static unsigned char badops_mem[16], sockops_mem[16];        /* markers: the bad-file table and the socket fileops table */
static struct mproto stream_proto, dgram_proto;

#define NSO 8
#define NFILES 8
#define NFD 32
static struct mso socks[NSO];
static struct mfile files[NFILES];
static struct mfile *fdtab[NFD];
static int next_fd = 10;
static int destroyed_files, destroyed_by_close, sockets_closed, sockets_closed_by_file;

/* injection: fail the Nth call (1-based) of an entry with an errno, 0 = never */
static int n_socreate, n_soclose, n_falloc, n_fdclose, n_fdrop_last, n_finit, n_connect2, n_peercred, n_ioctl, n_close, n_fget, n_read, n_write, n_get2;
static int fail_socreate, fail_falloc, fail_connect2, fail_ioctl, fail_errno;
static int expect_oflag, expect_fflag, expect_type_after_mask, expect_proto;
static struct { int domain, type, proto; void *cred, *td; } last_socreate;
static int connect_log[4][2]; static int connect_n;           /* socket indexes of each soconnect2 call */
static void *peercred_args[4]; static int peercred_td_ok;

static int so_idx(void *so) { return (int)((struct mso *)so - socks); }

static void so_close_impl(struct mso *s)
{
    VIOL_IF(!s->live);
    s->live = 0;
    sockets_closed++;
}

static void destroy_file(struct mfile *f)
{
    VIOL_IF(!f->live);
    VIOL_IF(f->f_count != 0);
    f->live = 0;
    destroyed_files++;
    if (f->f_ops == sockops_mem) {
        struct mso *s = f->f_data;

        s->owner = NULL;
        so_close_impl(s);
        sockets_closed_by_file++;
    }
}

static int m_socreate(int domain, void **out, int type, int protocol, void *cred, void *td)
{
    struct mso *s = NULL;
    int i;

    n_socreate++;
    last_socreate.domain = domain; last_socreate.type = type; last_socreate.proto = protocol; last_socreate.cred = cred; last_socreate.td = td;
    VIOL_IF(td != TD);
    VIOL_IF(cred != (void *)cred_mem);                    /* td_ucred, td+0x140 */
    VIOL_IF(domain != 1);
    VIOL_IF((type & 0x30000000) != 0);                    /* flag bits are never passed on */
    VIOL_IF(type != expect_type_after_mask || protocol != expect_proto);
    if (fail_socreate == n_socreate) return fail_errno;
    for (i = 0; i < NSO; i++)
        if (!socks[i].live && socks[i].owner == NULL && socks[i].type == 0) { s = &socks[i]; break; }
    VIOL_IF(s == NULL);
    if (s == NULL) return 12;
    memset(s, 0, sizeof(*s));
    s->live = 1; s->type = type ? type : 1000; s->proto = protocol;
    s->so_proto = type == 2 ? &dgram_proto : &stream_proto;
    s->so_pcb = s->pcbmem;
    *out = s;
    return 0;
}

static int m_soclose(void *so)
{
    struct mso *s = so;

    n_soclose++;
    VIOL_IF(s == NULL);
    VIOL_IF(s->owner != NULL);                            /* a socket owned by a file is closed by the file */
    so_close_impl(s);
    return 0;
}

static int m_falloc(void *td, void **fpp, int *fdp, int flags, int tag, void *fcaps)
{
    struct mfile *f = NULL;
    int i;

    n_falloc++;
    VIOL_IF(td != TD || fpp == NULL || fdp == NULL);
    VIOL_IF(tag != 0xb);
    VIOL_IF(fcaps != NULL);
    VIOL_IF(flags != expect_oflag);
    if (fail_falloc == n_falloc) return fail_errno;
    for (i = 0; i < NFILES; i++)
        if (!files[i].live && files[i].fd == 0) { f = &files[i]; break; }
    VIOL_IF(f == NULL);
    if (f == NULL) return 24;
    memset(f, 0, sizeof(*f));
    f->live = 1; f->f_count = 2; f->f_ops = badops_mem; f->fd = next_fd++; f->cloexec = (flags >> 20) & 1;
    fdtab[f->fd] = f;
    *fpp = f;
    *fdp = f->fd;
    return 0;
}

static int m_fdclose(void *td, void *fp, int fd)
{
    struct mfile *f = fp;

    n_fdclose++;
    VIOL_IF(td != TD);
    VIOL_IF(fd < 0 || fd >= NFD || fdtab[fd] != f);
    if (fd < 0 || fd >= NFD || fdtab[fd] != f) return 9;
    fdtab[fd] = NULL;
    VIOL_IF(f->f_count <= 0);
    f->f_count--;                                         /* the table's reference only */
    if (f->f_count == 0) destroy_file(f);
    return 0;
}

static int m_fdrop_last(void *fp, void *td)
{
    struct mfile *f = fp;

    n_fdrop_last++;
    VIOL_IF(td != TD);
    VIOL_IF(f->f_count != 0);                             /* only called after the decrement that reached zero */
    destroy_file(f);
    return 0;
}

static void m_finit(void *fp, int flags, int type, void *data, void *ops)
{
    struct mfile *f = fp;

    n_finit++;
    VIOL_IF(type != 0xf);
    VIOL_IF(flags != expect_fflag);
    VIOL_IF(ops != (void *)sockops_mem);
    VIOL_IF(data != f->f_data);                           /* f_data was stored right after falloc (dis 0x55774e) */
    f->f_data = data; f->f_flag = (unsigned)flags; f->f_type = (unsigned short)type; f->f_ops = ops; f->finited = 1;
    ((struct mso *)data)->owner = f;
}

static int m_soconnect2(void *so1, void *so2)
{
    n_connect2++;
    if (connect_n < 4) { connect_log[connect_n][0] = so_idx(so1); connect_log[connect_n][1] = so_idx(so2); }
    connect_n++;
    VIOL_IF(!((struct mso *)so1)->live || !((struct mso *)so2)->live);
    if (fail_connect2 == n_connect2) return fail_errno;
    ((struct mso *)so1)->peer_set = 1;
    return 0;
}

static void m_unp_peercred(void *td, void *a, void *b, void *c)
{
    n_peercred++;
    peercred_td_ok = td == TD;
    peercred_args[0] = a; peercred_args[1] = b; peercred_args[2] = c;
}

static int m_ioctl(void *td, int fd, unsigned long com, void *data)
{
    struct mfile *f;

    n_ioctl++;
    VIOL_IF(td != TD);
    VIOL_IF(com != 0x8004667eul);
    VIOL_IF(data == NULL || *(int *)data == 0);
    f = (fd >= 0 && fd < NFD) ? fdtab[fd] : NULL;
    if (f == NULL) return 9;
    VIOL_IF(!f->finited);                                 /* the body's ioctl follows finit */
    if (fail_ioctl == n_ioctl) return fail_errno;
    f->f_flag |= 4;
    ((struct mso *)f->f_data)->nbio = 1;
    return 0;
}

static int m_close(void *td, int fd)
{
    struct mfile *f;

    n_close++;
    VIOL_IF(td != TD);
    f = (fd >= 0 && fd < NFD) ? fdtab[fd] : NULL;
    VIOL_IF(f == NULL);
    if (f == NULL) return 9;
    fdtab[fd] = NULL;
    f->f_count--;
    if (f->f_count == 0) { destroy_file(f); destroyed_by_close++; }
    return 0;
}

/* ---- read / write model ---- */
struct muio { unsigned long long iov, iovcnt, offset, resid; unsigned segflg, rw; unsigned long long td; };
static struct mfile rwfile, rofile, wofile;           /* fd 5 read/write, 6 read only, 7 write only */
static int fget_expect_mode;
static void *last_fget_fp;
static int disp_err, disp_consume, disp_steal_table_ref, disp_called;
static struct { void *td, *fp, *uio; int fd, flags; long long off; } last_disp;
static int n_drop_last_at_disp;

static struct mfile *rw_lookup(int fd)
{
    return fd == 5 ? &rwfile : fd == 6 ? &rofile : fd == 7 ? &wofile : NULL;
}

static int m_fget(void *td, int fd, void **out, int mode)
{
    struct mfile *f = rw_lookup(fd);

    n_fget++;
    VIOL_IF(td != TD || out == NULL);
    VIOL_IF(mode != fget_expect_mode);
    *out = NULL;                                           /* zeroed first (dis 0x74975e) */
    if (f == NULL) return 9;
    if ((f->f_flag & (unsigned)mode) == 0) return 9;       /* dis 0x749814 */
    f->f_count++;
    *out = f;
    last_fget_fp = f;
    return 0;
}

static int disp_common(int is_write, void *td, int fd, void *fp, void *uio, long long off, int flags)
{
    struct muio *u = uio;

    disp_called++;
    last_disp.td = td; last_disp.fd = fd; last_disp.fp = fp; last_disp.uio = uio; last_disp.off = off; last_disp.flags = flags;
    VIOL_IF(td != TD);
    VIOL_IF(fp != last_fget_fp || fp != rw_lookup(fd));
    VIOL_IF(off != -1);                                    /* the descriptor's own position (dis 0x5139a4) */
    VIOL_IF(flags != 0);                                   /* dis 0x5139ab */
    VIOL_IF(((struct mfile *)fp)->f_count < 1);
    VIOL_IF(u->rw != 0xdead);                              /* the adapter must not touch the uio: the dispatcher owns rw / td / offset */
    u->rw = is_write ? 1 : 0;
    u->td = (unsigned long long)td;
    u->offset = (unsigned long long)off;
    if (disp_steal_table_ref) ((struct mfile *)fp)->f_count--;    /* another thread closes the descriptor while we sleep in the read */
    n_drop_last_at_disp = n_fdrop_last;
    u->resid -= (unsigned long long)disp_consume;
    TD_RET = (unsigned long long)disp_consume;
    return disp_err;
}
static int m_dofileread(void *td, int fd, void *fp, void *uio, long long off, int flags) { return disp_common(0, td, fd, fp, uio, off, flags); }
static int m_dofilewrite(void *td, int fd, void *fp, void *uio, long long off, int flags) { return disp_common(1, td, fd, fp, uio, off, flags); }

/* ---- m_get2 model ---- */
static unsigned char mbuf_mem[0x100];
static struct { int size, how, type, flags; } last_get2;
static void *get2_ret;
static int get2_fail, n_get2_pause;           /* this many calls find no mbuf; 1 ms pauses taken */
static int m_pause(const char *wmesg, long long sbt, long long pr, int flags)
{
    (void)wmesg; (void)pr; (void)flags;
    VIOL_IF(sbt <= 0);
    n_get2_pause++;
    return 0;
}
static void *m_get2m(int size, int how, short type, int flags)
{
    n_get2++;
    last_get2.size = size; last_get2.how = how; last_get2.type = type; last_get2.flags = flags;
    if (get2_fail != 0) {
        get2_fail--;
        return NULL;
    }
    return get2_ret;
}

static struct ps5_bridgenet_raw mocks;
static void bind_mocks(void)
{
    mocks.fget = m_fget; mocks.fdrop_last = m_fdrop_last; mocks.dofileread = m_dofileread; mocks.dofilewrite = m_dofilewrite;
    mocks.socreate = m_socreate; mocks.soclose = m_soclose; mocks.soconnect2 = m_soconnect2; mocks.falloc = m_falloc; mocks.fdclose = m_fdclose;
    mocks.finit = m_finit; mocks.unp_peercred = m_unp_peercred; mocks.kern_ioctl = m_ioctl; mocks.kern_close = m_close; mocks.m_get2 = m_get2m;
    mocks.socketops = (unsigned long long)(void *)sockops_mem;
    ps5_ad_bridgenet_bind_raw(&mocks);
}

static void reset(void)
{
    memset(socks, 0, sizeof(socks)); memset(files, 0, sizeof(files)); memset(fdtab, 0, sizeof(fdtab));
    memset(td_mem, 0, sizeof(td_mem));
    *(void **)(td_mem + 0x140) = cred_mem;
    memset(&stream_proto, 0, sizeof(stream_proto)); memset(&dgram_proto, 0, sizeof(dgram_proto));
    stream_proto.flags = 4;                                /* PR_CONNREQUIRED */
    dgram_proto.flags = 0;
    next_fd = 10;
    destroyed_files = destroyed_by_close = sockets_closed = sockets_closed_by_file = 0;
    n_socreate = n_soclose = n_falloc = n_fdclose = n_fdrop_last = n_finit = n_connect2 = n_peercred = n_ioctl = n_close = n_fget = n_read = n_write = n_get2 = 0;
    fail_socreate = fail_falloc = fail_connect2 = fail_ioctl = fail_errno = 0;
    connect_n = 0; memset(connect_log, 0, sizeof(connect_log)); memset(peercred_args, 0, sizeof(peercred_args)); peercred_td_ok = 0;
    disp_err = disp_consume = disp_steal_table_ref = disp_called = 0; n_drop_last_at_disp = 0;
    memset(&rwfile, 0, sizeof(rwfile)); memset(&rofile, 0, sizeof(rofile)); memset(&wofile, 0, sizeof(wofile));
    rwfile.live = rofile.live = wofile.live = 1;
    rwfile.f_flag = 3; rofile.f_flag = 1; wofile.f_flag = 2;
    rwfile.f_count = rofile.f_count = wofile.f_count = 1;   /* the table's reference */
    fget_expect_mode = 0;
    last_fget_fp = NULL;
    get2_ret = NULL; n_get2 = 0;
    ring_lines = 0;
}

/* every adapter is assignable to its typed lkl_kimports member (a signature drift is a compile error here) */
static void typecheck(struct lkl_kimports *k)
{
    k->kern_socketpair = ps5_ki_kern_socketpair; k->kern_writev = ps5_ki_kern_writev; k->kern_readv = ps5_ki_kern_readv; k->m_get2 = ps5_ki_m_get2;
}

static void test_bind_install(void)
{
    struct ps5_bases b = { 0xffffffff9bc50000ull, 0xffffffff9bc50000ull };
    struct ps5_bridgenet_raw r;
    static struct lkl_kimports imp;
    struct lkl_kimports *k = &imp;

    ps5_ad_bridgenet_bind(&b);
    ps5_ad_bridgenet_raw_get(&r);
    CHECK((unsigned long long)(void *)r.fget == ps5_fw_text(PS5_FW_KIMPORTS_FGET, &b));
    CHECK((unsigned long long)(void *)r.fdrop_last == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_FDROP_LAST, &b));
    CHECK((unsigned long long)(void *)r.dofileread == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_DOFILEREAD, &b));
    CHECK((unsigned long long)(void *)r.dofilewrite == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_DOFILEWRITE, &b));
    CHECK((unsigned long long)(void *)r.socreate == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_SOCREATE, &b));
    CHECK((unsigned long long)(void *)r.soclose == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_SOCLOSE, &b));
    CHECK((unsigned long long)(void *)r.soconnect2 == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_SOCONNECT2, &b));
    CHECK((unsigned long long)(void *)r.falloc == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_FALLOC, &b));
    CHECK((unsigned long long)(void *)r.fdclose == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_FDCLOSE, &b));
    CHECK((unsigned long long)(void *)r.finit == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_FINIT, &b));
    CHECK((unsigned long long)(void *)r.unp_peercred == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_UNP_PEERCRED, &b));
    CHECK((unsigned long long)(void *)r.kern_ioctl == ps5_fw_text(PS5_FW_KIMPORTS_KERN_IOCTL, &b));
    CHECK((unsigned long long)(void *)r.kern_close == ps5_fw_text(PS5_FW_KIMPORTS_KERN_CLOSE, &b));
    CHECK((unsigned long long)(void *)r.m_get2 == ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_M_GET2, &b));
    CHECK(r.socketops == ps5_fw_text(PS5_FW_PS5_DATA_BRIDGENET_SOCKETOPS, &b));
    memset(&imp, 0, sizeof(imp));
    k->pause_sbt = (void *)m_pause;                       /* what an M_WAITOK mbuf pauses with */
    ps5_ad_bridgenet_install(k);
    {
        static struct lkl_kimports tc;          /* typed assignment on a scratch table: the installed one must keep what install stored */

        typecheck(&tc);
    }
    CHECK(*(unsigned long long *)(void *)&k->kern_socketpair == (unsigned long long)ps5_ki_kern_socketpair);
    CHECK(*(unsigned long long *)(void *)&k->kern_writev == (unsigned long long)ps5_ki_kern_writev);
    CHECK(*(unsigned long long *)(void *)&k->kern_readv == (unsigned long long)ps5_ki_kern_readv);
    CHECK(*(unsigned long long *)(void *)&k->m_get2 == (unsigned long long)ps5_ki_m_get2);
    bind_mocks();
}

/* nothing of the model survives a failed socketpair: no live socket, file, table entry; rsv untouched */
static int clean(void)
{
    int i;

    for (i = 0; i < NSO; i++)
        if (socks[i].live) return 0;
    for (i = 0; i < NFILES; i++)
        if (files[i].live) return 0;
    for (i = 0; i < NFD; i++)
        if (fdtab[i] != NULL) return 0;
    return 1;
}

#define SOCK_STREAM_T 1
#define SOCK_DGRAM_T 2
#define NBF 0x20000000
#define CLF 0x10000000

static void expect_sp(int type, int proto, int oflag, int fflag)
{
    expect_type_after_mask = type & ~(NBF | CLF);
    expect_proto = proto;
    expect_oflag = oflag;
    expect_fflag = fflag;
}

static void test_socketpair_ok(void)
{
    int rsv[2] = { -7, -7 }, e;
    struct mfile *f1, *f2;
    struct ps5_bridgenet_stats s0, s1;

    ps5_ad_bridgenet_stats(&s0);
    /* the core's call: STREAM | NONBLOCK | CLOEXEC */
    reset();
    expect_sp(SOCK_STREAM_T | NBF | CLF, 0, 0x100000, 7);
    e = ps5_ki_kern_socketpair(TD, 1, SOCK_STREAM_T | NBF | CLF, 0, rsv);
    CHECK(e == 0 && rsv[0] == 10 && rsv[1] == 11);
    f1 = fdtab[10]; f2 = fdtab[11];
    CHECK(f1 != NULL && f2 != NULL && f1 != f2);
    CHECK(f1 && f2 && f1->f_count == 1 && f2->f_count == 1);                                   /* only the table's reference is left */
    CHECK(f1 && f2 && f1->f_type == 0xf && f2->f_type == 0xf && f1->f_flag == 7 && f2->f_flag == 7);
    CHECK(f1 && f2 && f1->f_ops == (void *)sockops_mem && f2->f_ops == (void *)sockops_mem);
    CHECK(f1 && f2 && f1->cloexec == 1 && f2->cloexec == 1);                                   /* CLOEXEC honoured through falloc */
    CHECK(f1 && f2 && f1->f_data == &socks[0] && f2->f_data == &socks[1]);
    CHECK(socks[0].live && socks[1].live && socks[0].nbio == 1 && socks[1].nbio == 1);
    CHECK(socks[0].owner == f1 && socks[1].owner == f2);
    CHECK(n_socreate == 2 && n_falloc == 2 && n_connect2 == 1 && n_finit == 2 && n_ioctl == 2 && n_close == 0 && n_fdclose == 0 && n_fdrop_last == 0 && n_soclose == 0);
    CHECK(connect_n == 1 && connect_log[0][0] == 0 && connect_log[0][1] == 1);
    CHECK(n_peercred == 1 && peercred_td_ok && peercred_args[0] == socks[0].pcbmem && peercred_args[1] == socks[1].pcbmem && peercred_args[2] == socks[0].pcbmem);
    CHECK(last_socreate.cred == (void *)cred_mem && last_socreate.domain == 1 && last_socreate.type == SOCK_STREAM_T);
    CHECK(ring_lines == 0);
    ps5_ad_bridgenet_stats(&s1);
    CHECK(s1.socketpairs == s0.socketpairs + 1 && s1.refused == s0.refused);

    /* blocking, no CLOEXEC: no FIONBIO, descriptor flag clear, fflag RW only */
    reset();
    expect_sp(SOCK_STREAM_T, 0, 0, 3);
    rsv[0] = rsv[1] = -7;
    e = ps5_ki_kern_socketpair(TD, 1, SOCK_STREAM_T, 0, rsv);
    CHECK(e == 0 && rsv[0] == 10 && rsv[1] == 11 && n_ioctl == 0);
    CHECK(fdtab[10] && fdtab[10]->cloexec == 0 && fdtab[10]->f_flag == 3 && fdtab[11]->f_flag == 3 && socks[0].nbio == 0 && socks[1].nbio == 0);

    /* CLOEXEC only / NONBLOCK only: each flag acts alone */
    reset();
    expect_sp(SOCK_STREAM_T | CLF, 0, 0x100000, 3);
    e = ps5_ki_kern_socketpair(TD, 1, SOCK_STREAM_T | CLF, 0, rsv);
    CHECK(e == 0 && n_ioctl == 0 && fdtab[10]->cloexec == 1 && fdtab[10]->f_flag == 3);
    reset();
    expect_sp(SOCK_STREAM_T | NBF, 0, 0, 7);
    e = ps5_ki_kern_socketpair(TD, 1, SOCK_STREAM_T | NBF, 0, rsv);
    CHECK(e == 0 && n_ioctl == 2 && fdtab[10]->cloexec == 0 && fdtab[10]->f_flag == 7);

    /* the protocol argument is passed on */
    reset();
    expect_sp(SOCK_STREAM_T, 3, 0, 3);
    e = ps5_ki_kern_socketpair(TD, 1, SOCK_STREAM_T, 3, rsv);
    CHECK(e == 0 && last_socreate.proto == 3);

    /* DGRAM: connected both ways, no peer credential copy */
    reset();
    expect_sp(SOCK_DGRAM_T | NBF | CLF, 0, 0x100000, 7);
    e = ps5_ki_kern_socketpair(TD, 1, SOCK_DGRAM_T | NBF | CLF, 0, rsv);
    CHECK(e == 0 && n_connect2 == 2 && connect_log[0][0] == 0 && connect_log[0][1] == 1 && connect_log[1][0] == 1 && connect_log[1][1] == 0 && n_peercred == 0);

    /* a protocol that is not connection-oriented skips the credential copy */
    reset();
    stream_proto.flags = 0;
    expect_sp(SOCK_STREAM_T, 0, 0, 3);
    e = ps5_ki_kern_socketpair(TD, 1, SOCK_STREAM_T, 0, rsv);
    CHECK(e == 0 && n_peercred == 0 && n_connect2 == 1);
    CHECK(viol == 0);
}

static void test_socketpair_failures(void)
{
    int rsv[2], e;
    int type = SOCK_STREAM_T | NBF | CLF;
    int errs[] = { 12, 23, 24 };
    unsigned k;

    for (k = 0; k < 3; k++) {
        int er = errs[k];

        /* first socreate fails: nothing to undo */
        reset(); expect_sp(type, 0, 0x100000, 7); fail_socreate = 1; fail_errno = er; rsv[0] = rsv[1] = -7;
        e = ps5_ki_kern_socketpair(TD, 1, type, 0, rsv);
        CHECK(e == er && rsv[0] == -7 && rsv[1] == -7 && n_socreate == 1 && n_falloc == 0 && n_soclose == 0 && clean() && sockets_closed == 0);

        /* second socreate fails: the first socket is closed */
        reset(); expect_sp(type, 0, 0x100000, 7); fail_socreate = 2; fail_errno = er; rsv[0] = rsv[1] = -7;
        e = ps5_ki_kern_socketpair(TD, 1, type, 0, rsv);
        CHECK(e == er && rsv[0] == -7 && rsv[1] == -7 && n_socreate == 2 && n_falloc == 0 && n_soclose == 1 && clean() && sockets_closed == 1);

        /* first falloc fails: both sockets closed directly */
        reset(); expect_sp(type, 0, 0x100000, 7); fail_falloc = 1; fail_errno = er; rsv[0] = rsv[1] = -7;
        e = ps5_ki_kern_socketpair(TD, 1, type, 0, rsv);
        CHECK(e == er && rsv[0] == -7 && n_falloc == 1 && n_soclose == 2 && n_fdclose == 0 && n_connect2 == 0 && clean() && sockets_closed == 2);

        /* second falloc fails: file 1 closed (table ref) and dropped (local ref), sockets closed directly (the file does not own them yet) */
        reset(); expect_sp(type, 0, 0x100000, 7); fail_falloc = 2; fail_errno = er; rsv[0] = rsv[1] = -7;
        e = ps5_ki_kern_socketpair(TD, 1, type, 0, rsv);
        CHECK(e == er && rsv[0] == -7 && n_falloc == 2 && n_fdclose == 1 && n_fdrop_last == 1 && n_soclose == 2 && n_connect2 == 0 && n_finit == 0 && clean() &&
              sockets_closed == 2 && sockets_closed_by_file == 0 && destroyed_files == 1);

        /* soconnect2 fails: both files unwound, sockets closed directly */
        reset(); expect_sp(type, 0, 0x100000, 7); fail_connect2 = 1; fail_errno = er; rsv[0] = rsv[1] = -7;
        e = ps5_ki_kern_socketpair(TD, 1, type, 0, rsv);
        CHECK(e == er && rsv[0] == -7 && n_fdclose == 2 && n_fdrop_last == 2 && n_soclose == 2 && n_finit == 0 && n_ioctl == 0 && clean() &&
              sockets_closed == 2 && sockets_closed_by_file == 0 && destroyed_files == 2);

        /* the reverse soconnect2 of a DGRAM pair fails too */
        reset(); expect_sp(SOCK_DGRAM_T | NBF | CLF, 0, 0x100000, 7); fail_connect2 = 2; fail_errno = er; rsv[0] = rsv[1] = -7;
        e = ps5_ki_kern_socketpair(TD, 1, SOCK_DGRAM_T | NBF | CLF, 0, rsv);
        CHECK(e == er && rsv[0] == -7 && n_connect2 == 2 && n_fdclose == 2 && n_soclose == 2 && n_peercred == 0 && clean());

        /* FIONBIO fails on the first / second descriptor: both closed with kern_close, the files own the sockets */
        reset(); expect_sp(type, 0, 0x100000, 7); fail_ioctl = 1; fail_errno = er; rsv[0] = rsv[1] = -7;
        e = ps5_ki_kern_socketpair(TD, 1, type, 0, rsv);
        CHECK(e == er && rsv[0] == -7 && n_ioctl == 1 && n_close == 2 && n_soclose == 0 && n_fdclose == 0 && clean() && sockets_closed == 2 && sockets_closed_by_file == 2);
        reset(); expect_sp(type, 0, 0x100000, 7); fail_ioctl = 2; fail_errno = er; rsv[0] = rsv[1] = -7;
        e = ps5_ki_kern_socketpair(TD, 1, type, 0, rsv);
        CHECK(e == er && rsv[0] == -7 && n_ioctl == 2 && n_close == 2 && n_soclose == 0 && clean() && sockets_closed == 2 && sockets_closed_by_file == 2);
    }
    CHECK(viol == 0);
}

static void test_socketpair_refusals(void)
{
    int rsv[2] = { -7, -7 }, e;
    struct ps5_bridgenet_stats s0, s1;

    reset();
    ps5_ad_bridgenet_stats(&s0);
    /* a domain other than AF_UNIX: the Sony body hardcodes the AF_UNIX file type; refused with one ring line, nothing called */
    e = ps5_ki_kern_socketpair(TD, 2, SOCK_STREAM_T, 0, rsv);
    ps5_ad_bridgenet_stats(&s1);
    CHECK(e == PS5_BRIDGENET_ENOSYS && s1.refused == s0.refused + 1 && ring_lines == 1);
    CHECK(n_socreate == 0 && n_falloc == 0 && n_soclose == 0 && rsv[0] == -7 && clean());
    e = ps5_ki_kern_socketpair(TD, 0, SOCK_STREAM_T, 0, rsv);
    CHECK(e == PS5_BRIDGENET_ENOSYS && ring_lines == 2 && n_socreate == 0);
    /* a NULL result array is a plain fault, no kernel call */
    e = ps5_ki_kern_socketpair(TD, 1, SOCK_STREAM_T, 0, NULL);
    CHECK(e == 14 && n_socreate == 0 && ring_lines == 2);
    CHECK(viol == 0);
}

static void test_readv_writev(void)
{
    struct muio u;
    int e;

    /* readv on a read/write file: fget mode 1, dispatcher (td, fd, fp, uio, -1, 0), reference taken and released, no destructor */
    reset(); fget_expect_mode = 1;
    memset(&u, 0, sizeof(u)); u.rw = 0xdead; u.resid = 100; disp_consume = 40;
    e = ps5_ki_kern_readv(TD, 5, &u);
    CHECK(e == 0 && disp_called == 1 && n_fget == 1 && u.resid == 60 && u.rw == 0 && u.td == (unsigned long long)TD && u.offset == (unsigned long long)-1ll);
    CHECK(last_disp.fp == &rwfile && last_disp.fd == 5 && last_disp.uio == &u && last_disp.td == TD && last_disp.off == -1 && last_disp.flags == 0);
    CHECK(rwfile.f_count == 1 && n_fdrop_last == 0 && TD_RET == 40);

    /* writev: mode 2, UIO_WRITE */
    reset(); fget_expect_mode = 2;
    memset(&u, 0, sizeof(u)); u.rw = 0xdead; u.resid = 10; disp_consume = 10;
    e = ps5_ki_kern_writev(TD, 5, &u);
    CHECK(e == 0 && disp_called == 1 && u.rw == 1 && u.resid == 0 && rwfile.f_count == 1 && n_fdrop_last == 0 && last_disp.fp == &rwfile);

    /* dispatcher errors are returned and the reference is still released (EAGAIN, EPIPE, scripted others) */
    {
        int errs[] = { 35, 32, 4, 5 }, i;

        for (i = 0; i < 4; i++) {
            reset(); fget_expect_mode = 2;
            memset(&u, 0, sizeof(u)); u.rw = 0xdead; u.resid = 5; disp_err = errs[i];
            e = ps5_ki_kern_writev(TD, 7, &u);
            CHECK(e == errs[i] && wofile.f_count == 1 && n_fdrop_last == 0);
            reset(); fget_expect_mode = 1;
            memset(&u, 0, sizeof(u)); u.rw = 0xdead; u.resid = 5; disp_err = errs[i];
            e = ps5_ki_kern_readv(TD, 6, &u);
            CHECK(e == errs[i] && rofile.f_count == 1 && n_fdrop_last == 0);
        }
    }

    /* access mode: a read-only file cannot be written, a write-only file cannot be read (EBADF from the lookup, the dispatcher is never reached) */
    reset(); fget_expect_mode = 2;
    memset(&u, 0, sizeof(u)); u.rw = 0xdead; u.resid = 5;
    e = ps5_ki_kern_writev(TD, 6, &u);
    CHECK(e == 9 && disp_called == 0 && rofile.f_count == 1 && n_fdrop_last == 0);
    reset(); fget_expect_mode = 1;
    e = ps5_ki_kern_readv(TD, 7, &u);
    CHECK(e == 9 && disp_called == 0 && wofile.f_count == 1 && n_fdrop_last == 0);

    /* a bad descriptor: EBADF, no dispatcher, no destructor */
    reset(); fget_expect_mode = 1;
    e = ps5_ki_kern_readv(TD, 99, &u);
    CHECK(e == 9 && disp_called == 0 && n_fget == 1 && n_fdrop_last == 0);
    reset(); fget_expect_mode = 2;
    e = ps5_ki_kern_writev(TD, 99, &u);
    CHECK(e == 9 && disp_called == 0 && n_fget == 1 && n_fdrop_last == 0);

    /* the table's reference vanishes while the dispatcher runs (another thread closes the descriptor): the adapter's drop is the last one and calls the destructor once */
    reset(); fget_expect_mode = 1; disp_steal_table_ref = 1;
    memset(&u, 0, sizeof(u)); u.rw = 0xdead; u.resid = 3; disp_consume = 3;
    rwfile.f_count = 1;
    e = ps5_ki_kern_readv(TD, 5, &u);
    CHECK(e == 0 && n_drop_last_at_disp == 0 && n_fdrop_last == 1 && rwfile.f_count == 0 && !rwfile.live);
    reset(); fget_expect_mode = 2; disp_steal_table_ref = 1;
    memset(&u, 0, sizeof(u)); u.rw = 0xdead; u.resid = 3; disp_consume = 3;
    e = ps5_ki_kern_writev(TD, 5, &u);
    CHECK(e == 0 && n_fdrop_last == 1 && rwfile.f_count == 0);

    /* NULL uio: refused with EINVAL before any kernel call */
    reset(); fget_expect_mode = 1;
    e = ps5_ki_kern_readv(TD, 5, NULL);
    CHECK(e == 22 && n_fget == 0 && disp_called == 0);
    e = ps5_ki_kern_writev(TD, 5, NULL);
    CHECK(e == 22 && n_fget == 0 && disp_called == 0);
    CHECK(viol == 0);
}

static void test_m_get2(void)
{
    void *m;

    reset();
    get2_ret = mbuf_mem;
    m = ps5_ki_m_get2(24, 2, 14, 0);
    CHECK(m == mbuf_mem && n_get2 == 1 && last_get2.size == 24 && last_get2.how == 0x401 && last_get2.type == 14 && last_get2.flags == 0);
    get2_ret = NULL;
    m = ps5_ki_m_get2(0x3000, 1, 14, 0);
    CHECK(m == NULL && n_get2 == 2 && last_get2.size == 0x3000 && last_get2.how == 1);
    get2_ret = mbuf_mem;                                  /* M_WAITOK never sleeps in the page allocator: M_NOWAIT with the reserve, again after a pause */
    get2_fail = 3;
    n_get2 = n_get2_pause = 0;
    m = ps5_ki_m_get2(24, 2, 14, 0);
    CHECK(m == mbuf_mem && n_get2 == 4 && n_get2_pause == 3 && (last_get2.how & 2) == 0 && (last_get2.how & 1) && (last_get2.how & 0x400));
    CHECK(viol == 0);
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    bind_golden_table(argv[1]);
    test_bind_install();
    test_socketpair_ok();
    test_socketpair_failures();
    test_socketpair_refusals();
    test_readv_writev();
    test_m_get2();
    printf("%d checks, %d failures, %d model violations\n", checks, failures, viol);
    return failures == 0 && viol == 0 ? 0 : 1;
}
