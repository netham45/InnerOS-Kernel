/*
 * ps5_ad_shmkq_host.c - host test of core/target/ps5/ps5_ad_shmkq.c against a scripted model of the Sony 10.60 entries (docs/ps5_ad/shmkq.md).
 * The model enforces the argument contracts the adapters rely on (shm_open args record, kqueue_register record and waitok, kqueue_scan arguments incl. the copyout
 * thunk and the kernel-only destination, mutex discipline of the kqueue acquire/release, reference balance of every held file and of kq_refcnt) and counts violations;
 * the checks below compare results and model state.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_shmkq.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_kimports.h"

static int ring_lines;
int lkl_printf(const char *fmt, ...) { (void)fmt; ring_lines++; return 0; }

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

static int viol;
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
_Static_assert(__builtin_offsetof(struct fake_file, f_type) == 0x20 && __builtin_offsetof(struct fake_file, f_flag) == 0x24, "file layout");

/* struct kqueue as far as the adapter touches it: lock word +0x18, refcnt +0x20, state +0xb0 */
struct fake_kq {
    char pad0[0x18];
    unsigned long long lock;
    int refcnt;
    int pad1;
    char pad2[0xb0 - 0x28];
    unsigned int state;
    char pad3[0x40];
};
_Static_assert(__builtin_offsetof(struct fake_kq, lock) == 0x18 && __builtin_offsetof(struct fake_kq, refcnt) == 0x20 && __builtin_offsetof(struct fake_kq, state) == 0xb0, "kq layout");

struct fake_shmfd { unsigned long long size; };

struct kev {
    unsigned long long ident;
    short filter;
    unsigned short flags;
    unsigned int fflags;
    long long data;
    unsigned long long udata;
};
_Static_assert(sizeof(struct kev) == 0x20, "kevent");

static struct fake_file fKq, fPlain;
static struct fake_kq kq;
static unsigned char td_mem[0x600] __attribute__((aligned(16)));
static void *const TD = td_mem;
#define TD_RET (*(unsigned long long *)(td_mem + 0x408))
#define KQFD 20
#define PLAINFD 21
static unsigned char thunks[0xa5 * 8 + 16] __attribute__((aligned(16)));
#define THUNK_COPYOUT ((unsigned long long)(void *)thunks + 0x290)

static int held_n; static void *held[8];
static int lock_calls, unlock_calls, wake_calls;
static int is_held(void *w) { int i; for (i = 0; i < held_n; i++) if (held[i] == w) return 1; return 0; }
static void m_lock(void *w, int opts, const char *file, int line)
{
    VIOL_IF(opts != 0 || file != NULL || line != 0);
    VIOL_IF(is_held(w));
    VIOL_IF(held_n >= 8);
    held[held_n++] = w;
    lock_calls++;
}
static void m_unlock(void *w, int opts, const char *file, int line)
{
    int i;
    VIOL_IF(opts != 0 || file != NULL || line != 0);
    VIOL_IF(!is_held(w));
    for (i = 0; i < held_n; i++) if (held[i] == w) { held[i] = held[--held_n]; break; }
    unlock_calls++;
}
static void m_wakeup(void *chan)
{
    wake_calls++;
    VIOL_IF(chan != &kq.refcnt);
    VIOL_IF(!is_held(&kq.lock));         /* the Sony release wakes under the kqueue lock (dis 0x361d43-0x361d6f) */
    VIOL_IF(kq.refcnt != 1);             /* only when the count reaches 1 (0x361d55) */
}

/* ---- scripted Sony entries ---- */
static int n_fget, n_fdrop, n_ftrunc, n_shmopen, n_kqbody, n_reg, n_scan, n_close;
static int ftrunc_ret, shmopen_ret, kqbody_ret, close_ret;
static int reg_ret[4];                    /* result of the Nth registration (0 default) */
static struct { int fd; long long len; void *td; } last_ftrunc;
static struct kev last_reg[4];
static int last_close_fd;
static int last_scan_maxev, last_scan_tsp_null; static long long last_tsp_sec, last_tsp_nsec;
static struct kev pending[16]; static int n_pending;     /* what the scripted kqueue holds ready */
static int scan_rc_noevents;                              /* rc when no event is collected (0 = timeout, 4, -1, ...) */
static int scan_rc_events;                                /* rc when events were collected: EFAULT from kevent_copyout */
static int scan_report_n;                                 /* -1: the true count; else a lying td_retval */
static int scan_blank_slot;                               /* the slot to wipe (broken staging), -1 none */
static int scan_no_retval;                                /* a scan that leaves td_retval alone (not a path the kernel has; proves the adapter clears it first) */
static struct ps5_shmkq_raw mocks;
static unsigned long long expect_copyout;                 /* the thunk the model expects kqueue_scan to be handed */

