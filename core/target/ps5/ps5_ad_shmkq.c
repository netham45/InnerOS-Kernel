/*
 * ps5_ad_shmkq.c - see ps5_ad_shmkq.h and docs/ps5_ad/shmkq.md (every constant below carries its evidence in that table: `dis A-B` = kernel_1060.bin, raw image offsets,
 * capstone via build/ps5core-work/kdis.py).  Position independent, no libc, no recursion, nothing sleeps except through the Sony entries themselves (kqueue_scan).
 */
#include "ps5_ad_shmkq.h"
#include "ps5_fw.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) shmkq_u64a;
#define U64(p) (*(shmkq_u64a *)&(p))

static struct ps5_shmkq_raw raw;
static struct ps5_shmkq_stats stats;

#define E_NOENT  2
#define E_INTR   4
#define E_BADF   9
#define E_FAULT  14
#define E_INVAL  22

#define TD_RETVAL0 ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL) /*  dis 0x818ff1, 0x3614fe, 0x364b3f: the fd / event count the entries store */

/* struct file (dis 0x749730-0x749742 finit: f_data +0, f_ops +8, f_flag +0x24, f_type +0x20; 0x5143c3 f_flag, 0x746399 f_type) */
#define FILE_DATA ps5_fw(PS5_FW_KABI_OFFSET_FILE_F_DATA)
#define FILE_TYPE ps5_fw(PS5_FW_PS5_OFF_FILE_F_TYPE)
#define FILE_FLAG ps5_fw(PS5_FW_PS5_OFF_FILE_F_FLAG)
#define DTYPE_KQUEUE ps5_fw(PS5_FW_PS5_CONST_DTYPE_KQUEUE) /*  dis 0x361aec (cmp word [fp+0x20], 5), finit(.., 5, ..) 0x3614d2 */
#define DTYPE_SHM ps5_fw(PS5_FW_PS5_CONST_DTYPE_SHM) /*  dis 0x818fdc (mov edx, 8 before finit), 0x746399 */
#define FWRITE ps5_fw(PS5_FW_PS5_CONST_FWRITE) /*  dis 0x5143c6 (test al, 2 on f_flag in kern_ftruncate) */

/* struct shmfd: shm_size at +0 (dis 0x817a90-0x817ae3 shm_stat reads [shmfd] as st_size, 0x818529 shm_dotruncate compares it with the new length) */
#define SHMFD_SIZE ps5_fw(PS5_FW_PS5_OFF_SHMFD_SIZE)

/* shm_open(SHM_ANON, O_RDWR, 0600): args record of the syscall body (dis 0x818ebf r14d=[args+8] flags, 0x818ef7 r12=[args] path, 0x818efa movzx r15d,[args+0x10] mode) */
#define SHM_ANON_PATH ps5_fw(PS5_FW_PS5_CONST_SHM_ANON_PATH) /*  dis 0x818f3b cmp r12, 1 */
#define O_RDWR_FLAG ps5_fw(PS5_FW_PS5_CONST_O_RDWR_FLAG) /*  dis 0x818ec3-0x818ed0 (flags & 1 -> EINVAL, & 0xffcff1fc -> EINVAL), 0x818f9e-0x818fa0 (access mode 0 -> EINVAL) */
#define SHM_MODE_0600 ps5_fw(PS5_FW_PS5_CONST_SHM_MODE_0600)

/* struct kqueue (dis 0x361af7-0x361b52 acquire, 0x361d36-0x361d6f release) */
#define KQ_LOCK ps5_fw(PS5_FW_PS5_OFF_KQUEUE_LOCK_WORD) /*  mutex word: 0x361b03 lea rbx,[kq+0x18]; call 0x4eec40 */
#define KQ_REFCNT ps5_fw(PS5_FW_PS5_OFF_KQUEUE_REFCNT) /*  0x361b23 inc dword [kq+0x20]; 0x361d4f dec, wakeup when it reaches 1 (0x361d55-0x361d5a) */
#define KQ_STATE ps5_fw(PS5_FW_PS5_OFF_KQUEUE_STATE) /*  0x361b15 test byte [kq+0xb0], 0x10 -> release the lock, EBADF */
#define KQ_CLOSING ps5_fw(PS5_FW_PS5_CONST_KQ_CLOSING)
#define KQ_NEVENTS   8                      /* 0x361bbc cmp r14d, 8 (chunk of the change loop); keva is 8 events (0x100 bytes, rbp-0x130..) */
#define KQ_MAXEV     7                      /* we ask the scan for at most 7 events: the mid-scan flush (dis 0x3646e8 cmp eax, 8) can never trigger */

