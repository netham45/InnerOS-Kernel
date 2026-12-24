/*
 * ps5_ad_fdnet_host.c - host test of core/target/ps5/ps5_ad_fdnet.c against a scripted model of the Sony 10.60 entries (docs/ps5_ad/fdnet.md).
 * The model enforces every argument contract the adapters rely on (fget mode 0 and zeroed out, accept flags 1, args records, rights records, sockopt record
 * fields and segment, uio fields, lock discipline of the upcall fields, reference balance of every held file, control mbuf consumed exactly once) and counts
 * violations; the checks below compare results and model state.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_fdnet.h"
#include <time.h>
#include "ps5_fw.h"
#include "ps5_cfi.h"
#include "lkl_keep.h"
#include "lkl_kimports.h"
#include "dev_internal.h"

static int ring_lines;                   /* lkl_printf calls: one ring line per refusal */
int lkl_printf(const char *fmt, ...) { (void)fmt; ring_lines++; return 0; }
lkl_u64 lkl_mw_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (lkl_u64)ts.tv_sec * 1000000000ull + (lkl_u64)ts.tv_nsec; }   /* the write log's clock (core/dev/dev_blk_file.c) */

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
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

static int viol;                         /* model contract violations */
#define VIOL_IF(c) do { if (c) { viol++; printf("VIOLATION %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- objects ---- */
struct fake_file {
    void *f_data;                        /* +0 */
    char pad[0x18];
    unsigned short f_type;               /* +0x20 */
    unsigned short pad2;
    unsigned int f_flag;                 /* +0x24 */
    int f_count;                         /* +0x28 */
};
_Static_assert(__builtin_offsetof(struct fake_file, f_type) == 0x20 && __builtin_offsetof(struct fake_file, f_count) == 0x28, "file layout");

static struct fake_file fileA, fileB, fileC;
static unsigned char soA[0x400] __attribute__((aligned(16)));
static unsigned char soB[0x400] __attribute__((aligned(16)));
static unsigned char soC[0x400] __attribute__((aligned(16)));
static unsigned char td_mem[0x600] __attribute__((aligned(16)));
static unsigned char proc_mem[0x400] __attribute__((aligned(16)));
static void *const TD = td_mem;
#define TD_RET (*(unsigned long long *)(td_mem + 0x408))
#define PROC_LOCK_WORD ((void *)(proc_mem + 0x148))

static int held_n; static void *held[8];
static int lock_calls, unlock_calls;
static void *first_lock, *first_unlock;      /* the most recent lock word taken / released */
static int is_held(void *w) { int i; for (i = 0; i < held_n; i++) if (held[i] == w) return 1; return 0; }

static void m_lock(void *w, int opts, const char *file, int line)
{
    VIOL_IF(opts != 0 || file != NULL || line != 0);
    VIOL_IF(is_held(w));                 /* the mutex is not recursive */
    VIOL_IF(held_n >= 8);
    held[held_n++] = w;
    first_lock = w;
    lock_calls++;
}
static unsigned live_at_unlock;                 /* stats.upcall_live at the moment the most recent lock word was released */
static void m_unlock(void *w, int opts, const char *file, int line)
{
    int i;
    struct ps5_fdnet_stats s;

    VIOL_IF(opts != 0 || file != NULL || line != 0);
    VIOL_IF(!is_held(w));
    for (i = 0; i < held_n; i++)
        if (held[i] == w) { held[i] = held[--held_n]; break; }
    first_unlock = w;
    unlock_calls++;
    ps5_ad_fdnet_stats(&s);
    live_at_unlock = s.upcall_live;
}

/* ---- scripted Sony entries ---- */
static int n_fget, n_fdrop, n_openat, n_fsync, n_socket, n_listen, n_accept, n_getsock, n_shutdown, n_sosend, n_setopt, n_getopt, n_freem, n_clear, n_sig;
static int last_fsync_full, last_fsync_fd, fsync_ret;
static int openat_ret; static struct { void *td; int dirfd; const char *path; int pathseg, flags, mode; } last_openat;
static int socket_ret, socket_fd = 9; static unsigned last_sock[3];
static int listen_ret; static unsigned last_listen[2];
static int accept_ret_override; static void **last_accept_name; static unsigned *last_accept_len; static int accept_fd = 12;
static int shutdown_ret; static int last_how; static void *last_shutdown_so;
static unsigned long long expect_rights0;     /* the lookup of the operation under test must carry exactly these rights */
static int sosend_err;                        /* scripted sosend result */
static int uiotombuf_fail;                    /* this many m_uiotombuf calls find no memory */
static int n_uiotombuf, n_pause, last_how_mbuf, last_align, last_len;
static unsigned char chain[4];                /* the mbuf chain: a token */
static struct { void *so, *to, *top, *control, *td7; int flags; unsigned long long iov, iovcnt, resid0, offset; unsigned segflg, rw; unsigned long long uio_td; } last_send;
static int control_live;                      /* 1 while a control mbuf has not been consumed; 2 after */
static int sosetopt_ret, sogetopt_ret; static unsigned sogetopt_valsize_out = 4;
static struct { void *so; unsigned dir, level, name; unsigned long long val, valsize, td; void *td3; unsigned char bytes[16]; } last_set, last_get;
static unsigned char get_out[16] = { 1, 2, 3, 4 };

static struct fake_file *fd_lookup(int fd)
{
    if (fd == 5) return &fileA;
    if (fd == 6) return &fileB;
    return NULL;
}

static int m_fget(void *td, int fd, void **out, int mode)
{
    struct fake_file *f = fd_lookup(fd);

    n_fget++;
    VIOL_IF(out == NULL);
    VIOL_IF(td != TD);
    VIOL_IF(mode != 0);                  /* the access-mode word: 0 = unrestricted (dis 0x749808-0x749840) */
    *out = NULL;                         /* zeroed first (dis 0x74975e) */
    if (f == NULL) return 9;
    f->f_count++;
    *out = f;
    return 0;
}
static int m_fdrop(void *fp, void *td)
{
    struct fake_file *f = fp;

    n_fdrop++;
    VIOL_IF(td != TD);
    VIOL_IF(f != &fileA && f != &fileB && f != &fileC);
    VIOL_IF(f->f_count <= 0);
    f->f_count--;
    return 0;
}
static int openat_seventh = -1;
static int m_openat(void *td, int dirfd, const char *path, int pathseg, int flags, int mode, int seventh)
{
    n_openat++;
    openat_seventh = seventh;
    VIOL_IF(seventh != 0);               /* every Sony caller passes 0 */
    last_openat.td = td; last_openat.dirfd = dirfd; last_openat.path = path; last_openat.pathseg = pathseg; last_openat.flags = flags; last_openat.mode = mode;
    return openat_ret;
}
static int m_fsync(void *td, int fd, int full)
{
    n_fsync++;
    VIOL_IF(td != TD);
    VIOL_IF(full != 0 && full != 1);
    last_fsync_full = full; last_fsync_fd = fd;
    return fsync_ret;
}
static int m_socket(void *td, const unsigned long long *a)
{
    n_socket++;
    VIOL_IF(td != TD || a == NULL);
    last_sock[0] = (unsigned)a[0]; last_sock[1] = (unsigned)a[1]; last_sock[2] = (unsigned)a[2];
    VIOL_IF((a[0] >> 32) != 0 || (a[1] >> 32) != 0 || (a[2] >> 32) != 0);
    VIOL_IF((last_sock[1] & 0x10000000u) != 0);       /* the body cannot honour CLOEXEC */
    if (socket_ret == 0) TD_RET = (unsigned long long)socket_fd;
    return socket_ret;
}
static int m_listen(void *td, const unsigned long long *a)
{
    n_listen++;
    VIOL_IF(td != TD || a == NULL);
    last_listen[0] = (unsigned)a[0]; last_listen[1] = (unsigned)a[1];
    return listen_ret;
}
static int m_accept(void *td, int fd, void **name, unsigned *namelen, int flags, void **fpp)
{
    n_accept++;
    VIOL_IF(td != TD);
    VIOL_IF(flags != 1);                 /* ACCEPT4_INHERIT, as the Sony sys_accept passes it */
    last_accept_name = name; last_accept_len = namelen;
    if (fpp) *fpp = NULL;
    if (fd != 5) return 9;
    if (accept_ret_override) return accept_ret_override;
    if (fpp == NULL) return 22;
    fileC.f_count = 1;                   /* the reference handed to the caller */
    *fpp = &fileC;
    TD_RET = (unsigned long long)accept_fd;
    return 0;
}
static int m_getsock(void *td, int fd, const unsigned long long *rights, void **fpp, unsigned *flagsp, void *caps)
{
    struct fake_file *f = fd_lookup(fd);

    n_getsock++;
    VIOL_IF(td != TD || fpp == NULL || rights == NULL);
    VIOL_IF(flagsp != NULL || caps != NULL);
    VIOL_IF(rights != NULL && (rights[0] != expect_rights0 || rights[1] != 0x0400000000000000ull));
    *fpp = NULL;
    if (f == NULL) return 9;
    if (f == &fileB && f->f_type != 2) return 38;
    f->f_count++;
    *fpp = f;
    return 0;
}
static int m_soshutdown(void *so, int how)
{
    n_shutdown++;
    last_shutdown_so = so; last_how = how;
    return shutdown_ret;
}
struct muio { unsigned long long iov, iovcnt, offset, resid; unsigned segflg, rw; unsigned long long td; };

static void *m_uiotombuf(void *uio, int how, int len, int align, int flags)
{
    struct muio *u = uio;

    n_uiotombuf++;
    last_how_mbuf = how; last_align = align; last_len = len;
    VIOL_IF(flags != 2);                              /* M_PKTHDR */
    last_send.iov = u->iov; last_send.iovcnt = u->iovcnt; last_send.resid0 = u->resid; last_send.offset = u->offset; last_send.segflg = u->segflg; last_send.rw = u->rw;
    last_send.uio_td = u->td;
    if (uiotombuf_fail != 0) { uiotombuf_fail--; return NULL; }          /* nothing consumed */
    u->resid -= (unsigned long long)len < u->resid ? (unsigned long long)len : u->resid;
    return chain;
}
static int m_sosend(void *so, void *to, void *uio, void *top, void *control, int flags, void *td7)
{
    n_sosend++;
    last_send.so = so; last_send.to = to; last_send.top = top; last_send.control = control; last_send.flags = flags; last_send.td7 = td7;
    VIOL_IF(uio != NULL || top != (void *)chain);     /* the chain is built outside sosend, which therefore never sleeps for memory */
    VIOL_IF(td7 != TD);
    ((unsigned char *)so)[0x12] |= 0x80;
    if (control) { VIOL_IF(control_live != 1); control_live = 2; }      /* sosend consumes the control mbuf */
    return sosend_err;
}
static int m_pause(const char *wmesg, long long sbt, long long pr, int flags)
{
    (void)wmesg; (void)pr; (void)flags;
    VIOL_IF(sbt <= 0);
    n_pause++;
    return 0;
}

/* the socket the send length is read from: so_proto->pr_flags and so_snd's counters */
struct lkl_kabi lkl_core_kabi = { .socket_so_snd = 0x1d0, .sockbuf_sb_hiwat = 0, .sockbuf_sb_ccc = 4, .sockbuf_sb_mbmax = 8, .sockbuf_sb_mbcnt = 12,
                                        .sockbuf_sb_lowat = 16 };
static unsigned char protosw[0x100] __attribute__((aligned(16)));

static void model_sndbuf(unsigned char *so, unsigned hiwat, unsigned used, unsigned lowat, int atomic)
{
    unsigned *sb = (unsigned *)(so + 0x1d0);

    *(void **)(so + ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_PROTO)) = protosw;
    *(unsigned short *)(protosw + ps5_fw(PS5_FW_PS5_OFF_PROTOSW_FLAGS)) = atomic ? 1 : 0;
    sb[0] = hiwat; sb[1] = used; sb[2] = 8 * hiwat; sb[3] = 0; sb[4] = lowat;
}
static int m_sosetopt(void *so, void *sopt, void *td)
{
    struct { unsigned dir, level, name, pad; unsigned long long val, valsize, td; } *o = sopt;

    n_setopt++;
    last_set.so = so; last_set.dir = o->dir; last_set.level = o->level; last_set.name = o->name; last_set.val = o->val; last_set.valsize = o->valsize; last_set.td = o->td; last_set.td3 = td;
    VIOL_IF(o->pad != 0);
    if (o->td == 0 && o->val != 0 && o->valsize != 0 && o->valsize <= 16) memcpy(last_set.bytes, (void *)o->val, (size_t)o->valsize);
    return sosetopt_ret;
}
static int m_sogetopt(void *so, void *sopt)
{
    struct { unsigned dir, level, name, pad; unsigned long long val, valsize, td; } *o = sopt;

    n_getopt++;
    last_get.so = so; last_get.dir = o->dir; last_get.level = o->level; last_get.name = o->name; last_get.val = o->val; last_get.valsize = o->valsize; last_get.td = o->td;
    VIOL_IF(o->pad != 0);
    if (sogetopt_ret == 0 && o->val != 0) memcpy((void *)o->val, get_out, o->valsize < sogetopt_valsize_out ? (size_t)o->valsize : sogetopt_valsize_out);
    if (sogetopt_ret == 0) o->valsize = sogetopt_valsize_out;
    return sogetopt_ret;
}
static void m_freem(void *m)
{
    n_freem++;
    VIOL_IF(m == NULL);
    VIOL_IF(control_live != 1);          /* freed once, and not after sosend consumed it */
    control_live = 2;
}
static void m_soupcall_clear(void *so, int which)
{
    char *sb = (char *)so + (which == 1 ? 0x88 : 0x1d0);

    n_clear++;
    VIOL_IF(which != 1 && which != 2);
    VIOL_IF(!is_held(sb + 0x68));        /* it locks nothing: the caller must hold this sockbuf's lock */
    *(unsigned long long *)(sb + 0x108) = 0;
    *(unsigned long long *)(sb + 0x110) = 0;
    *(unsigned char *)(sb + 0xf0) &= 0xdf;
}
static int sig_expect_locked = 1;
static void m_tdsignal(void *td, int sig)
{
    n_sig++;
    VIOL_IF(td != TD || sig != 13);
    if (sig_expect_locked) VIOL_IF(!is_held(PROC_LOCK_WORD));
}