static struct fake_file *fd_lookup(int fd)
{
    if (fd == KQFD) return &fKq;
    if (fd == PLAINFD) return &fPlain;
    return NULL;
}
static int m_fget(void *td, int fd, void **out, int mode)
{
    struct fake_file *f = fd_lookup(fd);
    n_fget++;
    VIOL_IF(out == NULL || td != TD || mode != 0);
    *out = NULL;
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
    VIOL_IF(f != &fKq && f != &fPlain);
    VIOL_IF(f->f_count <= 0);
    f->f_count--;
    return 0;
}
static int m_ftruncate(void *td, int fd, long long len)
{
    n_ftrunc++;
    last_ftrunc.fd = fd; last_ftrunc.len = len; last_ftrunc.td = td;
    return ftrunc_ret;
}
static int m_shmopen(void *td, const unsigned long long *a)
{
    n_shmopen++;
    VIOL_IF(td != TD || a == NULL);
    if (a == NULL) return 22;
    VIOL_IF(a[0] != 1ull);               /* SHM_ANON (dis 0x818f3b) */
    VIOL_IF(a[1] != 2ull);               /* O_RDWR in a clean slot: the body reads 32 bits (0x818ebf) */
    VIOL_IF(a[2] != 0x180ull);           /* 0600, read as a 16-bit slot (0x818efa) */
    if (shmopen_ret == 0) TD_RET = 30;
    return shmopen_ret;
}
static int m_kqbody(void *td, const unsigned long long *a)
{
    n_kqbody++;
    VIOL_IF(td != TD || a == NULL);
    if (kqbody_ret == 0) TD_RET = KQFD;
    return kqbody_ret;
}
static int m_register(void *kqp, void *kevp, void *td, int waitok)
{
    int idx = n_reg++;
    VIOL_IF(kqp != &kq || td != TD || waitok != 1 || kevp == NULL);
    VIOL_IF(kq.refcnt < 2);              /* acquired (referenced) */
    VIOL_IF(is_held(&kq.lock));          /* registered with the kqueue lock released (dis 0x361b52 before 0x361c74) */
    if (idx < 4 && kevp) last_reg[idx] = *(struct kev *)kevp;
    return idx < 4 ? reg_ret[idx] : 0;
}
static int m_scan(void *kqp, int maxev, void *opsp, const void *tsp, void *keva, void *td)
{
    struct { unsigned long long arg, k_copyout, k_copyin; } *ops = opsp;
    struct kev *k = keva;
    int n, i;

    n_scan++;
    VIOL_IF(kqp != &kq || td != TD || keva == NULL || opsp == NULL);
    if (opsp == NULL || keva == NULL) return 22;
    VIOL_IF(kq.refcnt < 2 || is_held(&kq.lock));
    VIOL_IF(maxev < 1 || maxev > 7);
    VIOL_IF(ops->k_copyout != expect_copyout);                   /* the CFI thunk of kevent_copyout */
    VIOL_IF(ops->arg == 0 || ((unsigned long long *)ops->arg)[3] < 0x800000000000ull);   /* kevent_copyout's destination: kernel-only, so copyout faults */
    last_scan_maxev = maxev;
    last_scan_tsp_null = tsp == NULL;
    if (tsp) { const long long *t = tsp; last_tsp_sec = t[0]; last_tsp_nsec = t[1]; }
    n = n_pending < maxev ? n_pending : maxev;
    for (i = 0; i < n; i++) k[i] = pending[i];
    if (scan_blank_slot >= 0 && scan_blank_slot < maxev) memset(&k[scan_blank_slot], 0, sizeof(*k));
    if (!scan_no_retval) TD_RET = (unsigned long long)(long long)(scan_report_n != -1 ? scan_report_n : n);
    return n > 0 ? scan_rc_events : scan_rc_noevents;
}
static int m_close(void *td, int fd)
{
    n_close++;
    VIOL_IF(td != TD);
    last_close_fd = fd;
    return close_ret;
}