/* Firmware-owned kevents use the bound size, stride and field offsets. */
#define KEVENT_FIELD(type, buf, id) (*(type *)((buf) + ps5_fw(id)))

/* filter / flag values (the sysfilt_ops table at 0x1a766a0, 16-byte entries indexed by ~filter: dis 0x360936-0x360959; entry 0 = file filterops = EVFILT_READ, entry 10 = 0x1a76628 = EVFILT_USER) */
#define EVFILT_READ_V  (-1)
#define EVFILT_WRITE_V (-2)
#define EVFILT_USER_V  (-11)
#define EV_ADD_V ps5_fw(PS5_FW_PS5_CONST_EV_ADD_V) /*  dis 0x3609b7 test byte [kev+0xa], 1 */
#define EV_DELETE_V ps5_fw(PS5_FW_PS5_CONST_EV_DELETE_V) /*  dis 0x360f51 test cl, 2 */
#define EV_ONESHOT_V ps5_fw(PS5_FW_PS5_CONST_EV_ONESHOT) /*  dis 0x364115 / 0x3641e0: kn_flags & 0x10 deletes the knote after delivery */
#define EV_CLEAR_V ps5_fw(PS5_FW_PS5_CONST_EV_CLEAR) /*  dis 0x365773 test byte [kn+0x3a], 0x20: the user filter resets on delivery */
#define EV_ERROR_V ps5_fw(PS5_FW_PS5_CONST_EV_ERROR) /*  dis 0x361c9a */
#define EV_EOF_V ps5_fw(PS5_FW_PS5_CONST_EV_EOF_V)
#define NOTE_TRIGGER_V ps5_fw(PS5_FW_PS5_CONST_NOTE_TRIGGER) /*  dis 0x365710-0x365718 (filt_usertouch) */

struct shmkq_timespec {
    long long sec;
    long long nsec;
};
/* struct kevent_copyops (dis 0x3618c4-0x3618d2: {arg, k_copyout, k_copyin}; kqueue_scan reads only [ops] and [ops+8]: 0x364734, 0x364762, 0x364af2-0x364b1b) */
struct shmkq_ops {
    ps5_u64 arg;
    ps5_u64 k_copyout;
    ps5_u64 k_copyin;
};
/* kevent_copyout (0x361e50) copies to [arg+0x18] (the eventlist of the syscall's argument record) with copyout; copyout refuses a destination above 0x800000000000 with
 * EFAULT before touching memory (dis 0x28e443-0x28e455, 0x28e4b0-0x28e4c7) and kevent_copyout then returns that error (0x361e91-0x361ea1). */
#define COPYOUT_DST_OFF ps5_fw(PS5_FW_PS5_OFF_COPYOUT_DST_OFF)
#define KERNEL_ONLY_ADDR ps5_fw(PS5_FW_PS5_CONST_KERNEL_ONLY_ADDR)

#define SET_RAW(f) raw.f = r->f
#define SET_RAW_TO(f) r->f = raw.f

void ps5_ad_shmkq_bind_raw(const struct ps5_shmkq_raw *r)
{
    SET_RAW(ftruncate);
    SET_RAW(shm_open_body);
    SET_RAW(kqueue_body);
    SET_RAW(kqueue_register);
    SET_RAW(kqueue_scan);
    SET_RAW(fget);
    SET_RAW(fdrop);
    SET_RAW(close);
    SET_RAW(mtx_lock);
    SET_RAW(mtx_unlock);
    SET_RAW(wakeup);
    SET_RAW(kevent_copyout);
    SET_RAW(thunk_lo);
    SET_RAW(thunk_n);
}