/* the CFI thunk table stand-in: 0xa5 eight-byte slots */
static unsigned char thunks[0xa5 * 8 + 64] __attribute__((aligned(16)));
typedef int (*upfn)(void *, void *, int);
#define THUNK(i) ((upfn)(void *)(thunks + (i) * 8))

static struct ps5_fdnet_raw mocks;
static void bind_mocks(void)
{
    mocks.fget = m_fget; mocks.fdrop = m_fdrop; mocks.openat = m_openat; mocks.fsync = m_fsync;
    mocks.socket_body = m_socket; mocks.listen_body = m_listen; mocks.accept4 = m_accept; mocks.getsock = m_getsock;
    mocks.soshutdown = m_soshutdown; mocks.sosend = m_sosend; mocks.m_uiotombuf = m_uiotombuf; mocks.sosetopt = m_sosetopt; mocks.sogetopt = m_sogetopt;
    mocks.m_freem = m_freem; mocks.soupcall_clear = m_soupcall_clear; mocks.mtx_lock = m_lock; mocks.mtx_unlock = m_unlock; mocks.tdsignal = m_tdsignal;
    mocks.upcall_lo = (unsigned long long)(void *)thunks; mocks.upcall_n = 0xa5; mocks.uio_sysspace = 1;
    ps5_ad_fdnet_bind_raw(&mocks);
}

static void reset(void)
{
    memset(&fileA, 0, sizeof(fileA)); memset(&fileB, 0, sizeof(fileB)); memset(&fileC, 0, sizeof(fileC));
    memset(soA, 0, sizeof(soA)); memset(soB, 0, sizeof(soB)); memset(soC, 0, sizeof(soC));
    memset(td_mem, 0, sizeof(td_mem)); memset(proc_mem, 0, sizeof(proc_mem));
    fileA.f_data = soA; fileA.f_type = 2; fileB.f_data = soB; fileB.f_type = 0; fileC.f_data = soC; fileC.f_type = 2;
    *(void **)(td_mem + 8) = proc_mem;
    held_n = 0;
    sosend_err = 0; control_live = 0; sosetopt_ret = 0; sogetopt_ret = 0; sogetopt_valsize_out = 4;
    shutdown_ret = 0; socket_ret = 0; listen_ret = 0; accept_ret_override = 0; openat_ret = 0; fsync_ret = 0;
    n_fget = n_fdrop = n_openat = n_fsync = n_socket = n_listen = n_accept = n_getsock = n_shutdown = n_sosend = n_setopt = n_getopt = n_freem = n_clear = n_sig = 0;
    n_uiotombuf = n_pause = uiotombuf_fail = 0;
    lock_calls = unlock_calls = 0;
}

static int files_balanced(void) { return fileA.f_count == 0 && fileB.f_count == 0; }

struct msg { unsigned long long name; unsigned namelen, pad; unsigned long long iov; int iovlen, pad2; unsigned long long control; unsigned controllen, flags; };
struct iov { unsigned long long base, len; };
_Static_assert(sizeof(struct msg) == 48, "msghdr");

/* every adapter is assignable to its typed lkl_kimports member (a signature drift is a compile error here) */
static void typecheck(struct lkl_kimports *k)
{
    k->fget = ps5_ki_fget; k->kern_openat = ps5_ki_kern_openat; k->kern_fsync = ps5_ki_kern_fsync; k->kern_socket = ps5_ki_kern_socket;
    k->kern_listen = ps5_ki_kern_listen; k->kern_accept = ps5_ki_kern_accept; k->kern_sendit = ps5_ki_kern_sendit; k->kern_recvit = ps5_ki_kern_recvit;
    k->sosend = ps5_ki_sosend;
    k->kern_setsockopt = ps5_ki_kern_setsockopt; k->kern_getsockopt = ps5_ki_kern_getsockopt; k->kern_shutdown = ps5_ki_kern_shutdown;
    k->soupcall_set = ps5_ki_soupcall_set; k->soupcall_clear = ps5_ki_soupcall_clear; k->solisten_upcall_set = ps5_ki_solisten_upcall_set;
}

static void test_bind_install(void)
{
    struct ps5_bases b = { 0xffffffff9bc50000ull, 0xffffffff9bc50000ull };
    struct ps5_fdnet_raw r;
    static struct lkl_kimports imp;
    struct lkl_kimports *k = &imp;

    ps5_ad_fdnet_bind(&b);
    ps5_ad_fdnet_raw_get(&r);
    CHECK((unsigned long long)(void *)r.fget == ps5_fw_text(PS5_FW_KIMPORTS_FGET, &b));
    CHECK((unsigned long long)(void *)r.fdrop == ps5_fw_text(PS5_FW_KIMPORTS_FDROP, &b));
    CHECK((unsigned long long)(void *)r.openat == ps5_fw_text(PS5_FW_KIMPORTS_KERN_OPENAT, &b));
    CHECK((unsigned long long)(void *)r.fsync == ps5_fw_text(PS5_FW_KIMPORTS_KERN_FSYNC, &b));
    CHECK((unsigned long long)(void *)r.socket_body == ps5_fw_text(PS5_FW_KIMPORTS_KERN_SOCKET, &b));
    CHECK((unsigned long long)(void *)r.listen_body == ps5_fw_text(PS5_FW_KIMPORTS_KERN_LISTEN, &b));
    CHECK((unsigned long long)(void *)r.accept4 == ps5_fw_text(PS5_FW_KIMPORTS_KERN_ACCEPT, &b));
    CHECK((unsigned long long)(void *)r.getsock == ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_GETSOCK, &b));
    CHECK((unsigned long long)(void *)r.soshutdown == ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOSHUTDOWN, &b));
    CHECK((unsigned long long)(void *)r.sosend == ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOSEND, &b));
    CHECK((unsigned long long)(void *)r.sosetopt == ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOSETOPT, &b));
    CHECK((unsigned long long)(void *)r.sogetopt == ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOGETOPT, &b));
    CHECK((unsigned long long)(void *)r.m_freem == ps5_fw_text(PS5_FW_KIMPORTS_M_FREEM, &b));
    CHECK((unsigned long long)(void *)r.soupcall_clear == ps5_fw_text(PS5_FW_KIMPORTS_SOUPCALL_CLEAR, &b));
    CHECK((unsigned long long)(void *)r.mtx_lock == ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, &b));
    CHECK((unsigned long long)(void *)r.mtx_unlock == ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, &b));
    CHECK((unsigned long long)(void *)r.tdsignal == ps5_fw_text(PS5_FW_KIMPORTS_TDSIGNAL, &b));
    CHECK(r.upcall_lo == ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, &b) && r.upcall_n == ps5_fw(PS5_FW_PS5_CONST_UPCALL_THUNKS) && r.uio_sysspace == ps5_fw(PS5_FW_KABI_CONSTANT_UIO_SYSSPACE));
    CHECK(ps5_ad_fdnet_upcall_ok(ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, &b) + 0));
    CHECK(ps5_ad_fdnet_upcall_ok(ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, &b) + 1312));         /* the 0xa5th thunk */
    CHECK(!ps5_ad_fdnet_upcall_ok(ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, &b) + 1320));        /* the ud2 right behind the table */
    CHECK(!ps5_ad_fdnet_upcall_ok(ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, &b) + -1));
    CHECK(!ps5_ad_fdnet_upcall_ok(ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, &b) + 1));        /* not 8-aligned: ror 3 pushes it out of range */
    CHECK(!ps5_ad_fdnet_upcall_ok(ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, &b) + 4));
    CHECK(!ps5_ad_fdnet_upcall_ok(0));
    CHECK(!ps5_ad_fdnet_upcall_ok(b.text + 0x2b5a30ull));        /* the loader's own thunks lie outside the table */
    memset(&imp, 0, sizeof(imp));
    k->pause_sbt = (void *)m_pause;                       /* what the channel sends pause with */
    ps5_ad_fdnet_install(k);
    typecheck(k);
    CHECK(*(unsigned long long *)(void *)&k->fget == (unsigned long long)ps5_ki_fget);
    CHECK(*(unsigned long long *)(void *)&k->kern_openat == (unsigned long long)ps5_ki_kern_openat);
    CHECK(*(unsigned long long *)(void *)&k->kern_fsync == (unsigned long long)ps5_ki_kern_fsync);
    CHECK(*(unsigned long long *)(void *)&k->kern_socket == (unsigned long long)ps5_ki_kern_socket);
    CHECK(*(unsigned long long *)(void *)&k->kern_listen == (unsigned long long)ps5_ki_kern_listen);
    CHECK(*(unsigned long long *)(void *)&k->kern_accept == (unsigned long long)ps5_ki_kern_accept);
    CHECK(*(unsigned long long *)(void *)&k->kern_sendit == (unsigned long long)ps5_ki_kern_sendit);
    CHECK(*(unsigned long long *)(void *)&k->sosend == (unsigned long long)ps5_ki_sosend);
    CHECK(*(unsigned long long *)(void *)&k->kern_recvit == (unsigned long long)ps5_ki_kern_recvit);
    CHECK(*(unsigned long long *)(void *)&k->kern_setsockopt == (unsigned long long)ps5_ki_kern_setsockopt);
    CHECK(*(unsigned long long *)(void *)&k->kern_getsockopt == (unsigned long long)ps5_ki_kern_getsockopt);
    CHECK(*(unsigned long long *)(void *)&k->kern_shutdown == (unsigned long long)ps5_ki_kern_shutdown);
    CHECK(*(unsigned long long *)(void *)&k->soupcall_set == (unsigned long long)ps5_ki_soupcall_set);
    CHECK(*(unsigned long long *)(void *)&k->soupcall_clear == (unsigned long long)ps5_ki_soupcall_clear);
    CHECK(*(unsigned long long *)(void *)&k->solisten_upcall_set == (unsigned long long)ps5_ki_solisten_upcall_set);
    bind_mocks();
}

static void test_fget(void)
{
    static const unsigned long long empty[4] = { 0x0200000000000000ull, 0x0400000000000000ull, 0, 0 };
    static const unsigned long long other[2] = { 0x0200000000000002ull, 0x0400000000000000ull };
    void *fp = (void *)1;
    int e;

    reset();
    e = ps5_ki_fget(TD, 5, NULL, &fp);
    CHECK(e == 0 && fp == &fileA && fileA.f_count == 1 && n_fget == 1);
    (void)m_fdrop(fp, TD);
    CHECK(files_balanced());
    fp = (void *)1;
    e = ps5_ki_fget(TD, 6, empty, &fp);                          /* the rights the core builds with cap_rights_init_(0, r, 0) */
    CHECK(e == 0 && fp == &fileB && n_fget == 2);
    (void)m_fdrop(fp, TD);
    fp = (void *)1;
    e = ps5_ki_fget(TD, 77, NULL, &fp);
    CHECK(e == 9 && fp == NULL && files_balanced());
    n_fget = 0;
    e = ps5_ki_fget(TD, 5, other, &fp);                          /* a non-empty rights set cannot become a mode: refused, nothing called */
    CHECK(e == PS5_FDNET_ENOSYS && n_fget == 0 && files_balanced());
    e = ps5_ki_fget(TD, 5, NULL, NULL);
    CHECK(e == 22 && n_fget == 0);
    CHECK(viol == 0);
}