static void bind_mocks(void)
{
    memset(&mocks, 0, sizeof(mocks));
    mocks.ftruncate = m_ftruncate; mocks.shm_open_body = m_shmopen; mocks.kqueue_body = m_kqbody; mocks.kqueue_register = m_register;
    mocks.kqueue_scan = m_scan; mocks.fget = m_fget; mocks.fdrop = m_fdrop; mocks.close = m_close; mocks.mtx_lock = m_lock; mocks.mtx_unlock = m_unlock;
    mocks.wakeup = m_wakeup;
    mocks.kevent_copyout = THUNK_COPYOUT; mocks.thunk_lo = (unsigned long long)(void *)thunks; mocks.thunk_n = 0xa5;
    expect_copyout = THUNK_COPYOUT;
    ps5_ad_shmkq_bind_raw(&mocks);
}

static void reset(void)
{
    memset(&fKq, 0, sizeof(fKq)); memset(&fPlain, 0, sizeof(fPlain)); memset(&kq, 0, sizeof(kq));
    memset(td_mem, 0, sizeof(td_mem));
    fKq.f_data = &kq; fKq.f_type = 5; fPlain.f_data = &kq; fPlain.f_type = 2;
    kq.refcnt = 1;
    held_n = 0;
    lock_calls = unlock_calls = wake_calls = 0;
    n_fget = n_fdrop = n_ftrunc = n_shmopen = n_kqbody = n_reg = n_scan = n_close = 0;
    ftrunc_ret = shmopen_ret = kqbody_ret = close_ret = 0;
    memset(reg_ret, 0, sizeof(reg_ret)); memset(last_reg, 0, sizeof(last_reg));
    n_pending = 0; memset(pending, 0, sizeof(pending));
    scan_rc_noevents = 0; scan_rc_events = 14; scan_report_n = -1; scan_blank_slot = -1; scan_no_retval = 0;
    last_scan_maxev = 0; last_scan_tsp_null = 0; last_tsp_sec = last_tsp_nsec = -1;
}

static int balanced(void) { return fKq.f_count == 0 && fPlain.f_count == 0 && kq.refcnt == 1 && held_n == 0 && lock_calls == unlock_calls; }

/* every adapter is assignable to its typed lkl_kimports member (a signature drift is a compile error here) */
static void typecheck(struct lkl_kimports *k)
{
    k->kern_ftruncate = ps5_ki_kern_ftruncate; k->shm_create = ps5_ki_shm_create; k->shm_file_info = ps5_ki_shm_file_info; k->kq_op = ps5_ki_kq_op;
}