void ps5_ad_shmkq_raw_get(struct ps5_shmkq_raw *r)
{
    SET_RAW_TO(ftruncate);
    SET_RAW_TO(shm_open_body);
    SET_RAW_TO(kqueue_body);
    SET_RAW_TO(kqueue_register);
    SET_RAW_TO(kqueue_scan);
    SET_RAW_TO(fget);
    SET_RAW_TO(fdrop);
    SET_RAW_TO(close);
    SET_RAW_TO(mtx_lock);
    SET_RAW_TO(mtx_unlock);
    SET_RAW_TO(wakeup);
    SET_RAW_TO(kevent_copyout);
    SET_RAW_TO(thunk_lo);
    SET_RAW_TO(thunk_n);
}

void ps5_ad_shmkq_bind(const struct ps5_bases *b)
{
    struct ps5_shmkq_raw r;

    r.ftruncate = (int (*)(void *, int, long long))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_FTRUNCATE, b));
    r.shm_open_body = (int (*)(void *, const ps5_u64 *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_SHM_OPEN_BODY, b));
    r.kqueue_body = (int (*)(void *, const ps5_u64 *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_KQUEUE_BODY, b));
    r.kqueue_register = (int (*)(void *, void *, void *, int))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_KQUEUE_REGISTER, b));
    r.kqueue_scan = (int (*)(void *, int, void *, const void *, void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_KQUEUE_SCAN, b));
    r.fget = (int (*)(void *, int, void **, int))(ps5_fw_text(PS5_FW_KIMPORTS_FGET, b));
    r.fdrop = (int (*)(void *, void *))(ps5_fw_text(PS5_FW_KIMPORTS_FDROP, b));
    r.close = (int (*)(void *, int))(ps5_fw_text(PS5_FW_KIMPORTS_KERN_CLOSE, b));
    r.mtx_lock = (void (*)(void *, int, const char *, int))(ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, b));
    r.mtx_unlock = (void (*)(void *, int, const char *, int))(ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, b));
    r.wakeup = (void (*)(void *))(ps5_fw_text(PS5_FW_KIMPORTS_WAKEUP, b));
    r.kevent_copyout = ps5_fw_text(PS5_FW_PS5_FUNC_SHMKQ_THUNK_KEVENT_COPYOUT, b);
    r.thunk_lo = ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, b);
    r.thunk_n = ps5_fw(PS5_FW_PS5_CONST_UPCALL_THUNKS);
    r.pad = 0;
    ps5_ad_shmkq_bind_raw(&r);
}

void ps5_ad_shmkq_install(struct lkl_kimports *imp)
{
    U64(imp->kern_ftruncate) = (ps5_u64)ps5_ki_kern_ftruncate;
    U64(imp->shm_create) = (ps5_u64)ps5_ki_shm_create;
    U64(imp->shm_file_info) = (ps5_u64)ps5_ki_shm_file_info;
    U64(imp->kq_op) = (ps5_u64)ps5_ki_kq_op;
    /* shm_map / shm_unmap: no Sony entry, left NULL on purpose (see the header). */
}

void ps5_ad_shmkq_stats(struct ps5_shmkq_stats *out)
{
    PS5_STATS_READ(out, stats);
}

static void zero(void *p, unsigned n)
{
    volatile ps5_u64 *q = (volatile ps5_u64 *)p;

    for (n /= 8; n != 0; n--)
        *q++ = 0;
}

static ps5_u64 retval_get(void *td)
{
    return *(volatile ps5_u64 *)((char *)td + TD_RETVAL0);
}

static void retval_set(void *td, ps5_u64 v)
{
    *(volatile ps5_u64 *)((char *)td + TD_RETVAL0) = v;
}

/* ---- kern_ftruncate: the same shape at another address ---- */