static void test_files(void)
{
    reset();
    TD_RET = 0;
    openat_ret = 0;
    CHECK(ps5_ki_kern_openat(TD, -100, "/dev/x", 1, 0x0002, 0644) == 0);
    CHECK(n_openat == 1 && openat_seventh == 0 && last_openat.td == TD && last_openat.dirfd == -100 && last_openat.pathseg == 1 && last_openat.flags == 2 && last_openat.mode == 0644);
    CHECK(strcmp(last_openat.path, "/dev/x") == 0);
    openat_ret = 2;
    CHECK(ps5_ki_kern_openat(TD, -100, "/nope", 1, 0, 0) == 2);
    CHECK(ps5_ki_kern_fsync(TD, 5, 1) == 0 && last_fsync_full == 1 && last_fsync_fd == 5);
    CHECK(ps5_ki_kern_fsync(TD, 5, 0) == 0 && last_fsync_full == 0);
    fsync_ret = 9;
    CHECK(ps5_ki_kern_fsync(TD, 99, 1) == 9 && n_fsync == 3);
    CHECK(viol == 0);
}

static void test_socket_listen_accept(void)
{
    void *name = (void *)5; unsigned nl = 9;
    void *fp = (void *)1;
    int e;

    reset();
    e = ps5_ki_kern_socket(TD, 1, 1 | 0x20000000, 0);            /* AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK */
    CHECK(e == 0 && n_socket == 1 && last_sock[0] == 1 && last_sock[1] == (1u | 0x20000000u) && last_sock[2] == 0 && TD_RET == 9);
    e = ps5_ki_kern_socket(TD, 2, 2, 17);
    CHECK(e == 0 && last_sock[0] == 2 && last_sock[1] == 2 && last_sock[2] == 17);
    e = ps5_ki_kern_socket(TD, 1, 1 | 0x10000000, 0);            /* SOCK_CLOEXEC cannot be honoured: refused */
    CHECK(e == PS5_FDNET_ENOSYS && n_socket == 2);
    e = ps5_ki_kern_socket(TD, -1, 1, -2);                       /* negative values travel as their 32-bit patterns only */
    CHECK(e == 0 && last_sock[0] == 0xffffffffu && last_sock[2] == 0xfffffffeu);
    socket_ret = 43;
    CHECK(ps5_ki_kern_socket(TD, 99, 1, 0) == 43);

    e = ps5_ki_kern_listen(TD, 5, 128);
    CHECK(e == 0 && n_listen == 1 && last_listen[0] == 5 && last_listen[1] == 128);
    listen_ret = 9;
    CHECK(ps5_ki_kern_listen(TD, 77, -1) == 9 && last_listen[1] == 0xffffffffu);

    reset();
    e = ps5_ki_kern_accept(TD, 5, NULL, NULL, &fp);              /* the core's call (core/net/net_nat_tcp.inc) */
    CHECK(e == 0 && fp == &fileC && fileC.f_count == 1 && TD_RET == 12 && last_accept_name == NULL && last_accept_len == NULL);
    e = ps5_ki_kern_accept(TD, 5, &name, &nl, &fp);
    CHECK(e == 0 && last_accept_name == &name && last_accept_len == &nl);
    accept_ret_override = 35;
    e = ps5_ki_kern_accept(TD, 5, NULL, NULL, &fp);              /* empty non-blocking queue: EAGAIN, *fp zeroed */
    CHECK(e == 35 && fp == NULL);
    fp = (void *)1;
    e = ps5_ki_kern_accept(TD, 77, NULL, NULL, &fp);
    CHECK(e == 9 && fp == NULL);
    CHECK(viol == 0);
}

static void test_shutdown(void)
{
    int e;

    reset();
    expect_rights0 = 0x0200004000000000ull;
    e = ps5_ki_kern_shutdown(TD, 5, 2);
    CHECK(e == 0 && n_getsock == 1 && n_shutdown == 1 && last_shutdown_so == soA && last_how == 2 && n_fdrop == 1 && files_balanced());
    shutdown_ret = 57;                                           /* ENOTCONN is reported (the Sony body would turn it into 0) */
    e = ps5_ki_kern_shutdown(TD, 5, 1);
    CHECK(e == 57 && files_balanced());
    shutdown_ret = 22;
    CHECK(ps5_ki_kern_shutdown(TD, 5, 7) == 22 && last_how == 7 && files_balanced());
    n_shutdown = 0;
    e = ps5_ki_kern_shutdown(TD, 77, 0);
    CHECK(e == 9 && n_shutdown == 0 && files_balanced());
    e = ps5_ki_kern_shutdown(TD, 6, 0);                          /* not a socket (the lookup refuses) */
    CHECK(e == 38 && n_shutdown == 0 && files_balanced());
    CHECK(viol == 0);
}

static void test_setopt(void)
{
    int v = 0x12345678, e;
    unsigned vs;

    reset();
    expect_rights0 = 0x0200002000000000ull;
    e = ps5_ki_kern_setsockopt(TD, 5, 0xffff, 0x1001, &v, 1, sizeof(v));
    CHECK(e == 0 && n_setopt == 1 && last_set.so == soA && last_set.dir == 1 && last_set.level == 0xffff && last_set.name == 0x1001);
    CHECK(last_set.val == (unsigned long long)(void *)&v && last_set.valsize == 4 && last_set.td == 0 && last_set.td3 == TD);
    CHECK(memcmp(last_set.bytes, &v, 4) == 0 && files_balanced() && n_fdrop == 1);
    e = ps5_ki_kern_setsockopt(TD, 5, 6, 1, &v, 0, 4);          /* user segment: the engine copies, the record carries the thread (dis 0x558b5d) */
    CHECK(e == 0 && last_set.td == (unsigned long long)TD && last_set.td3 == TD);
    e = ps5_ki_kern_setsockopt(TD, 5, 1, 1, NULL, 1, 0);        /* no value, no size: allowed */
    CHECK(e == 0 && last_set.val == 0 && last_set.valsize == 0);
    n_setopt = 0; n_getsock = 0;
    e = ps5_ki_kern_setsockopt(TD, 5, 1, 1, NULL, 1, 4);        /* value missing: EFAULT before any lookup */
    CHECK(e == 14 && n_setopt == 0 && n_getsock == 0);
    e = ps5_ki_kern_setsockopt(TD, 5, 1, 1, &v, 1, 0x80000000u);
    CHECK(e == 22 && n_setopt == 0 && n_getsock == 0);
    e = ps5_ki_kern_setsockopt(TD, 5, 1, 1, &v, 2, 4);          /* UIO_NOCOPY: refused */
    CHECK(e == PS5_FDNET_ENOSYS && n_setopt == 0 && n_getsock == 0);
    e = ps5_ki_kern_setsockopt(TD, 77, 1, 1, &v, 1, 4);
    CHECK(e == 9 && n_setopt == 0 && files_balanced());
    sosetopt_ret = 42;
    CHECK(ps5_ki_kern_setsockopt(TD, 5, 1, 1, &v, 1, 4) == 42 && files_balanced());

    reset();
    expect_rights0 = 0x0200000400000000ull;
    vs = 16;
    e = ps5_ki_kern_getsockopt(TD, 5, 0xffff, 0x1008, get_out, 1, &vs);
    CHECK(e == 0 && last_get.so == soA && last_get.dir == 0 && last_get.level == 0xffff && last_get.name == 0x1008 && last_get.td == 0);
    CHECK(last_get.valsize == 16 && vs == 4 && files_balanced());
    {
        unsigned char buf[16] = { 0 };

        vs = 16;
        e = ps5_ki_kern_getsockopt(TD, 5, 0xffff, 4, buf, 1, &vs);
        CHECK(e == 0 && vs == 4 && memcmp(buf, get_out, 4) == 0 && last_get.val == (unsigned long long)(void *)buf);
        vs = 2;
        e = ps5_ki_kern_getsockopt(TD, 5, 0xffff, 4, buf, 0, &vs);   /* user segment */
        CHECK(e == 0 && last_get.td == (unsigned long long)TD && last_get.valsize == 2);
        e = ps5_ki_kern_getsockopt(TD, 5, 0xffff, 4, buf, 1, NULL);  /* no length pointer: nothing to read or write */
        CHECK(e == 0 && last_get.valsize == 0);
        vs = 0x80000000u;
        n_getopt = 0;
        e = ps5_ki_kern_getsockopt(TD, 5, 0xffff, 4, buf, 1, &vs);
        CHECK(e == 22 && n_getopt == 0 && vs == 0x80000000u);
        e = ps5_ki_kern_getsockopt(TD, 5, 0xffff, 4, buf, 2, &vs);
        CHECK(e == PS5_FDNET_ENOSYS && n_getopt == 0);
        vs = 8;
        e = ps5_ki_kern_getsockopt(TD, 5, 0xffff, 4, NULL, 1, &vs);  /* no buffer: length 0 goes to the engine (dis 0x558c34-0x558c9b) */
        CHECK(e == 0 && last_get.val == 0 && last_get.valsize == 0);
        sogetopt_ret = 42;
        vs = 8;
        e = ps5_ki_kern_getsockopt(TD, 5, 0xffff, 4, buf, 1, &vs);
        CHECK(e == 42 && vs == 8 && files_balanced());
        e = ps5_ki_kern_getsockopt(TD, 77, 0xffff, 4, buf, 1, &vs);
        CHECK(e == 9 && vs == 8 && files_balanced());
    }
    CHECK(viol == 0);
}

static void sendcase_reset(void)
{
    reset();
    model_sndbuf(soA, 65536, 0, 2048, 0);
    expect_rights0 = 0x0200000000000002ull;
}