static void test_bind_install(void)
{
    struct ps5_bases b = { 0xffffffff9bc50000ull, 0xffffffff9bc50000ull };
    struct ps5_shmkq_raw r;
    static struct lkl_kimports imp;
    struct lkl_kimports *k = &imp;

    ps5_ad_shmkq_bind(&b);
    ps5_ad_shmkq_raw_get(&r);
    CHECK((unsigned long long)(void *)r.ftruncate == ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_FTRUNCATE, &b));
    CHECK((unsigned long long)(void *)r.shm_open_body == ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_SHM_OPEN_BODY, &b));
    CHECK((unsigned long long)(void *)r.kqueue_body == ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_KQUEUE_BODY, &b));
    CHECK((unsigned long long)(void *)r.kqueue_register == ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_KQUEUE_REGISTER, &b));
    CHECK((unsigned long long)(void *)r.kqueue_scan == ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_KQUEUE_SCAN, &b));
    CHECK((unsigned long long)(void *)r.fget == ps5_fw_text(PS5_FW_KIMPORTS_FGET, &b));
    CHECK((unsigned long long)(void *)r.fdrop == ps5_fw_text(PS5_FW_KIMPORTS_FDROP, &b));
    CHECK((unsigned long long)(void *)r.close == ps5_fw_text(PS5_FW_KIMPORTS_KERN_CLOSE, &b));
    CHECK((unsigned long long)(void *)r.mtx_lock == ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, &b));
    CHECK((unsigned long long)(void *)r.mtx_unlock == ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, &b));
    CHECK((unsigned long long)(void *)r.wakeup == ps5_fw_text(PS5_FW_KIMPORTS_WAKEUP, &b));
    CHECK(r.kevent_copyout == ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_THUNK_KEVENT_COPYOUT, &b) && r.thunk_lo == ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, &b) && r.thunk_n == ps5_fw(PS5_FW_PS5_CONST_UPCALL_THUNKS));
    memset(&imp, 0, sizeof(imp));
    ps5_ad_shmkq_install(k);
    {
        static struct lkl_kimports tc;
        typecheck(&tc);
    }
    CHECK(*(unsigned long long *)(void *)&k->kern_ftruncate == (unsigned long long)ps5_ki_kern_ftruncate);
    CHECK(*(unsigned long long *)(void *)&k->shm_create == (unsigned long long)ps5_ki_shm_create);
    CHECK(*(unsigned long long *)(void *)&k->shm_file_info == (unsigned long long)ps5_ki_shm_file_info);
    CHECK(*(unsigned long long *)(void *)&k->kq_op == (unsigned long long)ps5_ki_kq_op);
    /* the refused imports stay NULL, and nothing else is stored */
    CHECK(k->shm_map == NULL && k->shm_unmap == NULL && k->pmap_kextract == NULL && k->m_get2 == NULL && k->kern_socketpair == NULL && k->kern_writev == NULL && k->kern_readv == NULL);
    bind_mocks();
}

static void test_ftruncate(void)
{
    reset();
    CHECK(ps5_ki_kern_ftruncate(TD, 7, 0x12345678abcll) == 0);
    CHECK(n_ftrunc == 1 && last_ftrunc.fd == 7 && last_ftrunc.len == 0x12345678abcll && last_ftrunc.td == TD);
    ftrunc_ret = 22;
    CHECK(ps5_ki_kern_ftruncate(TD, 7, -1) == 22 && last_ftrunc.len == -1);      /* the Sony entry rejects negative lengths itself (dis 0x514374) */
    ftrunc_ret = 9;
    CHECK(ps5_ki_kern_ftruncate(TD, 7, 4096) == 9);
}

static void test_shm_create(void)
{
    int fd = -1;

    reset();
    CHECK(ps5_ki_shm_create(TD, &fd) == 0 && fd == 30 && n_shmopen == 1);
    fd = -1;
    TD_RET = 0xdeadbeef00000000ull;
    shmopen_ret = 24;                    /* EMFILE: the descriptor is not touched */
    CHECK(ps5_ki_shm_create(TD, &fd) == 24 && fd == -1 && n_shmopen == 2);
    shmopen_ret = 0;
    CHECK(ps5_ki_shm_create(TD, NULL) == 22 && n_shmopen == 2);
    TD_RET = 0xffffffffffffffffull;      /* the body stores a sign-extended int */
    CHECK(ps5_ki_shm_create(TD, &fd) == 0 && fd == 30);
}

static void test_shm_file_info(void)
{
    struct fake_file f;
    struct fake_shmfd s;
    unsigned long long size = 0;
    unsigned flags = 99;

    memset(&f, 0, sizeof(f));
    s.size = 0x123456789ull;
    f.f_data = &s; f.f_type = 8; f.f_flag = 3;
    CHECK(ps5_ki_shm_file_info(&f, &size, &flags) == 0 && size == 0x123456789ull && flags == 1);
    f.f_flag = 1;                        /* FREAD only */
    CHECK(ps5_ki_shm_file_info(&f, &size, &flags) == 0 && flags == 0);
    f.f_flag = 2;
    CHECK(ps5_ki_shm_file_info(&f, &size, &flags) == 0 && flags == 1);
    size = 7; flags = 7;
    f.f_type = 2;                        /* a socket */
    CHECK(ps5_ki_shm_file_info(&f, &size, &flags) == 22 && size == 7 && flags == 7);
    f.f_type = 1;
    CHECK(ps5_ki_shm_file_info(&f, &size, &flags) == 22);
    f.f_type = 0x108;                    /* only the 16-bit type counts exactly */
    CHECK(ps5_ki_shm_file_info(&f, &size, &flags) == 22);
    f.f_type = 8; f.f_data = NULL;
    CHECK(ps5_ki_shm_file_info(&f, &size, &flags) == 22);
    f.f_data = &s;
    CHECK(ps5_ki_shm_file_info(NULL, &size, &flags) == 22 && ps5_ki_shm_file_info(&f, NULL, &flags) == 22 && ps5_ki_shm_file_info(&f, &size, NULL) == 22);
}