/* 0x514330(td, fd, length): `esi` is the descriptor (dis 0x51434b mov r15d, esi), `rdx` the length (0x514348 mov r14, rdx); the syscall body 0x514480 is
 * `esi = [args]; rdx = [args+8]; jmp 0x514330` (dis 0x514484-0x51448d).  Negative length -> EINVAL (0x514374-0x514377 -> 0x5143e5), a file without FWRITE -> EINVAL
 * (0x5143c6), otherwise fo_truncate (f_ops+0x10, 0x514403-0x51442f; for a shared-memory object that is shm_dotruncate 0x8184c0 via 0x817a40). */
int ps5_ki_kern_ftruncate(void *td, int fd, long long length)
{
    return raw.ftruncate(td, fd, length);
}

/* ---- shm_create: shm_open(SHM_ANON, O_RDWR, 0600) through the syscall body ---- */

/* kern_shm_open is inlined into the Sony syscall body (the image has one reference to shm_ops, 0x818fd5, inside it).  The body takes (td, args *) with 8-byte slots
 * {path, flags, mode}; SHM_ANON (path == 1, 0x818f3b) with write access skips every name lookup (0x818f9e-0x819001), allocates the shmfd (0x818a40), finit(fp, 3, DTYPE_SHM, ..)
 * (0x818fe3), stores the descriptor in td+0x408 (0x818ff1), drops its own reference and returns 0. */
int ps5_ki_shm_create(void *td, int *fdp)
{
    ps5_u64 args[3];
    int e;

    if (fdp == 0)
        return E_INVAL;
    args[0] = SHM_ANON_PATH;
    args[1] = O_RDWR_FLAG;
    args[2] = SHM_MODE_0600;
    retval_set(td, 0);
    e = raw.shm_open_body(td, args);
    if (e == 0)
        *fdp = (int)(long long)retval_get(td);
    return e;
}

/* ---- shm_file_info: pure reads, no Sony entry ---- */

int ps5_ki_shm_file_info(void *fp, unsigned long long *size, unsigned int *flags)
{
    char *f = fp;
    char *shmfd;

    if (fp == 0 || size == 0 || flags == 0)
        return E_INVAL;
    if (*(volatile ps5_u16 *)(f + FILE_TYPE) != DTYPE_SHM)
        return E_INVAL;
    shmfd = *(char *volatile *)(f + FILE_DATA);
    if (shmfd == 0)
        return E_INVAL;
    *size = *(volatile ps5_u64 *)(shmfd + SHMFD_SIZE);
    *flags = (*(volatile ps5_u32 *)(f + FILE_FLAG) & FWRITE) != 0 ? 1u : 0u;
    return 0;
}

/* ---- kq_op ---- */

/* The kqueue descriptor -> struct kqueue, the acquire of the Sony kevent body (dis 0x361ac1-0x361b52): lookup, f_type == DTYPE_KQUEUE and f_data non-NULL else EBADF,
 * lock, KQ_CLOSING -> unlock + EBADF, ++kq_refcnt, unlock.  The lookup is the bound fget (mode 0): the body's own lookup 0x747b90 takes a rights record that no lookup reads. */
static int kq_acquire(void *td, int kqfd, void **fpp, char **kqp)
{
    void *fp = 0;
    char *kq;
    int e;

    e = raw.fget(td, kqfd, &fp, 0);
    if (e != 0)
        return e;
    kq = 0;
    if (*(volatile ps5_u16 *)((char *)fp + FILE_TYPE) == DTYPE_KQUEUE)
        kq = *(char *volatile *)((char *)fp + FILE_DATA);
    if (kq == 0) {
        (void)raw.fdrop(fp, td);
        return E_BADF;
    }
    raw.mtx_lock(kq + KQ_LOCK, 0, 0, 0);
    if ((*(volatile ps5_u32 *)(kq + KQ_STATE) & KQ_CLOSING) != 0) {
        raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);
        (void)raw.fdrop(fp, td);
        return E_BADF;
    }
    *(volatile int *)(kq + KQ_REFCNT) += 1;
    raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);
    *fpp = fp;
    *kqp = kq;
    return 0;
}