static void test_sendit(void)
{
    static char data[64];
    struct iov iv[3];
    struct msg m;
    void *ctl = (void *)0x1000;
    int e;

    iv[0].base = (unsigned long long)(void *)data; iv[0].len = 5;
    iv[1].base = (unsigned long long)(void *)data; iv[1].len = 11;
    iv[2].base = 0; iv[2].len = 0;
    memset(&m, 0, sizeof(m));
    m.iov = (unsigned long long)(void *)iv; m.iovlen = 1;

    sendcase_reset();
    TD_RET = 99;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0x80 | 0x20000, NULL, 1);
    CHECK(e == 0 && n_sosend == 1 && last_send.so == soA && last_send.to == NULL && last_send.control == NULL && last_send.flags == (0x80 | 0x20000));
    CHECK(last_send.iov == m.iov && last_send.iovcnt == 1 && last_send.resid0 == 5 && last_send.offset == 0 && last_send.segflg == 1 && last_send.rw == 1 && last_send.uio_td == (unsigned long long)TD);
    CHECK(TD_RET == 5 && (soA[0x12] & 0x80) == 0 && files_balanced() && n_fdrop == 1 && n_freem == 0);
    CHECK(last_how_mbuf == (0x1 | 0x400) && last_align == 0);      /* M_NOWAIT | M_USE_RESERVE: never an unbounded sleep for memory */
    sendcase_reset();                                              /* three iovecs, summed */
    m.iovlen = 3;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
    CHECK(e == 0 && last_send.resid0 == 16 && last_send.iovcnt == 3 && TD_RET == 16);
    sendcase_reset();                                              /* a stream takes what the send buffer holds; an atomic protocol all of it */
    model_sndbuf(soA, 32, 20, 4, 0);
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
    CHECK(e == 0 && last_len == 12 && TD_RET == 12);
    sendcase_reset();
    model_sndbuf(soA, 32, 20, 4, 1);
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
    CHECK(e == 0 && last_len == 16 && TD_RET == 16 && last_align != 0);
    sendcase_reset();                                              /* explicit zero iovlen / negative iovlen: nothing summed, no overrun */
    m.iovlen = 0;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
    CHECK(e == 0 && last_send.resid0 == 0 && last_send.iovcnt == 0);
    m.iovlen = -1;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
    CHECK(e == 0 && last_send.resid0 == 0);
    m.iovlen = 1;

    sendcase_reset();                                              /* a destination name, a control mbuf (consumed by sosend, not freed by the adapter) */
    m.name = 0x2000;
    expect_rights0 = 0x0200000080000002ull;
    control_live = 1;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, ctl, 1);
    CHECK(e == 0 && last_send.to == (void *)0x2000 && last_send.control == ctl && control_live == 2 && n_freem == 0);
    m.name = 0;

    sendcase_reset();                                              /* user segment passes through */
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 0);
    CHECK(e == 0 && last_send.segflg == 0);

    /* no mbufs: pause and try again; a non-blocking send gives up after one pause, a blocking one after its bound; the control mbuf is freed once */
    sendcase_reset();
    uiotombuf_fail = 3;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
    CHECK(e == 0 && TD_RET == 5 && n_uiotombuf == 4 && n_pause == 3 && n_sosend == 1);
    sendcase_reset();
    uiotombuf_fail = 100; control_live = 1; TD_RET = 77;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0x80, ctl, 1);
    CHECK(e == 35 && TD_RET == 77 && n_pause == 1 && n_sosend == 0 && n_freem == 1 && files_balanced());
    sendcase_reset();
    uiotombuf_fail = 1000000;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
    CHECK(e == 35 && n_pause > 1000 && n_sosend == 0 && files_balanced());

    /* errors: nothing was queued */
    sendcase_reset();
    sosend_err = 54; TD_RET = 77;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
    CHECK(e == 54 && TD_RET == 77 && (soA[0x12] & 0x80) == 0 && files_balanced() && n_sig == 0);

    /* EPIPE and SIGPIPE */
    {
        struct ps5_fdnet_stats st0, st1;

        sendcase_reset();
        sosend_err = 32;
        ps5_ad_fdnet_stats(&st0);
        e = ps5_ki_kern_sendit(TD, 5, &m, 0x80, NULL, 1);
        ps5_ad_fdnet_stats(&st1);
        CHECK(e == 32 && n_sig == 1 && st1.sigpipe == st0.sigpipe + 1 && held_n == 0 && lock_calls == 1 && unlock_calls == 1);
        sendcase_reset();
        sosend_err = 32;
        e = ps5_ki_kern_sendit(TD, 5, &m, 0x80 | 0x20000, NULL, 1);       /* MSG_NOSIGNAL */
        CHECK(e == 32 && n_sig == 0 && lock_calls == 0);
        sendcase_reset();
        sosend_err = 32; *(unsigned *)(soA + 8) = 0x800;                 /* SO_NOSIGPIPE */
        e = ps5_ki_kern_sendit(TD, 5, &m, 0x80, NULL, 1);
        CHECK(e == 32 && n_sig == 0 && lock_calls == 0);
        sendcase_reset();
        sosend_err = 32; *(unsigned *)(soA + 8) = 0x4;                   /* other so_options bits do not suppress it */
        e = ps5_ki_kern_sendit(TD, 5, &m, 0, NULL, 1);
        CHECK(e == 32 && n_sig == 1);
    }

    /* early exits free the control mbuf exactly once and call no sosend */
    sendcase_reset();
    control_live = 1;
    e = ps5_ki_kern_sendit(TD, 77, &m, 0, ctl, 1);
    CHECK(e == 9 && n_sosend == 0 && n_freem == 1 && control_live == 2 && files_balanced());
    e = ps5_ki_kern_sendit(TD, 77, &m, 0, NULL, 1);                  /* no control: nothing to free */
    CHECK(e == 9 && n_freem == 1);
    sendcase_reset();
    control_live = 1;
    iv[0].len = 0x7fffffffffffffffull; iv[1].len = 0x7fffffffffffffffull; m.iovlen = 2;       /* the running sum goes negative (dis 0x557e87) */
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, ctl, 1);
    CHECK(e == 22 && n_sosend == 0 && n_freem == 1 && control_live == 2 && files_balanced() && n_fdrop == 1);
    iv[0].len = 5; iv[1].len = 11; m.iovlen = 1;
    sendcase_reset();
    control_live = 1;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0x40000000 | 0x80, ctl, 1);   /* the Sony-only message flag has its own mask: refused */
    CHECK(e == PS5_FDNET_ENOSYS && n_sosend == 0 && n_getsock == 0 && n_freem == 1 && control_live == 2);
    sendcase_reset();
    control_live = 1;
    e = ps5_ki_kern_sendit(TD, 5, &m, 0, ctl, 2);
    CHECK(e == 22 && n_sosend == 0 && n_getsock == 0 && n_freem == 1 && control_live == 2);
    CHECK(viol == 0);
}
static void test_sosend_direct(void)
{
    struct { unsigned long long iov, iovcnt, offset, resid;
             unsigned segflg, rw; unsigned long long td; } uio = {0};
    struct iov iov[2] = { {0x1000, 5}, {0x2000, 11} };
    int e;

    sendcase_reset();
    uio.iov = (unsigned long long)(void *)iov;
    uio.iovcnt = 2;
    uio.resid = 16;
    uio.segflg = 1;
    uio.rw = 1;
    uio.td = (unsigned long long)(void *)TD;
    e = ps5_ki_sosend(soA, NULL, &uio, NULL, NULL, 0x80 | 0x20000, TD);
    CHECK(e == 0 && uio.resid == 0 && n_sosend == 1 && n_getsock == 0 && n_fdrop == 0 && last_send.iovcnt == 2 && (soA[0x12] & 0x80) == 0 &&
          last_how_mbuf == 0x1);                                          /* M_NOWAIT, no reserve: a guest socket */
    sendcase_reset();                                                     /* no memory: told at once, nothing consumed, no pause */
    uio.resid = 16;
    uiotombuf_fail = 1;
    e = ps5_ki_sosend(soA, NULL, &uio, NULL, NULL, 0x80, TD);
    CHECK(e == LKL_SOSEND_NOMBUF && uio.resid == 16 && n_sosend == 0 && n_pause == 0);
    sendcase_reset();                                                     /* a refused send leaves the whole request */
    uio.resid = 16;
    sosend_err = 54;
    e = ps5_ki_sosend(soA, NULL, &uio, NULL, NULL, 0x80, TD);
    CHECK(e == 54 && uio.resid == 16);
}


static void test_recvit(void)
{
    struct ps5_fdnet_stats a, b;
    void *c = NULL;

    reset();
    ps5_ad_fdnet_stats(&a);
    CHECK(ps5_ki_kern_recvit(TD, 5, NULL, 1, &c) == PS5_FDNET_ENOSYS);
    ps5_ad_fdnet_stats(&b);
    CHECK(b.refused == a.refused + 1 && n_getsock == 0 && n_sosend == 0 && n_fget == 0);
}

/* =========================================================================================================================================================
 * Socket upcalls (docs/ps5_ad/upcall.md).  The model of the kernel side:
 *   ps5_cfi_thunk(PS5_ROUTE_UPCALL)   the routed thunk the stage installed (route_thunk; 0 = not installed).  The real thunk is text + 0x2b7b18 = table + 0x95 * 8.
 *   kernel_wake()                     0x9244c0(so, sb) as the sockbuf's callers enter it: sockbuf mutex held; fn = [sb+0x108]; non-NULL -> the CFI range check
 *                                     ((fn - table) ror 3 <= 0xa4, else ud2: a VIOLATION here) -> the thunk's landing = ps5_upcall_dispatch(so, [sb+0x110], 1); return 1 -> the wake
 *                                     path clears the RECEIVE upcall (selector constant 1) with the lock of the buffer that fired; mutex released.
 * ========================================================================================================================================================= */
#define ROUTED_THUNK ((unsigned long long)(void *)THUNK(0x95))
static unsigned long long route_thunk;
unsigned long long ps5_cfi_thunk(unsigned id) { VIOL_IF(id != PS5_ROUTE_UPCALL); return route_thunk; }

static unsigned long long rd64(const unsigned char *so, unsigned off) { return *(const unsigned long long *)(so + off); }
static void wr64(unsigned char *so, unsigned off, unsigned long long v) { *(unsigned long long *)(so + off) = v; }

static void *wake_lock;                          /* the sockbuf mutex word the model kernel holds while it calls the upcall */
static struct { int calls; void *so, *arg; int wait, locked; } hcall[2];     /* the core's handler stand-ins */
static int h_ret[2];
static int h_note(int i, void *so, void *arg, int w)
{
    hcall[i].calls++; hcall[i].so = so; hcall[i].arg = arg; hcall[i].wait = w;
    hcall[i].locked = wake_lock != NULL && is_held(wake_lock) && held_n == 1;
    return h_ret[i];
}
static int h0(void *so, void *arg, int w) { return h_note(0, so, arg, w); }
static int h1(void *so, void *arg, int w) { return h_note(1, so, arg, w); }
static int hcalls(void) { return hcall[0].calls + hcall[1].calls; }

static int kernel_wake(unsigned char *so, int which)
{
    const unsigned sb = which == 1 ? 0x88 : 0x1d0;
    unsigned long long fn;
    int ret = 0;

    wake_lock = so + sb + 0x68;
    m_lock(wake_lock, 0, NULL, 0);
    fn = rd64(so, sb + 0x108);
    if (fn != 0) {
        const unsigned long long d = fn - (unsigned long long)(void *)thunks;
        const unsigned long long r = (d >> 3) | (d << 61);

        VIOL_IF(r > 0xa4);                                         /* dis 0x924528-0x924540: a violation is `ud2` */
        if (r <= 0xa4) {
            ret = ps5_upcall_dispatch(so, (void *)rd64(so, sb + 0x110), 1);
            if (ret == 1) {                                        /* dis 0x924558-0x924565: clear(so, 1) whichever buffer fired */
                wr64(so, 0x88 + 0x108, 0);
                wr64(so, 0x88 + 0x110, 0);
                so[0x88 + 0xf0] &= 0xdf;
            }
        }
    }
    m_unlock(wake_lock, 0, NULL, 0);
    wake_lock = NULL;
    lock_calls--;                                                  /* the model kernel's own lock/unlock are not counted: the checks count the adapter's */
    unlock_calls--;
    return ret;
}

/* a dispatch the adapter must refuse: 0 returned, no handler called, exactly one stale count */
static int stale_dispatch(void *so, const void *rec)
{
    struct ps5_fdnet_stats a, b;
    const int before = hcalls();
    int r;

    ps5_ad_fdnet_stats(&a);
    r = ps5_upcall_dispatch(so, (void *)rec, 1);
    ps5_ad_fdnet_stats(&b);
    return r == 0 && b.upcall_stale == a.upcall_stale + 1 && b.upcall_calls == a.upcall_calls && hcalls() == before;
}

static unsigned live_now(void)
{
    struct ps5_fdnet_stats s;

    ps5_ad_fdnet_stats(&s);
    return s.upcall_live;
}


static void hook_release_rcv(void) { ps5_ki_soupcall_clear(soA, 1); }

#define NMANY (PS5_FDNET_UPCALL_RECORDS / 2 + 1)
static unsigned char many[NMANY][0x400] __attribute__((aligned(16)));

static void test_upcalls_basic(void)
{
    void *const c1 = (void *)0xabc0, *const c2 = (void *)0xdef0;
    struct ps5_fdnet_stats a, b;
    unsigned long long rcvrec, sndrec;

    route_thunk = ROUTED_THUNK;
    reset();
    memset(hcall, 0, sizeof(hcall));
    memset(h_ret, 0, sizeof(h_ret));
    CHECK(live_now() == 0);

    /* arm the receive buffer: the thunk as callback, a record (not the caller's argument) as argument, the flag last; the wake reaches the handler with the caller's argument and waitflag 1 */
    ps5_ki_soupcall_set(soA, 1, h0, c1);
    rcvrec = rd64(soA, 0x198);
    CHECK(rd64(soA, 0x190) == ROUTED_THUNK && rcvrec != 0 && rcvrec != (unsigned long long)c1 && (soA[0x178] & 0x20) != 0);
    CHECK(rd64(soA, 0x2d8) == 0 && rd64(soA, 0x2e0) == 0 && (soA[0x2c0] & 0x20) == 0);     /* the send buffer is untouched */
    CHECK(held_n == 0 && lock_calls == 1 && unlock_calls == 1 && first_lock == soA + 0xf0 && live_at_unlock == 1 && live_now() == 1);
    CHECK(kernel_wake(soA, 1) == 0);
    CHECK(hcall[0].calls == 1 && hcall[0].so == soA && hcall[0].arg == c1 && hcall[0].wait == 1 && hcall[0].locked && hcall[1].calls == 0);
    CHECK(held_n == 0);

    /* the send buffer: its own record */
    ps5_ki_soupcall_set(soA, 2, h1, c2);
    sndrec = rd64(soA, 0x2e0);
    CHECK(rd64(soA, 0x2d8) == ROUTED_THUNK && sndrec != 0 && sndrec != rcvrec && sndrec != (unsigned long long)c2 && (soA[0x2c0] & 0x20) != 0);
    CHECK(held_n == 0 && lock_calls == 2 && unlock_calls == 2 && first_lock == soA + 0x238 && live_now() == 2);
    CHECK(kernel_wake(soA, 2) == 0);
    CHECK(hcall[1].calls == 1 && hcall[1].so == soA && hcall[1].arg == c2 && hcall[1].wait == 1 && hcall[1].locked && hcall[0].calls == 1);

    /* clear: the buffer's fields and flag are gone, its record is released UNDER the lock (the count is already down when the lock is released), the other buffer keeps working */
    ps5_ki_soupcall_clear(soA, 1);
    CHECK(rd64(soA, 0x190) == 0 && rd64(soA, 0x198) == 0 && (soA[0x178] & 0x20) == 0 && (soA[0x2c0] & 0x20) != 0 && n_clear == 1 && live_at_unlock == 1 && live_now() == 1);
    CHECK(kernel_wake(soA, 1) == 0 && hcall[0].calls == 1);                          /* nothing armed: the wake path has no callback */
    CHECK(stale_dispatch(soA, (void *)rcvrec));                                      /* the released record is never called, not even by a stale pointer */
    CHECK(kernel_wake(soA, 2) == 0 && hcall[1].calls == 2);
    ps5_ki_soupcall_clear(soA, 2);
    CHECK(rd64(soA, 0x2d8) == 0 && (soA[0x2c0] & 0x20) == 0 && n_clear == 2 && held_n == 0 && lock_calls == 4 && unlock_calls == 4 && live_at_unlock == 0 && live_now() == 0);
    CHECK(stale_dispatch(soA, (void *)sndrec));

    /* a second clear releases nothing and breaks nothing */
    ps5_ad_fdnet_stats(&a);
    ps5_ki_soupcall_clear(soA, 1);
    ps5_ki_soupcall_clear(soA, 2);
    ps5_ad_fdnet_stats(&b);
    CHECK(b.refused == a.refused && b.upcall_live == 0 && n_clear == 4 && held_n == 0 && rd64(soA, 0x190) == 0 && rd64(soA, 0x2d8) == 0);

    /* the lock words are exactly so+0xf0 (receive) and so+0x238 (send), taken once and released once around the writes */
    reset();
    ps5_ki_soupcall_set(soC, 1, h0, c1);
    CHECK(first_lock == soC + 0xf0 && first_unlock == soC + 0xf0);
    ps5_ki_soupcall_set(soC, 2, h0, c1);
    CHECK(first_lock == soC + 0x238 && first_unlock == soC + 0x238);
    ps5_ki_soupcall_clear(soC, 1);
    CHECK(first_lock == soC + 0xf0 && first_unlock == soC + 0xf0);
    ps5_ki_soupcall_clear(soC, 2);
    CHECK(first_lock == soC + 0x238 && first_unlock == soC + 0x238);
    soB[0x178] = 0x04;                                            /* other flag bits survive */
    ps5_ki_soupcall_set(soB, 1, h0, c1);
    CHECK(soB[0x178] == 0x24);
    ps5_ki_soupcall_clear(soB, 1);
    CHECK(soB[0x178] == 0x04 && live_now() == 0);

    /* re-arming a sockbuf replaces its record: one record, the new handler, the old record is dead */
    reset();
    memset(hcall, 0, sizeof(hcall));
    ps5_ki_soupcall_set(soA, 1, h0, c1);
    rcvrec = rd64(soA, 0x198);
    ps5_ki_soupcall_set(soA, 1, h1, c2);
    sndrec = rd64(soA, 0x198);
    CHECK(sndrec != 0 && sndrec != rcvrec && live_now() == 1 && live_at_unlock == 1);
    CHECK(kernel_wake(soA, 1) == 0 && hcall[1].calls == 1 && hcall[1].arg == c2 && hcall[0].calls == 0);
    CHECK(stale_dispatch(soA, (void *)rcvrec));
    ps5_ki_soupcall_clear(soA, 1);
    CHECK(live_now() == 0);

    /* the listener form: the receive buffer; NULL clears it */
    reset();
    memset(hcall, 0, sizeof(hcall));
    ps5_ki_solisten_upcall_set(soA, h0, c1);
    CHECK(rd64(soA, 0x190) == ROUTED_THUNK && rd64(soA, 0x198) != 0 && rd64(soA, 0x198) != (unsigned long long)c1 && (soA[0x178] & 0x20) != 0 && rd64(soA, 0x2d8) == 0 && live_now() == 1);
    CHECK(kernel_wake(soA, 1) == 0 && hcall[0].calls == 1 && hcall[0].arg == c1 && hcall[0].wait == 1);
    ps5_ki_solisten_upcall_set(soA, NULL, NULL);
    CHECK(rd64(soA, 0x190) == 0 && (soA[0x178] & 0x20) == 0 && n_clear == 1 && held_n == 0 && live_now() == 0);
    route_thunk = 0;
    ps5_ki_solisten_upcall_set(soA, h0, c1);                      /* no route: refused too */
    CHECK(rd64(soA, 0x190) == 0 && (soA[0x178] & 0x20) == 0 && live_now() == 0);
    route_thunk = ROUTED_THUNK;
    CHECK(viol == 0);
}