static void test_kq_create(void)
{
    struct ps5_shmkq_stats a, b;

    reset();
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_CREATE, -1, -1, NULL, NULL, 0, 0) == KQFD);
    CHECK(n_kqbody == 1 && n_reg == 1 && n_close == 0 && balanced());
    CHECK(last_reg[0].ident == 1 && last_reg[0].filter == -11 && last_reg[0].flags == 0x21 && last_reg[0].fflags == 0 && last_reg[0].data == 0 && last_reg[0].udata == 0);
    CHECK(wake_calls == 1);              /* acquire 1 -> 2, release 2 -> 1: the count reaches 1, so the release wakes under the lock */
    reset();
    (void)ps5_ki_kq_op(TD, LKL_KQ_ADD_READ_ONESHOT, KQFD, 4, NULL, NULL, 0, 0);
    CHECK(wake_calls == 1);

    reset();
    kqbody_ret = 24;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_CREATE, -1, -1, NULL, NULL, 0, 0) == -24 && n_reg == 0 && n_close == 0);
    reset();
    reg_ret[0] = 12;                     /* the wake-up registration fails: the new descriptor is closed */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_CREATE, -1, -1, NULL, NULL, 0, 0) == -12 && n_close == 1 && last_close_fd == KQFD && balanced());

    reset();
    ps5_ad_shmkq_stats(&a);
    ps5_ad_shmkq_stats(&b);
    CHECK(a.refused == b.refused);
}

static void test_kq_ops(void)
{
    void *cookie = (void *)0x1234;

    reset();
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_ADD_READ_ONESHOT, KQFD, 17, cookie, NULL, 0, 0) == 0);
    CHECK(n_reg == 1 && last_reg[0].ident == 17 && last_reg[0].filter == -1 && last_reg[0].flags == 0x11 && last_reg[0].fflags == 0 && last_reg[0].udata == 0x1234 && balanced());
    reg_ret[1] = 9;                      /* EBADF: the watched descriptor is not open */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_ADD_READ_ONESHOT, KQFD, -1, cookie, NULL, 0, 0) == -9);
    CHECK(last_reg[1].ident == 0xffffffffffffffffull && balanced());     /* sign-extended like (uintptr_t)fd; the kernel rejects > INT_MAX (0x360a40) */
    reset();
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_DEL, KQFD, 17, NULL, NULL, 0, 0) == 0);
    CHECK(last_reg[0].ident == 17 && last_reg[0].filter == -1 && last_reg[0].flags == 0x2 && last_reg[0].udata == 0 && last_reg[0].fflags == 0 && balanced());
    reg_ret[1] = 2;                      /* ENOENT: already delivered = success */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_DEL, KQFD, 17, NULL, NULL, 0, 0) == 0);
    reg_ret[2] = 22;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_DEL, KQFD, 17, NULL, NULL, 0, 0) == -22 && balanced());
    reset();
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAKE, KQFD, 99, cookie, NULL, 0, 0) == 0);
    CHECK(last_reg[0].ident == 1 && last_reg[0].filter == -11 && last_reg[0].flags == 0 && last_reg[0].fflags == 0x01000000u && last_reg[0].udata == 0 && balanced());

    /* kqueue acquire: bad descriptor, not a kqueue, closing kqueue; nothing is registered and every reference is dropped */
    reset();
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAKE, 55, 0, NULL, NULL, 0, 0) == -9 && n_reg == 0 && balanced());
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_ADD_READ_ONESHOT, PLAINFD, 3, NULL, NULL, 0, 0) == -9 && n_reg == 0 && balanced() && n_fdrop == 1);
    kq.state = 0x10;                     /* KQ_CLOSING */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAKE, KQFD, 0, NULL, NULL, 0, 0) == -9 && n_reg == 0 && balanced() && kq.refcnt == 1);
    kq.state = 0xffffffefu;              /* every other state bit is irrelevant */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAKE, KQFD, 0, NULL, NULL, 0, 0) == 0 && n_reg == 1 && balanced());
    fKq.f_data = NULL;
    kq.state = 0;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAKE, KQFD, 0, NULL, NULL, 0, 0) == -9 && balanced());
    fKq.f_data = &kq;

    /* a kqueue somebody else holds a reference on: the release does not wake unless it drops to 1 */
    reset();
    kq.refcnt = 2;
    wake_calls = 0;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAKE, KQFD, 0, NULL, NULL, 0, 0) == 0 && kq.refcnt == 2 && wake_calls == 0);
    reset();
    CHECK(ps5_ki_kq_op(TD, 77, KQFD, 0, NULL, NULL, 0, 0) == -22 && n_fget == 0);
    CHECK(viol == 0);
}