/* The release (dis 0x361d36-0x361d9f): lock, --kq_refcnt, wakeup(&kq_refcnt) under the lock when it reaches 1, unlock, drop the file. */
static void kq_release(void *td, void *fp, char *kq)
{
    int r;

    raw.mtx_lock(kq + KQ_LOCK, 0, 0, 0);
    r = *(volatile int *)(kq + KQ_REFCNT) - 1;
    *(volatile int *)(kq + KQ_REFCNT) = r;
    if (r == 1)
        raw.wakeup(kq + KQ_REFCNT);
    raw.mtx_unlock(kq + KQ_LOCK, 0, 0, 0);
    (void)raw.fdrop(fp, td);
}

/* One kevent change, registered the way the Sony kevent body registers each change (dis 0x361c4e-0x361c85): kqueue_register(kq, kev, td, 1) with the kernel record;
 * a non-zero result with no event room is the errno itself (0x361c87-0x361cdf).  Returns 0 or a positive errno. */
static int kq_change(void *td, int kqfd, ps5_u64 ident, short filter, ps5_u16 flags, ps5_u32 fflags, void *udata)
{
    ps5_u8 kev[ps5_fw(PS5_FW_PS5_SIZE_KEVENT)] __attribute__((aligned(8)));
    void *fp = 0;
    char *kq = 0;
    int e;

    zero(kev, (unsigned)ps5_fw(PS5_FW_PS5_SIZE_KEVENT));
    KEVENT_FIELD(ps5_u64, kev, PS5_FW_PS5_OFF_KEVENT_IDENT) = ident;
    KEVENT_FIELD(short, kev, PS5_FW_PS5_OFF_KEVENT_FILTER) = filter;
    KEVENT_FIELD(ps5_u16, kev, PS5_FW_PS5_OFF_KEVENT_FLAGS) = flags;
    KEVENT_FIELD(ps5_u32, kev, PS5_FW_PS5_OFF_KEVENT_FFLAGS) = fflags;
    KEVENT_FIELD(ps5_u64, kev, PS5_FW_PS5_OFF_KEVENT_UDATA) = (ps5_u64)udata;
    e = kq_acquire(td, kqfd, &fp, &kq);
    if (e != 0)
        return e;
    e = raw.kqueue_register(kq, kev, td, 1);
    kq_release(td, fp, kq);
    return e;
}

static int kq_neg(int e)
{
    return e < 0 ? -E_INTR : -e;               /* ERESTART (-1) / EJUSTRETURN (-2, dis 0x364a50) are an interruption: the core retries */
}