static void test_upcalls_refusals(void)
{
    void *const c1 = (void *)0xabc0;
    struct ps5_fdnet_stats a, b;
    unsigned long long outside[4];
    unsigned i;

    route_thunk = ROUTED_THUNK;
    reset();
    ps5_ad_fdnet_stats(&a);
    ring_lines = 0;
    ps5_ki_soupcall_set(soA, 1, NULL, c1);
    ps5_ki_soupcall_set(soA, 3, h0, c1);                           /* invalid selector */
    ps5_ki_soupcall_set(soA, 0, h0, c1);
    ps5_ki_soupcall_set(NULL, 1, h0, c1);
    ps5_ki_soupcall_clear(soA, 0);
    ps5_ki_soupcall_clear(soA, 3);
    ps5_ki_soupcall_clear(NULL, 1);
    ps5_ad_fdnet_stats(&b);
    CHECK(b.upcall_refused == a.upcall_refused + 7 && b.refused == a.refused + 7 && ring_lines == 7);
    CHECK(lock_calls == 0 && n_clear == 0 && rd64(soA, 0x190) == 0 && rd64(soA, 0x2d8) == 0 && soA[0x178] == 0 && soA[0x2c0] == 0 && live_now() == 0);

    /* the route is not installed: nothing stored, no lock, no record, one ring line each */
    route_thunk = 0;
    ps5_ad_fdnet_stats(&a);
    ring_lines = 0;
    ps5_ki_soupcall_set(soA, 1, h0, c1);
    ps5_ki_soupcall_set(soA, 2, h0, c1);
    ps5_ki_solisten_upcall_set(soA, h0, c1);
    ps5_ad_fdnet_stats(&b);
    CHECK(b.upcall_refused == a.upcall_refused + 3 && b.refused == a.refused + 3 && ring_lines == 3);
    CHECK(lock_calls == 0 && n_clear == 0 && rd64(soA, 0x190) == 0 && rd64(soA, 0x198) == 0 && rd64(soA, 0x2d8) == 0 && soA[0x178] == 0 && soA[0x2c0] == 0 && live_now() == 0);

    /* a routed thunk that is not in the CFI table (a wrong route spec) is refused as well: one past the table, unaligned, before it, anything else */
    outside[0] = (unsigned long long)(void *)(thunks + 0xa5 * 8);
    outside[1] = (unsigned long long)(void *)(thunks + 0x95 * 8 + 4);
    outside[2] = (unsigned long long)(void *)(thunks - 8);
    outside[3] = 0x1234;
    ps5_ad_fdnet_stats(&a);
    ring_lines = 0;
    for (i = 0; i < 4; i++) {
        route_thunk = outside[i];
        ps5_ki_soupcall_set(soA, 1, h0, c1);
    }
    ps5_ad_fdnet_stats(&b);
    CHECK(b.upcall_refused == a.upcall_refused + 4 && b.refused == a.refused + 4 && ring_lines == 4);
    CHECK(lock_calls == 0 && rd64(soA, 0x190) == 0 && soA[0x178] == 0 && live_now() == 0);

    /* clearing needs no route: an arming made while the route was there is still cleaned up after it is gone */
    route_thunk = ROUTED_THUNK;
    ps5_ki_soupcall_set(soA, 1, h0, c1);
    CHECK(live_now() == 1);
    route_thunk = 0;
    ps5_ki_soupcall_clear(soA, 1);
    CHECK(rd64(soA, 0x190) == 0 && (soA[0x178] & 0x20) == 0 && live_now() == 0 && n_clear == 1);
    route_thunk = ROUTED_THUNK;
    CHECK(viol == 0);
}

/* every record armed, then the stale-record cases: exhaustion stores nothing, a freed record is reused by another socket, forged and out-of-table pointers are never called */
static void test_upcalls_table(void)
{
    void *const cx = (void *)0x5500, *const cy = (void *)0x6600, *const cz = (void *)0x7700;
    unsigned long long rec[NMANY][2], lo = ~0ull, hi = 0, rx, base, end;
    struct ps5_fdnet_stats a, b;
    unsigned char *X, *Y, *ob = NULL, *oe = NULL;
    unsigned i, nlock;

    route_thunk = ROUTED_THUNK;
    reset();
    memset(hcall, 0, sizeof(hcall));
    memset(h_ret, 0, sizeof(h_ret));
    memset(many, 0, sizeof(many));
    for (i = 0; i < PS5_FDNET_UPCALL_RECORDS / 2; i++) {
        ps5_ki_soupcall_set(many[i], 1, h0, (void *)(unsigned long)(i + 1));
        ps5_ki_soupcall_set(many[i], 2, h1, (void *)(unsigned long)(i + 1));
        rec[i][0] = rd64(many[i], 0x198);
        rec[i][1] = rd64(many[i], 0x2e0);
        CHECK(rec[i][0] != 0 && rec[i][1] != 0 && rd64(many[i], 0x190) == ROUTED_THUNK && rd64(many[i], 0x2d8) == ROUTED_THUNK);
    }
    CHECK(live_now() == PS5_FDNET_UPCALL_RECORDS);
    for (i = 0; i < PS5_FDNET_UPCALL_RECORDS / 2; i++) {
        unsigned k;

        for (k = 0; k < 2; k++) {
            if (rec[i][k] < lo) lo = rec[i][k];
            if (rec[i][k] > hi) hi = rec[i][k];
        }
    }
    base = lo;
    end = lo + (unsigned long long)PS5_FDNET_UPCALL_RECORDS * 32;
    CHECK(hi == end - 32);                                          /* one contiguous static table of 32-byte records, every one of them used */
    {
        static unsigned char seen[PS5_FDNET_UPCALL_RECORDS];

        memset(seen, 0, sizeof(seen));
        for (i = 0; i < PS5_FDNET_UPCALL_RECORDS / 2; i++) {
            unsigned k;

            for (k = 0; k < 2; k++) {
                const unsigned long long idx = (rec[i][k] - base) / 32;

                CHECK(((rec[i][k] - base) & 31) == 0 && idx < PS5_FDNET_UPCALL_RECORDS && !seen[idx]);          /* every armed buffer has a record of its own */
                if (idx < PS5_FDNET_UPCALL_RECORDS)
                    seen[idx] = 1;
                if (rec[i][k] == base)
                    ob = many[i];
                if (rec[i][k] == end - 32)
                    oe = many[i];
            }
        }
    }
    CHECK(kernel_wake(many[7], 1) == 0 && hcall[0].calls == 1 && hcall[0].so == many[7] && hcall[0].arg == (void *)8ul);
    CHECK(kernel_wake(many[7], 2) == 0 && hcall[1].calls == 1 && hcall[1].so == many[7] && hcall[1].arg == (void *)8ul);

    /* full: the next arm is refused and stores nothing (the lock is taken and released once, no ring line before the unlock); so is a re-arm of an armed buffer, whose old arming stays intact */
    ps5_ad_fdnet_stats(&a);
    ring_lines = 0;
    nlock = (unsigned)lock_calls;
    ps5_ki_soupcall_set(many[PS5_FDNET_UPCALL_RECORDS / 2], 1, h0, cx);
    CHECK(rd64(many[PS5_FDNET_UPCALL_RECORDS / 2], 0x190) == 0 && rd64(many[PS5_FDNET_UPCALL_RECORDS / 2], 0x198) == 0 && many[PS5_FDNET_UPCALL_RECORDS / 2][0x178] == 0);
    CHECK((unsigned)lock_calls == nlock + 1 && lock_calls == unlock_calls && held_n == 0 && ring_lines == 1 && live_now() == PS5_FDNET_UPCALL_RECORDS);
    ps5_ki_soupcall_set(many[3], 1, h1, cx);
    ps5_ad_fdnet_stats(&b);
    CHECK(b.upcall_full == a.upcall_full + 2 && b.refused == a.refused + 2 && b.upcall_refused == a.upcall_refused + 2 && ring_lines == 2);
    CHECK(rd64(many[3], 0x198) == rec[3][0]);
    CHECK(kernel_wake(many[3], 1) == 0 && hcall[0].calls == 2 && hcall[0].so == many[3] && hcall[0].arg == (void *)4ul);

    /* pointers the kernel could never have been given: not called, and the table is never read past its ends or between records */
    for (i = 0; i < 6; i++) {
        const unsigned long long bad[6] = { 0, 0x5500, base - 32, base + 16, end, end + 32 };

        CHECK(stale_dispatch(many[3], (void *)(unsigned long)bad[i]));
    }
    CHECK(stale_dispatch(many[3], (void *)(unsigned long)(base + 1)));
    CHECK(ob != NULL && oe != NULL);
    CHECK(stale_dispatch(ob, (void *)(unsigned long)(base + 1)));             /* inside the first record, the socket that owns it: not on a record boundary */
    CHECK(stale_dispatch(ob, (void *)(unsigned long)(base + 16)));
    CHECK(stale_dispatch(ob, (void *)(unsigned long)(base - 32)));
    CHECK(stale_dispatch(oe, (void *)(unsigned long)end));                    /* one past the last record, the socket that owns the last one */
    CHECK(stale_dispatch(oe, (void *)(unsigned long)(end - 31)));
    CHECK(stale_dispatch(NULL, (void *)(unsigned long)rec[3][0]));
    CHECK(stale_dispatch(many[3], (void *)(unsigned long)rec[4][0]));         /* another socket's record */
    CHECK(stale_dispatch(many[4], (void *)(unsigned long)rec[3][0]));

    /* a freed record is taken by another socket (the only free one); the old holder's pointer, a forged slot, and a clear of that forged slot never reach the new owner */
    X = many[5];
    Y = many[PS5_FDNET_UPCALL_RECORDS / 2];
    rx = rec[5][0];
    memset(hcall, 0, sizeof(hcall));
    ps5_ki_soupcall_clear(X, 1);
    CHECK(rd64(X, 0x198) == 0 && live_now() == PS5_FDNET_UPCALL_RECORDS - 1);
    ps5_ki_soupcall_set(Y, 1, h0, cy);
    CHECK(rd64(Y, 0x198) == rx && live_now() == PS5_FDNET_UPCALL_RECORDS);          /* the same record, a new life */
    CHECK(stale_dispatch(X, (void *)(unsigned long)rx));
    wr64(X, 0x190, ROUTED_THUNK);                                   /* what a stale slot would look like */
    wr64(X, 0x198, rx);
    X[0x178] |= 0x20;
    CHECK(kernel_wake(X, 1) == 0 && hcalls() == 0);
    ps5_ki_soupcall_clear(X, 1);                                    /* clears X's slot; Y's record is not X's to release */
    CHECK(rd64(X, 0x198) == 0 && live_now() == PS5_FDNET_UPCALL_RECORDS);
    CHECK(kernel_wake(Y, 1) == 0 && hcall[0].calls == 1 && hcall[0].so == Y && hcall[0].arg == cy);
    ps5_ki_soupcall_clear(Y, 1);
    CHECK(live_now() == PS5_FDNET_UPCALL_RECORDS - 1);
    CHECK(stale_dispatch(Y, (void *)(unsigned long)rx));            /* released: free again */
    ps5_ki_soupcall_set(Y, 1, h1, cz);                              /* the same socket again: the same record, the new handler and argument */
    CHECK(rd64(Y, 0x198) == rx);
    CHECK(kernel_wake(Y, 1) == 0 && hcall[1].calls == 1 && hcall[1].arg == cz && hcall[0].calls == 1);
    ps5_ki_soupcall_clear(Y, 1);
    ps5_ki_soupcall_clear(Y, 1);                                    /* twice */
    CHECK(live_now() == PS5_FDNET_UPCALL_RECORDS - 1);
    /* leave nothing armed */
    for (i = 0; i < PS5_FDNET_UPCALL_RECORDS / 2; i++) {
        ps5_ki_soupcall_clear(many[i], 1);
        ps5_ki_soupcall_clear(many[i], 2);
    }
    CHECK(live_now() == 0 && held_n == 0);
    CHECK(viol == 0);
}