static void ev(int i, int filter, unsigned flags, long long data, unsigned long long udata)
{
    pending[i].ident = 5; pending[i].filter = (short)filter; pending[i].flags = (unsigned short)flags; pending[i].fflags = 0; pending[i].data = data; pending[i].udata = udata;
}

static void test_kq_wait(void)
{
    struct lkl_kq_event r[16];
    struct ps5_shmkq_stats a, b;
    int n;

    reset();
    memset(r, 0xee, sizeof(r));
    ev(0, -1, 0x10 | 1, 100, 7);                          /* a readable pipe */
    ev(1, -1, 0x8000 | 0x10, 0, 8);                       /* EOF, no data */
    ev(2, -11, 0x20, 0, 0);                               /* the wake-up */
    ev(3, -1, 0x4000, 22, 9);                             /* EV_ERROR: data = errno */
    n_pending = 4;
    n = ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 16, -1);
    CHECK(n == 3 && n_scan == 1 && last_scan_maxev == 7 && last_scan_tsp_null);
    CHECK(r[0].udata == (void *)7 && r[0].data == 100 && r[0].flags == 0 && r[0].pad == 0);
    CHECK(r[1].udata == (void *)8 && r[1].data == 0 && r[1].flags == LKL_KQ_EV_EOF);
    CHECK(r[2].udata == (void *)9 && r[2].data == 22 && r[2].flags == LKL_KQ_EV_ERROR);
    CHECK(balanced() && wake_calls == 1);
    ps5_ad_shmkq_stats(&a);
    CHECK(a.harvest_efault >= 1);

    /* nready limits the request; more than 7 is capped (no mid-scan flush) */
    reset();
    ev(0, -1, 0, 1, 1); ev(1, -1, 0, 2, 2); ev(2, -1, 0, 3, 3);
    n_pending = 3;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 2, -1) == 2 && last_scan_maxev == 2);
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 1, -1) == 1 && last_scan_maxev == 1);
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 3, -1) == 3 && last_scan_maxev == 3);
    n_pending = 12;
    {
        int i;
        for (i = 0; i < 12; i++) ev(i, -1, 0, i, 100 + i);
    }
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 16, -1) == 7 && last_scan_maxev == 7 && r[6].udata == (void *)106);

    /* a stale count in td_retval never leaks into a timeout */
    reset();
    scan_no_retval = 1;
    TD_RET = 5;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, 10) == 0 && balanced());
    scan_no_retval = 0;

    /* only the wake-up fired: 0 events (the same as a timeout) */
    reset();
    ev(0, -11, 0, 0, 0);
    n_pending = 1;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 1, -1) == 0 && balanced());

    /* timeouts: kernel timespec {sec, nsec} */
    reset();
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, 0) == 0 && !last_scan_tsp_null && last_tsp_sec == 0 && last_tsp_nsec == 0);
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, 100) == 0 && last_tsp_sec == 0 && last_tsp_nsec == 100000000ll);
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, 2500) == 0 && last_tsp_sec == 2 && last_tsp_nsec == 500000000ll);
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == 0 && last_scan_tsp_null && balanced());

    /* interruptions: a positive errno is negated, ERESTART / EJUSTRETURN are EINTR, Sony errno 167 passes through */
    reset();
    scan_rc_noevents = 4;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -4 && balanced());
    scan_rc_noevents = -1;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -4);
    scan_rc_noevents = -2;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -4);
    scan_rc_noevents = 167;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -167 && balanced());
    scan_rc_noevents = 22;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, 5000000) == -22);     /* the timeout is passed through; the kernel's own range checks answer */

    /* a copyout that was not refused (rc 0 with events collected): the staged events are still delivered */
    reset();
    ev(0, -1, 0, 4, 44);
    n_pending = 1;
    scan_rc_events = 0;
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == 1 && r[0].udata == (void *)44);

    /* broken harvest contract: refused, one ring line each, balanced */
    reset();
    ps5_ad_shmkq_stats(&a);
    ring_lines = 0;
    ev(0, -1, 0, 4, 44);
    n_pending = 1;
    scan_report_n = 9;                    /* more than we asked for */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -PS5_SHMKQ_EIO && balanced());
    scan_report_n = -1;
    scan_blank_slot = 0;                  /* the staging slot is empty although the scan counted it */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -PS5_SHMKQ_EIO && balanced());
    scan_blank_slot = -1;
    n_pending = 0;
    scan_rc_noevents = 14;                /* EFAULT without an event: nothing to harvest */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -PS5_SHMKQ_EIO && balanced());
    scan_rc_noevents = 0;
    scan_report_n = -3;                   /* a lying negative count is refused as well */
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -PS5_SHMKQ_EIO && balanced());
    ps5_ad_shmkq_stats(&b);
    CHECK(b.refused == a.refused + 4 && ring_lines == 4);
    scan_report_n = -1;

    /* argument checks: nothing is acquired */
    reset();
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, NULL, 4, -1) == -22 && n_fget == 0);
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 0, -1) == -22 && n_fget == 0);
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, -5, -1) == -22 && n_fget == 0 && n_scan == 0);
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, 55, -1, NULL, r, 4, -1) == -9 && n_scan == 0 && balanced());
    CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, PLAINFD, -1, NULL, r, 4, -1) == -9 && n_scan == 0 && balanced());

    /* the copyout thunk must lie in the CFI table, else the wait is refused (the kernel would ud2) */
    {
        struct ps5_shmkq_raw bad = mocks;
        unsigned long long outs[4];
        int i;

        outs[0] = (unsigned long long)(void *)thunks + 0xa5 * 8;       /* one past the table */
        outs[1] = (unsigned long long)(void *)thunks - 8;
        outs[2] = (unsigned long long)(void *)thunks + 0x294;          /* unaligned */
        outs[3] = 0;
        for (i = 0; i < 4; i++) {
            reset();
            bad.kevent_copyout = outs[i];
            ps5_ad_shmkq_bind_raw(&bad);
            ps5_ad_shmkq_stats(&a);
            CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == -PS5_SHMKQ_ENOSYS && n_fget == 0 && n_scan == 0);
            ps5_ad_shmkq_stats(&b);
            CHECK(b.refused == a.refused + 1);
        }
        bad.kevent_copyout = (unsigned long long)(void *)thunks + 0xa4 * 8;      /* the last thunk is fine and is handed to the scan unchanged */
        ps5_ad_shmkq_bind_raw(&bad);
        expect_copyout = bad.kevent_copyout;
        reset();
        CHECK(ps5_ki_kq_op(TD, LKL_KQ_WAIT, KQFD, -1, NULL, r, 4, -1) == 0 && n_scan == 1 && balanced());
        bind_mocks();
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    bind_golden_table(argv[1]);
    test_bind_install();
    test_ftruncate();
    test_shm_create();
    test_shm_file_info();
    test_kq_create();
    test_kq_ops();
    test_kq_wait();
    printf("%d checks, %d failures, %d model violations\n", checks, failures, viol);
    return failures == 0 && viol == 0 ? 0 : 1;
}