static int kq_wait(void *td, int kqfd, struct lkl_kq_event *ready, int nready, int timeout_ms)
{
    ps5_u8 keva[KQ_NEVENTS * ps5_fw(PS5_FW_PS5_SIZE_KEVENT)] __attribute__((aligned(8)));
    ps5_u64 arg[6];
    struct shmkq_ops ops;
    struct shmkq_timespec ts = { 0, 0 };
    void *fp = 0;
    char *kq = 0;
    int maxev = nready < KQ_MAXEV ? nready : KQ_MAXEV;
    int e, rc, n, i, stored = 0;

    ps5_u64 d, rot;

    if (ready == 0 || nready <= 0)
        return -E_INVAL;
    /* kqueue_scan range-checks k_copyout against the thunk table before calling it (dis 0x364af9-0x364b15): a pointer outside is `ud2`.  The bound thunk must lie in it. */
    d = raw.kevent_copyout - raw.thunk_lo;
    rot = (d >> 3) | (d << 61);
    if (rot >= (ps5_u64)raw.thunk_n) {
        PS5_STAT_INC(stats.refused);
        lkl_printf("ps5: shmkq kq_op wait refused: k_copyout %llx is not a thunk of the table\n", raw.kevent_copyout);
        return -PS5_SHMKQ_ENOSYS;
    }
    zero(keva, (unsigned)(KQ_NEVENTS * ps5_fw(PS5_FW_PS5_SIZE_KEVENT)));
    zero(arg, sizeof(arg));
    arg[COPYOUT_DST_OFF / 8] = KERNEL_ONLY_ADDR;
    ops.arg = (ps5_u64)arg;
    ops.k_copyout = raw.kevent_copyout;
    ops.k_copyin = 0;
    if (timeout_ms >= 0) {
        ts.sec = timeout_ms / 1000;
        ts.nsec = (long long)(timeout_ms % 1000) * 1000000ll;
    }
    e = kq_acquire(td, kqfd, &fp, &kq);
    if (e != 0)
        return -e;
    retval_set(td, 0);
    rc = raw.kqueue_scan(kq, maxev, &ops, timeout_ms >= 0 ? (const void *)&ts : (const void *)0, keva, td);
    n = (int)(long long)retval_get(td);
    kq_release(td, fp, kq);
    if (rc != 0 && rc != E_FAULT)
        return kq_neg(rc);
    if (rc == E_FAULT)
        PS5_STAT_INC(stats.harvest_efault);
    /* The scan collected n events in keva and handed them to kevent_copyout, which failed before copying (the destination lies above the user range); the staging array is
     * untouched by that failure.  Anything that does not fit that picture is refused: the events (if any) are gone and the core is told so. */
    if (n < 0 || n > maxev || (rc == E_FAULT && n == 0)) {
        PS5_STAT_INC(stats.refused);
        lkl_printf("ps5: shmkq kq_op wait refused: scan rc %d count %d of %d\n", rc, n, maxev);
        return -PS5_SHMKQ_EIO;
    }
    for (i = 0; i < n; i++) {
        if (KEVENT_FIELD(short, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FILTER) == 0) {
            PS5_STAT_INC(stats.refused);
            lkl_printf("ps5: shmkq kq_op wait refused: staging slot %d empty (count %d)\n", i, n);
            return -PS5_SHMKQ_EIO;
        }
    }
    for (i = 0; i < n; i++) {
        if (KEVENT_FIELD(short, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FILTER) == EVFILT_USER_V)
            continue;                           /* the wake-up: consumed, counts for nothing */
        ready[stored].udata = (void *)KEVENT_FIELD(ps5_u64, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_UDATA);
        ready[stored].data = KEVENT_FIELD(long long, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_DATA);
        ready[stored].flags = ((KEVENT_FIELD(ps5_u16, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FLAGS) & EV_EOF_V) != 0 ? LKL_KQ_EV_EOF : 0u) | ((KEVENT_FIELD(ps5_u16, keva + i * ps5_fw(PS5_FW_PS5_SIZE_KEVENT), PS5_FW_PS5_OFF_KEVENT_FLAGS) & EV_ERROR_V) != 0 ? LKL_KQ_EV_ERROR : 0u);
        ready[stored].pad = 0;
        stored++;
    }
    return stored;
}

/* LKL_KQ_CREATE: the syscall body 0x3612b0 (kern_kqueue inlined; it never reads its args record), the descriptor lands in td+0x408 (0x3614fe), then the EVFILT_USER wake-up
 * knote (ident 1, EV_ADD|EV_CLEAR) like the native thunk; a failed registration closes the new descriptor. */
static int kq_create(void *td)
{
    ps5_u64 args[2];
    int e, kq;

    args[0] = 0;
    args[1] = 0;
    retval_set(td, 0);
    e = raw.kqueue_body(td, args);
    if (e != 0)
        return -e;
    kq = (int)(long long)retval_get(td);
    e = kq_change(td, kq, LKL_KQ_WAKE_IDENT, EVFILT_USER_V, EV_ADD_V | EV_CLEAR_V, 0, 0);
    if (e != 0) {
        (void)raw.close(td, kq);
        return -e;
    }
    return kq;
}