static void test_upcalls_race_and_su(void)
{
    void *const c1 = (void *)0xabc0, *const c2 = (void *)0xdef0;
    unsigned long long r;

    route_thunk = ROUTED_THUNK;
    reset();
    memset(hcall, 0, sizeof(hcall));
    memset(h_ret, 0, sizeof(h_ret));

    /* another CPU clears the record after the dispatcher read fn and arg but before it re-checked the generation: the handler is not called */
    ps5_ki_soupcall_set(soA, 1, h0, c1);
    r = rd64(soA, 0x198);
    ps5_upcall_test_hook = hook_release_rcv;
    CHECK(stale_dispatch(soA, (void *)(unsigned long)r));
    ps5_upcall_test_hook = NULL;
    CHECK(live_now() == 0 && rd64(soA, 0x190) == 0);                 /* the hook's clear did its work */

    /* SU_ISCONNECTED from the receive handler: the wake path clears the receive upcall itself, the record goes with it, a later clear is a no-op and the buffer can be armed again */
    h_ret[0] = 1;
    ps5_ki_soupcall_set(soA, 1, h0, c1);
    CHECK(live_now() == 1);
    CHECK(kernel_wake(soA, 1) == 1 && hcall[0].calls == 1);
    CHECK(rd64(soA, 0x190) == 0 && rd64(soA, 0x198) == 0 && (soA[0x178] & 0x20) == 0 && live_now() == 0);
    ps5_ki_soupcall_clear(soA, 1);
    CHECK(live_now() == 0 && held_n == 0);
    h_ret[0] = 0;
    ps5_ki_soupcall_set(soA, 1, h0, c1);
    CHECK(live_now() == 1 && kernel_wake(soA, 1) == 0 && hcall[0].calls == 2);
    ps5_ki_soupcall_clear(soA, 1);

    /* SU_ISCONNECTED from the SEND handler clears the RECEIVE upcall (constant selector 1, a Sony quirk): the receive record is released, the send arming stays */
    h_ret[1] = 1;
    ps5_ki_soupcall_set(soA, 1, h0, c1);
    ps5_ki_soupcall_set(soA, 2, h1, c2);
    CHECK(live_now() == 2);
    CHECK(kernel_wake(soA, 2) == 1 && hcall[1].calls == 1);
    CHECK(rd64(soA, 0x190) == 0 && live_now() == 1 && rd64(soA, 0x2d8) == ROUTED_THUNK);
    h_ret[1] = 0;
    ps5_ki_soupcall_clear(soA, 1);
    ps5_ki_soupcall_clear(soA, 2);
    CHECK(live_now() == 0 && held_n == 0);
    CHECK(viol == 0);
}

/* R29: the kernel destroys a socket by itself when its holder dies (soclose -> sofree never calls soupcall_clear: the sockbuf's callback / argument / flag vanish with the socket), the core's layer clears
 * its side later.  The adapter must release the orphaned record then (FINI refused for good with 18 armed records), and only the records of THAT socket and selector. */
static void test_upcalls_kernel_destroyed_socket(void)
{
    struct ps5_fdnet_stats a, b;

    route_thunk = ROUTED_THUNK;
    reset();
    memset(hcall, 0, sizeof(hcall));
    memset(h_ret, 0, sizeof(h_ret));
    CHECK(live_now() == 0);
    ps5_ki_soupcall_set(soA, 1, h0, (void *)0xabc0);
    ps5_ki_soupcall_set(soA, 2, h1, (void *)0xdef0);
    ps5_ki_soupcall_set(soB, 1, h0, (void *)0xabc0);
    CHECK(live_now() == 3);
    ps5_ad_fdnet_stats(&a);
    wr64(soA, 0x190, 0); wr64(soA, 0x198, 0); soA[0x178] &= (unsigned char)~0x20;                    /* the kernel freed soA: both buffers' upcall state is gone */
    wr64(soA, 0x2d8, 0); wr64(soA, 0x2e0, 0); soA[0x2c0] &= (unsigned char)~0x20;
    CHECK(live_now() == 3);
    ps5_ki_soupcall_clear(soA, 1);                                                                   /* the layer's late clear on the dead socket's address */
    CHECK(live_now() == 2);                                                                          /* soA's receive record released; soA's send record and soB's untouched */
    ps5_ki_soupcall_clear(soA, 2);
    CHECK(live_now() == 1 && rd64(soB, 0x190) == ROUTED_THUNK && rd64(soB, 0x198) != 0);
    ps5_ki_soupcall_clear(soA, 1);                                                                   /* a second clear: nothing left, nothing else released */
    CHECK(live_now() == 1);
    ps5_ki_soupcall_clear(soB, 1);
    CHECK(live_now() == 0 && rd64(soB, 0x190) == 0);
    ps5_ad_fdnet_stats(&b);
    CHECK(b.upcall_stale_released == a.upcall_stale_released + 2);
    ps5_ad_fdnet_dump_armed(8);                                                                      /* nothing armed: prints nothing, must not fault */
    route_thunk = 0;
}

static void test_upcalls(void)
{
    test_upcalls_basic();
    test_upcalls_refusals();
    test_upcalls_table();
    test_upcalls_race_and_su();
    test_upcalls_kernel_destroyed_socket();
    route_thunk = 0;
}

/* =========================================================================================================================================================
 * Block-path model (docs/ps5_p3/blk_readiness.md): the REAL core/dev/dev_blk_file.c (compiled into this test) runs over a scripted model of the Sony 10.60
 * file entries, with my adapters in the places where the core calls them (fget, kern_fsync).  The model enforces what the disassembly proved:
 *   fget 0x749750      out zeroed, mode 0, +1 reference                         finstall 0x748140   into the table of td->td_proc, +1 reference (never consumes)
 *   fdrop 0x749240     -1 reference, destructor at 0                              kern_close 0x7476a0 removes the table entry and drops its reference; fd <= 2 is gated
 *   kern_preadv/pwritev 0x513830 / 0x513e50: fget_read/fget_write (mode 1/2), seekable check (ESPIPE), negative offset (EINVAL), dofileread/dofilewrite 0x513a10 / 0x514030:
 *     uio_rw, uio_td and uio_offset are set BY THE KERNEL, the segment must be nonzero (vn_io_fault takes the plain vn_read/vn_write path only then, 0x6c8a21-0x6c8aa3),
 *     resid 0 returns at once, EINTR/ERESTART/EWOULDBLOCK with progress become 0, td_retval[0] = count (td+0x408), uiomove advances the iov array in place
 *   kern_fsync 0x9009c0 non-vnode EINVAL, balanced hold.
 * Every call must come from the thread whose process table it names (INVARIANTS on the stock tiers asserts td == curthread for finstall/fdalloc).
 * ========================================================================================================================================================= */
#define BP_NFD 16
#define BP_IMG 65536u
struct bp_file {
    struct fake_file f;                 /* f_data +0 ... f_type +0x20, f_flag +0x24, f_count +0x28 (the layout the core and the adapters see) */
    unsigned char img[BP_IMG];
    unsigned long long isize;
    int destroyed;
    int is_vnode, seekable;
};
struct bp_proc { char pad[0x48]; struct bp_file *tab[BP_NFD]; int limit; };      /* the table pointer lives at +0x48; the model keeps it inline */
static struct bp_proc bp_app, bp_kproc;
static unsigned char bp_td_app[0x600] __attribute__((aligned(16)));
static unsigned char bp_td_wrk[0x600] __attribute__((aligned(16)));
static void *bp_cur;                    /* the thread running now */
static struct bp_file bp_img_file, bp_other;
static int bp_gate_deny;                /* kern_close(fd <= 2) of the kproc: 1 = the Sony gate refuses (authid 0x480000000000000f/0x10) */
static int bp_close_calls, bp_pread_calls, bp_pwrite_calls, bp_fsync_calls, bp_finstall_calls, bp_dev_frees, bp_dev_allocs;
static int bp_chunk;                    /* max bytes moved by one kernel call, 0 = unlimited */
struct bp_step { int err; int progress; };       /* one scripted kernel call: transfer `progress` bytes (-1 = as much as possible), then fail with err */
static struct bp_step bp_script[8];
static int bp_nscript, bp_script_pos;
static int bp_fsync_errs[4], bp_nfsync_errs, bp_fsync_pos;
static int bp_last_segflg = -1;

static struct bp_proc *bp_proc_of(void *td) { return *(struct bp_proc **)((char *)td + 8); }
static struct bp_file *bp_lookup(void *td, int fd)
{
    struct bp_proc *p = bp_proc_of(td);

    if (fd < 0 || fd >= BP_NFD) return NULL;
    return p->tab[fd];
}
static int bp_fget(void *td, int fd, void **out, int mode)
{
    struct bp_file *f = bp_lookup(td, fd);

    VIOL_IF(td != bp_cur);
    VIOL_IF(out == NULL);
    VIOL_IF(mode != 0);
    *out = NULL;
    if (f == NULL) return 9;
    f->f.f_count++;
    *out = f;
    return 0;
}
static int bp_fdrop(void *fp, void *td)
{
    struct bp_file *f = fp;

    VIOL_IF(td != bp_cur);
    VIOL_IF(f->f.f_count <= 0);          /* a second drop of a released reference */
    if (f->f.f_count <= 0) return 22;
    if (--f->f.f_count == 0) f->destroyed++;
    return 0;
}
static int bp_finstall(void *td, void *fp, int *fd, int flags, void *caps)
{
    struct bp_proc *p = bp_proc_of(td);
    struct bp_file *f = fp;
    int i;

    bp_finstall_calls++;
    VIOL_IF(td != bp_cur);               /* fdalloc/finstall work on td->td_proc: it must be the running thread's */
    VIOL_IF(flags != 0 || caps != NULL); /* what core/dev passes */
    VIOL_IF(f->f.f_count <= 0);
    for (i = 0; i < p->limit; i++)
        if (p->tab[i] == NULL) {
            p->tab[i] = f;
            f->f.f_count++;              /* finstall holds its own reference (lock add [fp+0x28],1 at 0x7481e6) */
            *fd = i;
            return 0;
        }
    return 24;                           /* EMFILE: no reference taken */
}
static int bp_close(void *td, int fd)
{
    struct bp_proc *p = bp_proc_of(td);
    struct bp_file *f = bp_lookup(td, fd);

    bp_close_calls++;
    VIOL_IF(td != bp_cur);
    if (fd >= 0 && fd <= 2 && p == &bp_kproc && bp_gate_deny)
        return 22;                       /* 0x7476d9-0x7476e6: reported, EINVAL, the descriptor stays */
    if (f == NULL) return 9;
    p->tab[fd] = NULL;
    return bp_fdrop(f, td);
}
/* uiomove: copies in place and advances the uio exactly like the stock one */
static void bp_uiomove(unsigned char *img, unsigned long long off, unsigned long long n, int is_read, void *uio, const struct lkl_kabi *k)
{
    struct dev_iovec **piov = (struct dev_iovec **)((char *)uio + k->uio_uio_iov);
    int *pcnt = (int *)((char *)uio + k->uio_uio_iovcnt);
    lkl_s64 *presid = (lkl_s64 *)((char *)uio + k->uio_uio_resid);
    lkl_s64 *poff = (lkl_s64 *)((char *)uio + k->uio_uio_offset);

    while (n > 0 && *pcnt > 0) {
        struct dev_iovec *v = *piov;
        unsigned long long c = v->iov_len < n ? v->iov_len : n;

        if (c == 0) { (*piov)++; (*pcnt)--; continue; }
        if (is_read) memcpy(v->iov_base, img + off, (size_t)c); else memcpy(img + off, v->iov_base, (size_t)c);
        v->iov_base = (char *)v->iov_base + c;
        v->iov_len -= c;
        off += c; n -= c;
        *presid -= (lkl_s64)c;
        *poff += (lkl_s64)c;
        if (v->iov_len == 0) { (*piov)++; (*pcnt)--; }
    }
}
static int bp_io(void *td, int fd, void *uio, lkl_s64 offset, int is_read)
{
    const struct lkl_kabi *k = dev_kabi;
    struct bp_file *f = bp_lookup(td, fd);
    struct dev_iovec *iov;
    lkl_s64 resid, before, total = 0;
    int cnt, i, err = 0;
    unsigned long long avail, n;
    struct bp_step st = { 0, -1 };

    is_read ? bp_pread_calls++ : bp_pwrite_calls++;
    VIOL_IF(td != bp_cur);
    if (f == NULL) return 9;
    if ((is_read && !(f->f.f_flag & 1)) || (!is_read && !(f->f.f_flag & 2))) return 9;      /* fget_read / fget_write mode check */
    if (!f->seekable) return 29;
    if (offset < 0) return 22;
    iov = *(struct dev_iovec **)((char *)uio + k->uio_uio_iov);
    cnt = *(int *)((char *)uio + k->uio_uio_iovcnt);
    resid = *(lkl_s64 *)((char *)uio + k->uio_uio_resid);
    bp_last_segflg = *(int *)((char *)uio + k->uio_uio_segflg);
    VIOL_IF(bp_last_segflg != 1);        /* UIO_SYSSPACE: any other value is a user uio (vn_io_fault 0x6c8a21) */
    VIOL_IF(*(unsigned *)((char *)uio + k->uio_uio_iovcnt + 4) != 0);      /* the 32-bit count is followed by zero padding */
    VIOL_IF(cnt < 1 || cnt > 1024 || iov == NULL);
    for (i = 0; i < cnt; i++) { VIOL_IF(iov[i].iov_base == NULL); total += (lkl_s64)iov[i].iov_len; }
    VIOL_IF(resid != total);             /* the core must hand over a consistent uio (resid == sum of the iovecs) */
    *(int *)((char *)uio + 0x24) = is_read ? 0 : 1;                  /* set by the kernel */
    *(void **)((char *)uio + k->uio_uio_td) = td;
    *(lkl_s64 *)((char *)uio + k->uio_uio_offset) = offset;
    if (resid == 0) { *(unsigned long long *)((char *)td + 0x408) = 0; return 0; }
    before = resid;
    if (bp_script_pos < bp_nscript) st = bp_script[bp_script_pos++];
    avail = is_read ? ((unsigned long long)offset < f->isize ? f->isize - (unsigned long long)offset : 0) : (unsigned long long)(BP_IMG - (unsigned long long)offset);
    n = (unsigned long long)resid;
    if (st.progress >= 0 && (unsigned long long)st.progress < n) n = (unsigned long long)st.progress;
    if (bp_chunk != 0 && (unsigned long long)bp_chunk < n) n = (unsigned long long)bp_chunk;
    if (n > avail) n = avail;
    if (!is_read && (unsigned long long)offset + n > f->isize) f->isize = (unsigned long long)offset + n;
    bp_uiomove(f->img, (unsigned long long)offset, n, is_read, uio, k);
    err = st.err;
    resid = *(lkl_s64 *)((char *)uio + k->uio_uio_resid);
    if (err != 0 && resid != before && (err == 4 || err == -1 || err == 35)) err = 0;    /* dofileread 0x513ab8-0x513ad9 */
    *(unsigned long long *)((char *)td + 0x408) = (unsigned long long)(before - resid);
    return err;
}
static int bp_preadv(void *td, int fd, void *uio, lkl_s64 off) { return bp_io(td, fd, uio, off, 1); }
static int bp_pwritev(void *td, int fd, void *uio, lkl_s64 off) { return bp_io(td, fd, uio, off, 0); }
static int bp_fsync(void *td, int fd, int full)
{
    struct bp_file *f = bp_lookup(td, fd);

    bp_fsync_calls++;
    VIOL_IF(td != bp_cur);
    VIOL_IF(full != 0 && full != 1);
    if (f == NULL) return 9;
    if (!f->is_vnode) return 22;
    if (bp_fsync_pos < bp_nfsync_errs) return bp_fsync_errs[bp_fsync_pos++];
    return 0;
}
static void *bp_cap_rights_init(int version, void *rights, ...)
{
    unsigned long long *r = rights;
    va_list ap;
    unsigned long long v;

    VIOL_IF(version != 0);
    r[0] = 0x0200000000000000ull;        /* dis 0x3089fe-0x308a05 */
    r[1] = 0x0400000000000000ull;
    va_start(ap, rights);
    while ((v = va_arg(ap, unsigned long long)) != 0)
        r[((v >> 57) & 0x1f) == 1 ? 0 : 1] |= v;
    va_end(ap);
    return rights;
}

/* ---- what core/dev needs around dev_blk_file.c ---- */
static struct lkl_kimports bp_ki;
static struct lkl_kabi bp_kabi;
const struct lkl_kimports *dev_ki = &bp_ki;
const struct lkl_kabi *dev_kabi = &bp_kabi;
struct lkl_host_operations *dev_ops;        /* only the BFS batch sync takes a mutex from it; this harness has no bfs_fbc_sync import */
struct lkl_dev_stats dev_stats;
void *dev_curthread(void) { return bp_cur; }
void *dev_alloc(unsigned long n) { bp_dev_allocs++; return calloc(1, n); }
void dev_free(void *p) { if (p) { bp_dev_frees++; free(p); } }
void dev_memset(void *p, int c, unsigned long n) { memset(p, c, n); }
void dev_memcpy(void *d, const void *s, unsigned long n) { memcpy(d, s, n); }
/* the disk buffer region: plain heap, counted with the rest; nothing is donated, and the model has no domain 0 */
void *dev_blk_alloc(unsigned long n) { return dev_alloc(n); }
void dev_blk_free(void *p) { dev_free(p); }
void *dev_blk_donated(unsigned long n) { (void)n; return NULL; }
int lkl_target_host_d0(unsigned int v[4]) { (void)v; return 0; }
/* the block writer's image table lock: this harness runs one thread */
void *lkl_host_hlock_alloc(void) { return calloc(1, 1); }
void lkl_host_hlock_free(void *l) { free(l); }
void lkl_host_hlock_lock(void *l) { (void)l; }
void lkl_host_hlock_unlock(void *l) { (void)l; }
/* file_call_get waits for a free work area only when more writers than areas exist: never in this one-thread harness */
int lkl_host_is_dead(void) { return 0; }
int lkl_host_wait_ms_teardown(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms) { (void)word; (void)val; (void)timeout_ms; return 0; }
void lkl_host_wake(const void *word) { (void)word; }
int lkl_dev_errno_bsd_to_linux(int e) { return e < 0 ? 4 : e; }
static struct dev_blk_backend bp_be;
static int bp_add_err, bp_added;
static struct dev_blk_health bp_health;
int dev_blk_add(const struct dev_blk_backend *be, u32 nqueues, int *id_out)
{
    CHECK(nqueues == 1);
    bp_added++;
    bp_be = *be;
    if (be->health_bind) be->health_bind(be->ctx, &bp_health);
    if (id_out) *id_out = 0;
    if (bp_add_err) {                    /* dev_blk_add consumes the backend context on every path */
        if (be->release) be->release(be->ctx);
        return bp_add_err;
    }
    return 0;
}

static void bp_reset(void)
{
    memset(&bp_app, 0, sizeof(bp_app)); memset(&bp_kproc, 0, sizeof(bp_kproc));
    memset(bp_td_app, 0, sizeof(bp_td_app)); memset(bp_td_wrk, 0, sizeof(bp_td_wrk));
    memset(&bp_img_file, 0, sizeof(bp_img_file)); memset(&bp_other, 0, sizeof(bp_other));
    *(struct bp_proc **)(bp_td_app + 8) = &bp_app;
    *(struct bp_proc **)(bp_td_wrk + 8) = &bp_kproc;
    bp_app.limit = bp_kproc.limit = BP_NFD;
    bp_img_file.f.f_flag = 3; bp_img_file.f.f_type = 1; bp_img_file.f.f_count = 1;       /* the controller's descriptor 3 holds the one reference */
    bp_img_file.isize = BP_IMG; bp_img_file.is_vnode = 1; bp_img_file.seekable = 1;
    for (unsigned i = 0; i < BP_IMG; i++) bp_img_file.img[i] = (unsigned char)((i * 7 + 3) & 0xff);
    bp_app.tab[0] = bp_app.tab[1] = bp_app.tab[2] = &bp_other; bp_other.f.f_count = 3;   /* stdio of the app: so the image sits at fd 3 */
    bp_other.f.f_flag = 3; bp_other.is_vnode = 0;
    bp_app.tab[3] = &bp_img_file;
    bp_cur = bp_td_app;
    bp_gate_deny = 0; bp_chunk = 0; bp_nscript = bp_script_pos = 0; bp_nfsync_errs = bp_fsync_pos = 0;
    bp_close_calls = bp_pread_calls = bp_pwrite_calls = bp_fsync_calls = bp_finstall_calls = 0;
    bp_dev_frees = bp_dev_allocs = 0; bp_add_err = bp_added = 0;
    memset(&bp_health, 0, sizeof(bp_health));
    bp_last_segflg = -1;
    memset(&dev_stats, 0, sizeof(dev_stats));
}

static void bp_wire(void)
{
    struct ps5_fdnet_raw r = mocks;

    memset(&bp_ki, 0, sizeof(bp_ki));
    memset(&bp_kabi, 0, sizeof(bp_kabi));
    r.fget = bp_fget; r.fdrop = bp_fdrop; r.fsync = bp_fsync;
    ps5_ad_fdnet_bind_raw(&r);           /* the adapters call the model */
    bp_ki.fget = ps5_ki_fget;            /* ... and the core calls the adapters where they exist */
    bp_ki.kern_fsync = ps5_ki_kern_fsync;
    bp_ki.fdrop = bp_fdrop; bp_ki.finstall = bp_finstall; bp_ki.kern_close = bp_close;
    bp_ki.kern_preadv = bp_preadv; bp_ki.kern_pwritev = bp_pwritev;
    bp_ki.cap_rights_init_ = (void *(*)(int, void *, ...))bp_cap_rights_init;
    bp_kabi.uio_uio_iov = 0; bp_kabi.uio_uio_iovcnt = 8; bp_kabi.uio_uio_offset = 16; bp_kabi.uio_uio_resid = 24;       /* 10.60 field offsets; compact test-only uio prefix */
    bp_kabi.uio_uio_segflg = 32; bp_kabi.uio_uio_td = 40; bp_kabi.uio_uio_rw = 36;
    bp_kabi.sizeof_uio = 48; bp_kabi.k_UIO_SYSSPACE = 1;
}

static int bp_req(struct dev_blk_req *r, u32 type, u64 sector, struct dev_iovec *buf, int count)
{
    *r = (struct dev_blk_req){ .type = type, .sector = sector, .buf = buf, .count = count };
    return bp_be.request(bp_be.ctx, r);
}