static int kq_op_inner(void *td, int op, int kqfd, int fd, void *udata, struct lkl_kq_event *ready, int nready, int timeout_ms)
{
    int e;

    switch (op) {
    case LKL_KQ_CREATE:
        return kq_create(td);
    case LKL_KQ_ADD_READ_ONESHOT:
        e = kq_change(td, kqfd, (ps5_u64)(long long)fd, EVFILT_READ_V, EV_ADD_V | EV_ONESHOT_V, 0, udata);
        return -e;
    case LKL_KQ_ADD_WRITE_ONESHOT:
        e = kq_change(td, kqfd, (ps5_u64)(long long)fd, EVFILT_WRITE_V, EV_ADD_V | EV_ONESHOT_V, 0, udata);
        return -e;
    case LKL_KQ_DEL:
        e = kq_change(td, kqfd, (ps5_u64)(long long)fd, EVFILT_READ_V, EV_DELETE_V, 0, 0);
        return e == E_NOENT ? 0 : -e;
    case LKL_KQ_DEL_WRITE:
        e = kq_change(td, kqfd, (ps5_u64)(long long)fd, EVFILT_WRITE_V, EV_DELETE_V, 0, 0);
        return e == E_NOENT ? 0 : -e;
    case LKL_KQ_WAIT:
        return kq_wait(td, kqfd, ready, nready, timeout_ms);
    case LKL_KQ_WAKE:
        e = kq_change(td, kqfd, LKL_KQ_WAKE_IDENT, EVFILT_USER_V, 0, NOTE_TRIGGER_V, 0);
        return -e;
    default:
        return -E_INVAL;
    }
}

/* KQ1: counters around every kqueue entry (relaxed adds; the wait is timed with rdtsc, the PS5 TSC runs at 1.599 GHz). */
static struct ps5_kq_stats kqs;

void ps5_ad_shmkq_kq_stats(struct ps5_kq_stats *out)
{
    unsigned i;

    for (i = 0; i < PS5_KQ_OPS; i++)
        out->ops[i] = __atomic_load_n(&kqs.ops[i], __ATOMIC_RELAXED);
    for (i = 0; i < PS5_KQ_ERRS; i++)
        out->errs[i] = __atomic_load_n(&kqs.errs[i], __ATOMIC_RELAXED);
    out->events = __atomic_load_n(&kqs.events, __ATOMIC_RELAXED);
    out->wait_empty = __atomic_load_n(&kqs.wait_empty, __ATOMIC_RELAXED);
    out->wait_cycles = __atomic_load_n(&kqs.wait_cycles, __ATOMIC_RELAXED);
    out->wait_max_cycles = __atomic_load_n(&kqs.wait_max_cycles, __ATOMIC_RELAXED);
}

static unsigned kq_err_class(int err)
{
    switch (err) {
    case E_INTR: return PS5_KQ_ERR_INTR;
    case E_BADF: return PS5_KQ_ERR_BADF;
    case E_INVAL: return PS5_KQ_ERR_INVAL;
    case E_NOENT: return PS5_KQ_ERR_NOENT;
    case E_FAULT: return PS5_KQ_ERR_FAULT;
    case PS5_SHMKQ_EIO: return PS5_KQ_ERR_IO;
    default: return PS5_KQ_ERR_OTHER;
    }
}

int ps5_ki_kq_op(void *td, int op, int kqfd, int fd, void *udata, struct lkl_kq_event *ready, int nready, int timeout_ms)
{
    ps5_u64 t0 = op == LKL_KQ_WAIT ? __builtin_ia32_rdtsc() : 0;
    int r = kq_op_inner(td, op, kqfd, fd, udata, ready, nready, timeout_ms);

    __atomic_fetch_add(&kqs.ops[(unsigned)op < PS5_KQ_OPS ? (unsigned)op : 0], 1, __ATOMIC_RELAXED);
    if (op == LKL_KQ_WAIT) {
        ps5_u64 dt = __builtin_ia32_rdtsc() - t0, m = __atomic_load_n(&kqs.wait_max_cycles, __ATOMIC_RELAXED);

        __atomic_fetch_add(&kqs.wait_cycles, dt, __ATOMIC_RELAXED);
        while (dt > m && !__atomic_compare_exchange_n(&kqs.wait_max_cycles, &m, dt, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            ;
        if (r > 0)
            __atomic_fetch_add(&kqs.events, (ps5_u64)r, __ATOMIC_RELAXED);
        else if (r == 0)
            __atomic_fetch_add(&kqs.wait_empty, 1, __ATOMIC_RELAXED);
    }
    if (r < 0)
        __atomic_fetch_add(&kqs.errs[kq_err_class(-r)], 1, __ATOMIC_RELAXED);
    return r;
}