static void test_blk_path(void)
{
    struct lkl_boot_disk disk = { .fd = 3, .flags = 0, .size = BP_IMG };
    struct dev_blk_req rq;
    unsigned char b0[512], b1[4096], b2[1000], b3[3000], b4[96], big[BP_IMG + 512];
    struct dev_iovec v[3];
    int id = -1, e, i;
    extern int dev_blk_file_test_no_read_cache;

    dev_blk_file_test_no_read_cache = 1;      /* this model checks the exact host calls of each guest read: no sub-block read cache (dev_blk_readcache_host.inc tests that) */

    /* 1. BOOT thread: fget through the adapter, backend registered, nothing installed yet */
    bp_reset(); bp_wire();
    e = lkl_dev_blk_add_file(bp_td_app, &disk, 1, &id);
    CHECK(e == 0 && bp_added == 1 && bp_img_file.f.f_count == 2);            /* controller fd + the held fget reference */
    CHECK(bp_finstall_calls == 0 && bp_kproc.tab[0] == NULL);
    /* 2. a worker of the kproc installs it: +1 (finstall), the fget hold is dropped: controller + kproc table */
    bp_cur = bp_td_wrk;
    CHECK(bp_be.open(bp_be.ctx) == 0);
    CHECK(bp_kproc.tab[0] == &bp_img_file && bp_app.tab[3] == &bp_img_file && bp_img_file.f.f_count == 2 && bp_finstall_calls == 1);
    /* 3. sector reads, scatter reads, the last sector, past the end, zero length */
    CHECK(bp_req(&rq, 0, 0, &(struct dev_iovec){ b0, 512 }, 1) == 0 && memcmp(b0, bp_img_file.img, 512) == 0 && bp_last_segflg == 1);
    v[0] = (struct dev_iovec){ b2, sizeof(b2) }; v[1] = (struct dev_iovec){ b3, sizeof(b3) }; v[2] = (struct dev_iovec){ b4, sizeof(b4) };
    CHECK(bp_req(&rq, 0, 8, v, 3) == 0 && memcmp(b2, bp_img_file.img + 4096, 1000) == 0 && memcmp(b3, bp_img_file.img + 5096, 3000) == 0 && memcmp(b4, bp_img_file.img + 8096, 96) == 0);
    CHECK(bp_req(&rq, 0, BP_IMG / 512 - 1, &(struct dev_iovec){ b0, 512 }, 1) == 0 && memcmp(b0, bp_img_file.img + BP_IMG - 512, 512) == 0);
    bp_pread_calls = 0;
    CHECK(bp_req(&rq, 0, BP_IMG / 512 - 1, &(struct dev_iovec){ big, 1024 }, 1) == DEV_BLK_STATUS_IOERR && bp_pread_calls == 0);   /* past the capacity: refused before the kernel */
    CHECK(bp_req(&rq, 0, BP_IMG / 512, &(struct dev_iovec){ big, 512 }, 1) == DEV_BLK_STATUS_IOERR && bp_pread_calls == 0);
    CHECK(bp_req(&rq, 0, BP_IMG / 512, NULL, 0) == DEV_BLK_STATUS_OK && bp_pread_calls == 0);                                    /* zero length at the end: ok, no call */
    /* 4. short transfers: the loop continues on the same uio (the iov array advanced in place) */
    bp_chunk = 1000; bp_pread_calls = 0;
    memset(b1, 0, sizeof(b1));
    CHECK(bp_req(&rq, 0, 16, &(struct dev_iovec){ b1, 4096 }, 1) == 0 && memcmp(b1, bp_img_file.img + 8192, 4096) == 0 && bp_pread_calls == 5 && dev_stats.blk_partial == 4);
    v[0] = (struct dev_iovec){ b2, sizeof(b2) }; v[1] = (struct dev_iovec){ b3, sizeof(b3) };
    memset(b2, 0, sizeof(b2)); memset(b3, 0, sizeof(b3));
    CHECK(bp_req(&rq, 0, 32, v, 2) == 0 && memcmp(b2, bp_img_file.img + 16384, 1000) == 0 && memcmp(b3, bp_img_file.img + 17384, 3000) == 0);
    bp_chunk = 0;
    /* 5. EINTR: no progress -> retried; progress -> dofileread turns it into success with the partial count; hard error -> IOERR */
    bp_script[0] = (struct bp_step){ 4, 0 }; bp_script[1] = (struct bp_step){ -1, -1 }; bp_nscript = 2; bp_script_pos = 0; bp_pread_calls = 0;
    CHECK(bp_req(&rq, 0, 1, &(struct dev_iovec){ b0, 512 }, 1) == 0 && bp_pread_calls == 2 && memcmp(b0, bp_img_file.img + 512, 512) == 0);
    bp_script[0] = (struct bp_step){ 4, 100 }; bp_nscript = 1; bp_script_pos = 0; bp_pread_calls = 0;
    CHECK(bp_req(&rq, 0, 2, &(struct dev_iovec){ b0, 512 }, 1) == 0 && bp_pread_calls == 2 && memcmp(b0, bp_img_file.img + 1024, 512) == 0);
    bp_script[0] = (struct bp_step){ -1, 0 }; bp_nscript = 1; bp_script_pos = 0;            /* ERESTART (-1) without progress: retried */
    CHECK(bp_req(&rq, 0, 3, &(struct dev_iovec){ b0, 512 }, 1) == 0 && memcmp(b0, bp_img_file.img + 1536, 512) == 0);
    bp_script[0] = (struct bp_step){ 5, 0 }; bp_nscript = 1; bp_script_pos = 0;
    CHECK(bp_req(&rq, 0, 4, &(struct dev_iovec){ b0, 512 }, 1) == DEV_BLK_STATUS_IOERR && dev_stats.blk_last_errno == 5);
    bp_nscript = 0; bp_script_pos = 0;
    /* 6. writes, read back, flush, read-only refusal */
    for (i = 0; i < 4096; i++) b1[i] = (unsigned char)(i ^ 0x5a);
    CHECK(bp_req(&rq, 1, 64, &(struct dev_iovec){ b1, 4096 }, 1) == 0 && memcmp(bp_img_file.img + 64 * 512, b1, 4096) == 0 && bp_last_segflg == 1);
    CHECK(bp_req(&rq, 4, 0, NULL, 0) == 0 && bp_fsync_calls == 1);
    bp_fsync_errs[0] = 4; bp_fsync_errs[1] = -1; bp_nfsync_errs = 2; bp_fsync_pos = 0; bp_fsync_calls = 0;
    CHECK(bp_req(&rq, 1, 64, &(struct dev_iovec){ b1, 4096 }, 1) == 0);
    CHECK(bp_req(&rq, 5, 0, NULL, 0) == 0 && bp_fsync_calls == 3);                         /* EINTR, ERESTART, then success */
    bp_fsync_errs[0] = 5; bp_nfsync_errs = 1; bp_fsync_pos = 0;
    CHECK(bp_req(&rq, 1, 64, &(struct dev_iovec){ b1, 4096 }, 1) == 0);
    CHECK(bp_req(&rq, 4, 0, NULL, 0) == DEV_BLK_STATUS_IOERR);
    CHECK(bp_health.errors == 2);                                                          /* the hard read error of step 5 and this failed fsync */
    bp_nfsync_errs = 0;
    /* 7. an image shorter than the declared size (the core has no fstat): EOF mid-request -> EIO, never garbage */
    bp_img_file.isize = BP_IMG - 4096; bp_script_pos = bp_nscript = 0;
    CHECK(bp_req(&rq, 0, (BP_IMG - 4096) / 512, &(struct dev_iovec){ b1, 512 }, 1) == DEV_BLK_STATUS_IOERR && dev_stats.blk_last_errno == 5);
    CHECK(bp_req(&rq, 0, (BP_IMG - 4096) / 512 - 1, &(struct dev_iovec){ b1, 1024 }, 1) == DEV_BLK_STATUS_IOERR);        /* one sector valid, one beyond */
    bp_img_file.isize = BP_IMG;
    /* 8. shutdown: the close runs on the worker, closes the kproc descriptor (gate passed), release frees without a drop */
    bp_close_calls = 0;
    bp_be.close(bp_be.ctx);
    CHECK(bp_close_calls == 1 && bp_kproc.tab[0] == NULL && bp_img_file.f.f_count == 1 && bp_img_file.destroyed == 0);
    bp_cur = bp_td_app;
    bp_be.release(bp_be.ctx);
    CHECK(bp_img_file.f.f_count == 1 && bp_dev_frees == bp_dev_allocs);
    CHECK(bp_close(bp_td_app, 3) == 0 && bp_img_file.f.f_count == 0 && bp_img_file.destroyed == 1);       /* the controller closes its descriptor after BOOT: destroyed exactly once */
    CHECK(viol == 0);

    /* R-2: the Sony close gate for descriptors 0..2 refuses (authid 0x480000000000000f / 0x10 -> EINVAL): the kproc's fd 0 stays installed, the disk file leaks one reference.
     * The core ignores kern_close's result (dev_blk_file.c file_close); the model shows the shape a console probe must rule out (docs/ps5_p3/blk_readiness.md R-2). */
    bp_reset(); bp_wire(); bp_gate_deny = 1;
    CHECK(lkl_dev_blk_add_file(bp_td_app, &disk, 1, &id) == 0);
    bp_cur = bp_td_wrk; CHECK(bp_be.open(bp_be.ctx) == 0);
    CHECK(bp_kproc.tab[0] == &bp_img_file);                                              /* a fresh kproc table hands out descriptor 0 */
    bp_be.close(bp_be.ctx);
    CHECK(bp_kproc.tab[0] == &bp_img_file && bp_img_file.f.f_count == 2);
    bp_gate_deny = 0;
    /* with descriptors 0..2 of the kproc occupied the image lands at 3 and the gate is not involved at all */
    bp_reset(); bp_wire(); bp_gate_deny = 1;
    bp_kproc.tab[0] = bp_kproc.tab[1] = bp_kproc.tab[2] = &bp_other;
    CHECK(lkl_dev_blk_add_file(bp_td_app, &disk, 1, &id) == 0);
    bp_cur = bp_td_wrk; CHECK(bp_be.open(bp_be.ctx) == 0 && bp_kproc.tab[3] == &bp_img_file);
    bp_be.close(bp_be.ctx);
    CHECK(bp_kproc.tab[3] == NULL && bp_img_file.f.f_count == 1);
    bp_cur = bp_td_app; bp_be.release(bp_be.ctx);
    CHECK(viol == 0);

    /* 9. failure paths: every reference is released exactly once */
    bp_reset(); bp_wire(); disk.fd = 77;
    CHECK(lkl_dev_blk_add_file(bp_td_app, &disk, 1, &id) == 9 && bp_added == 0 && bp_img_file.f.f_count == 1 && bp_dev_frees == bp_dev_allocs);      /* EBADF, nothing held, ctx freed */
    disk.fd = 3;
    bp_reset(); bp_wire(); bp_add_err = 12;                                              /* dev_blk_add fails after fget: its release() drops the hold once */
    CHECK(lkl_dev_blk_add_file(bp_td_app, &disk, 1, &id) == 12 && bp_img_file.f.f_count == 1 && bp_dev_frees == bp_dev_allocs);
    bp_reset(); bp_wire(); bp_kproc.limit = 0;                                           /* EMFILE in the kproc table: fp stays ours, release drops it once */
    CHECK(lkl_dev_blk_add_file(bp_td_app, &disk, 1, &id) == 0);
    bp_cur = bp_td_wrk; CHECK(bp_be.open(bp_be.ctx) == 24 && bp_img_file.f.f_count == 2);
    bp_cur = bp_td_app; bp_be.release(bp_be.ctx);
    CHECK(bp_img_file.f.f_count == 1 && bp_img_file.destroyed == 0 && bp_dev_frees == bp_dev_allocs);
    CHECK(bp_close(bp_td_app, 3) == 0 && bp_img_file.destroyed == 1);
    /* read-only disk */
    bp_reset(); bp_wire(); disk.flags = LKL_BOOT_F_DISK_RO;
    CHECK(lkl_dev_blk_add_file(bp_td_app, &disk, 1, &id) == 0);
    bp_cur = bp_td_wrk; CHECK(bp_be.open(bp_be.ctx) == 0);
    CHECK(bp_req(&rq, 1, 0, &(struct dev_iovec){ b0, 512 }, 1) == DEV_BLK_STATUS_IOERR && bp_pwrite_calls == 0 && dev_stats.blk_last_errno == 30);
    bp_be.close(bp_be.ctx); bp_cur = bp_td_app; bp_be.release(bp_be.ctx);
    disk.flags = 0;
    /* a descriptor that is not seekable / not readable is the kernel's error, passed through as IOERR (ESPIPE / EBADF) */
    bp_reset(); bp_wire(); bp_img_file.seekable = 0;
    CHECK(lkl_dev_blk_add_file(bp_td_app, &disk, 1, &id) == 0);
    bp_cur = bp_td_wrk; CHECK(bp_be.open(bp_be.ctx) == 0);
    CHECK(bp_req(&rq, 0, 0, &(struct dev_iovec){ b0, 512 }, 1) == DEV_BLK_STATUS_IOERR && dev_stats.blk_last_errno == 29);
    bp_be.close(bp_be.ctx); bp_cur = bp_td_app; bp_be.release(bp_be.ctx);
    CHECK(viol == 0);
    bind_mocks();
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    bind_golden_table(argv[1]);
    test_bind_install();
    test_fget();
    test_files();
    test_socket_listen_accept();
    test_shutdown();
    test_setopt();
    test_sendit();
    test_sosend_direct();
    test_recvit();
    test_upcalls();
    test_blk_path();
    printf("%d checks, %d failures, %d model violations\n", checks, failures, viol);
    return failures == 0 && viol == 0 ? 0 : 1;
}
