/*
 * ps5_netprobe.c - see ps5_netprobe.h and docs/ps5_ad/netprobe.md.  Position independent, no libc, no static initialiser that needs a relocation, small stack (the state is bss).
 *
 * Everything is reached through the installed import table `lki` (the adapters exactly as core/bridge, core/dev and core/net call them) and the kabi `kab`; no raw Sony entry is called.
 * The only direct memory reads are the three the Sony `fget` performs itself (td -> proc -> p_fd -> file table) to read the descriptor flag byte, and the thread's own pending-signal word.
 * The call shapes copy the core: bridge.c (socketpair + SO_NOSIGPIPE, rights_control, op_send, op_recv, rights_collect), window.c (shm_create + fget + shm_file_info + shm_map), dev_gpu.c /
 * dev_snd.c (kq_op).  Release rules: a close is never retried (a second kern_close could hit a descriptor another thread has re-used), a drop is never retried and its result is not judged
 * (the core ignores it: _fdrop may return the destructor's error for the LAST reference, the file is gone either way), an exact shm_unmap is retried once (the adapter answers EINVAL for an entry that is gone).
 */
#include "ps5_netprobe.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include <stddef.h>

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

/* ---- FreeBSD constants the core uses (core/bridge/bridge.c, core/net/net_xlate.h); every value is a FreeBSD ABI value, identical on the Sony 11 base ---- */
#define NP_AF_UNIX ps5_fw(PS5_FW_PS5_CONST_AF_UNIX_DOMAIN)
#define NP_SOCK_STREAM   1
#define NP_SOCK_NONBLOCK ps5_fw(PS5_FW_PS5_CONST_SOCK_NONBLOCK_BIT)
#define NP_SOCK_CLOEXEC ps5_fw(PS5_FW_PS5_CONST_SOCK_CLOEXEC_BIT)
#define NP_SOL_SOCKET    0xffff
#define NP_SO_NOSIGPIPE ps5_fw(PS5_FW_PS5_CONST_SO_NOSIGPIPE_BIT)
#define NP_MSG_DONTWAIT  0x00000080
#define NP_MSG_NOSIGNAL ps5_fw(PS5_FW_PS5_CONST_MSG_NOSIGNAL_BIT)
#define NP_M_WAITOK ps5_fw(PS5_FW_PS5_CONST_M_WAITOK)
#define NP_MT_CONTROL    14
#define NP_SCM_RIGHTS    1
#define NP_SIGPIPE ps5_fw(PS5_FW_PS5_CONST_SIGPIPE_NO)
#define NP_EBUSY         16
#define NP_EINVAL        22
#define NP_EPIPE         32
#define NP_UIO_READ      0
#define NP_UIO_WRITE     1

/* ---- Sony 10.60 descriptor table, as `fget` 0x749750 reads it (dis 0x749768-0x74979c) and `finstall` 0x748140 stores the close-on-exec byte (dis 0x7481eb-0x748210) ---- */
#define NP_PROC_P_FD ps5_fw(PS5_FW_PS5_OFF_NP_PROC_P_FD) /*  proc -> filedesc: `mov r13,[rax+0x48]` with rax = [td+8] */
#define NP_FDT_STRIDE ps5_fw(PS5_FW_PS5_SIZE_NP_FDT_STRIDE) /*  entry size: `lea r12,[rcx+rcx*2]; shl r12,4` */
#define NP_FDT_FLAGS ps5_fw(PS5_FW_PS5_OFF_FILEDESC_TABLE_FLAGS) /*  byte at fdt + fd * 0x30 + 0x30: `mov byte [rdx+rax+0x30], r15b` = (flags >> 20) & 1 (O_CLOEXEC) */

/* ---- the object and the buffers ---- */
#define NP_PAGE ps5_fw(PS5_FW_PS5_CONST_VM_PAGE_SIZE)
#define NP_OBJ           (16 * NP_PAGE)          /* 256 KiB */
#define NP_OBJ_SHRUNK    (8 * NP_PAGE)           /* 128 KiB */
#define NP_WORDS         (NP_PAGE / 8)
#define NP_MAXFD         4u
#define NP_KQ_COOKIE     0x5a17ul
#define NP_UP_COOKIE     0x7e57c0deul
#define NP_WAKE_MAX_MS   500                     /* the EVFILT_USER wake must end a 1000 ms wait long before the timeout */

struct np_iovec { void *base; unsigned long len; };
struct np_msghdr {                               /* FreeBSD amd64 msghdr (core/bridge/bridge.c fb_msghdr) */
    void *name;
    unsigned namelen, pad0;
    struct np_iovec *iov;
    int iovlen, pad1;
    void *control;
    unsigned controllen;
    int flags;
};
_Static_assert(sizeof(struct np_msghdr) == 48 && sizeof(struct np_iovec) == 16, "amd64 msghdr / iovec");

static struct {
    lkl_u32 chk;                                 /* ordinal of the check line in the current step */
    /* step 1 */
    int s1_fd;
    void *s1_fp;
    void *s1_map[2];
    /* step 2 */
    int s2_fd[2];
    /* step 3 */
    int s3_pair[2], s3_obj, s3_rfd[NP_MAXFD];
    void *s3_fps, *s3_fpb, *s3_fpr, *s3_ctl, *s3_recv;
    /* step 4 */
    int s4_pair[2], s4_kq;
    /* step 5 */
    int s5_pair[2], s5_armed;
    void *s5_fp, *s5_so;
    volatile lkl_u32 up_calls, up_wait;
    void *volatile up_so, *volatile up_arg;
} np;

static lkl_u32 fail(lkl_u32 code, lkl_u32 chk, lkl_u32 detail)
{
    return code | ((chk & 0xff) << 8) | ((detail & 0xffff) << 16);
}

/* One ring line per check: `ps5: netprobe <n> <name> ok|FAIL <detail>`.  The caller's format starts with a space (or is just "\n") and ends in "\n". */
#define OKL(n, name, ...)  do { np.chk++; lkl_printf("ps5: netprobe " #n " " name " ok" __VA_ARGS__); } while (0)
#define BAD(n, code, name, detail, ...) ({ np.chk++; lkl_printf("ps5: netprobe " #n " " name " FAIL" __VA_ARGS__); fail(code, np.chk, (lkl_u32)(detail)); })

/* ---- small helpers ---- */
static long retval0(void *td)
{
    return *(const volatile long *)((const lkl_u8 *)td + kab->thread_td_retval);
}

static void uio_init(lkl_u8 *uiob, struct np_iovec *iov, unsigned long len, int rw, void *td)
{
    lkl_zero(uiob, ps5_fw(PS5_FW_KABI_SIZE_UIO));
    *(void **)(uiob + kab->uio_uio_iov) = iov;
    *(int *)(uiob + kab->uio_uio_iovcnt) = 1;
    *(long long *)(uiob + kab->uio_uio_offset) = 0;
    *(long *)(uiob + kab->uio_uio_resid) = (long)len;
    *(int *)(uiob + kab->uio_uio_segflg) = (int)kab->k_UIO_SYSSPACE;
    *(int *)(uiob + kab->uio_uio_rw) = rw;
    *(void **)(uiob + kab->uio_uio_td) = td;
}

/* kern_writev / kern_readv of one kernel buffer; *resid = bytes NOT transferred */
static int io_write(void *td, int fd, const void *buf, unsigned long len, long *resid)
{
    lkl_u8 uiob[ps5_fw(PS5_FW_KABI_SIZE_UIO)] __attribute__((aligned(8)));
    struct np_iovec iov = { (void *)buf, len };
    int e;

    uio_init(uiob, &iov, len, NP_UIO_WRITE, td);
    e = lki->kern_writev(td, fd, uiob);
    *resid = *(long *)(uiob + kab->uio_uio_resid);
    return e;
}

static int io_read(void *td, int fd, void *buf, unsigned long len, long *resid)
{
    lkl_u8 uiob[ps5_fw(PS5_FW_KABI_SIZE_UIO)] __attribute__((aligned(8)));
    struct np_iovec iov = { buf, len };
    int e;

    uio_init(uiob, &iov, len, NP_UIO_READ, td);
    e = lki->kern_readv(td, fd, uiob);
    *resid = *(long *)(uiob + kab->uio_uio_resid);
    return e;
}

/* kern_socketpair exactly as bridge.c op_relay_open calls it.  1 = a usable pair in fds[]; 0 = *e holds the errno.  An inconsistent "success" (a negative or equal descriptor) keeps the
 * valid descriptors in fds[] so the release closes them. */
static int new_pair(void *td, int *fds, int *e)
{
    int rsv[2] = { -1, -1 };

    *e = lki->kern_socketpair(td, NP_AF_UNIX, NP_SOCK_STREAM | NP_SOCK_NONBLOCK | NP_SOCK_CLOEXEC, 0, rsv);
    if (*e != 0)
        return 0;
    fds[0] = rsv[0];
    fds[1] = rsv[1] != rsv[0] ? rsv[1] : -1;
    if (rsv[0] < 0 || rsv[1] < 0 || rsv[0] == rsv[1]) {
        *e = NP_EINVAL;
        return 0;
    }
    return 1;
}

static lkl_s64 now_ms(void)
{
    struct { lkl_s64 sec, nsec; } ts = { 0, 0 };

    lki->nanouptime(&ts);
    return ts.sec * 1000 + ts.nsec / 1000000;
}

/* ---- releases: each is idempotent and safe to call on a half-built step ---- */
static int rel_close(void *td, int *fd)
{
    const int f = *fd;

    if (f < 0)
        return 0;
    *fd = -1;                                    /* never retried: see the header comment */
    return lki->kern_close(td, f);
}

static void rel_drop(void *td, void **fp)
{
    void *p = *fp;

    if (p == NULL)
        return;
    *fp = NULL;
    (void)lki->fdrop(p, td);
}


/* ================================================================ step 0: imports ================================================================ */
static const char *missing_import(void)
{
    if (!lki->shm_create) return "shm_create";
    if (!lki->shm_file_info) return "shm_file_info";
    if (!lki->kern_ftruncate) return "kern_ftruncate";
    if (!lki->shm_map) return "shm_map";
    if (!lki->shm_unmap) return "shm_unmap";
    if (!lki->fget) return "fget";
    if (!lki->fdrop) return "fdrop";
    if (!lki->kern_close) return "kern_close";
    if (!lki->kern_socketpair) return "kern_socketpair";
    if (!lki->kern_setsockopt) return "kern_setsockopt";
    if (!lki->kern_writev) return "kern_writev";
    if (!lki->kern_readv) return "kern_readv";
    if (!lki->m_get2) return "m_get2";
    if (!lki->m_freem) return "m_freem";
    if (!lki->kern_sendit) return "kern_sendit";
    if (!lki->soreceive) return "soreceive";
    if (!lki->kq_op) return "kq_op";
    if (!lki->soupcall_set) return "soupcall_set";
    if (!lki->soupcall_clear) return "soupcall_clear";
    if (!lki->nanouptime) return "nanouptime";
    if (kab->thread_td_proc == LKL_KABI_ABSENT) return "kabi.td_proc";
    if (kab->thread_td_retval == LKL_KABI_ABSENT) return "kabi.td_retval";
    if (kab->file_f_data == LKL_KABI_ABSENT) return "kabi.f_data";
    if (kab->mbuf_m_next == LKL_KABI_ABSENT || kab->mbuf_m_data == LKL_KABI_ABSENT || kab->mbuf_m_len == LKL_KABI_ABSENT) return "kabi.mbuf";
    if (kab->uio_uio_iov == LKL_KABI_ABSENT || kab->uio_uio_iovcnt == LKL_KABI_ABSENT || kab->uio_uio_offset == LKL_KABI_ABSENT || kab->uio_uio_resid == LKL_KABI_ABSENT ||
        kab->uio_uio_segflg == LKL_KABI_ABSENT || kab->uio_uio_rw == LKL_KABI_ABSENT || kab->uio_uio_td == LKL_KABI_ABSENT) return "kabi.uio";
    if (kab->sizeof_uio > ps5_fw(PS5_FW_KABI_SIZE_UIO)) return "kabi.sizeof_uio";
    return NULL;
}

static lkl_u32 step_imports(void)
{
    const char *m;

    np.chk = 0;
    m = missing_import();
    if (m != NULL)
        return BAD(0, PS5_NETPROBE_IMPORTS, "imports", 1, " missing=%s\n", m);
    OKL(0, "imports", " n=20\n");
    return 0;
}

/* ================================================================ step 1: shm ================================================================ */
static lkl_u64 pat(lkl_u32 page, lkl_u32 word)
{
    return ((lkl_u64)(page + 1) * 0x0101010101010101ull) ^ ((lkl_u64)word * 0x9e3779b97f4a7c15ull) ^ 0x5a17c0de5a17c0deull;
}

static void pat_fill(volatile lkl_u64 *m)
{
    lkl_u32 p, w;

    for (p = 0; p < NP_OBJ / NP_PAGE; p++)
        for (w = 0; w < NP_WORDS; w++)
            m[(lkl_u64)p * NP_WORDS + w] = pat(p, w);
}

/* 0 = every word matches, else the index of the first bad word + 1 */
static lkl_u64 pat_check(const volatile lkl_u64 *m)
{
    lkl_u32 p, w;

    for (p = 0; p < NP_OBJ / NP_PAGE; p++)
        for (w = 0; w < NP_WORDS; w++)
            if (m[(lkl_u64)p * NP_WORDS + w] != pat(p, w))
                return (lkl_u64)p * NP_WORDS + w + 1;
    return 0;
}

static int shm_size_now(lkl_u64 *size, lkl_u32 *flags)
{
    *size = ~0ull;
    *flags = 0;
    return lki->shm_file_info(np.s1_fp, size, flags);
}

static lkl_u32 s1_body(void *td)
{
    lkl_u64 size, bad;
    lkl_u32 flags;
    int e;
    void *mem = NULL;

    e = lki->shm_create(td, &np.s1_fd);
    if (e != 0 || np.s1_fd < 0) {
        if (e != 0)
            np.s1_fd = -1;
        return BAD(1, PS5_NETPROBE_SHM, "shm.create", e ? e : 1, " rc=%d fd=%d\n", e, np.s1_fd);
    }
    OKL(1, "shm.create", " fd=%d\n", np.s1_fd);
    e = lki->fget(td, np.s1_fd, NULL, &np.s1_fp);
    if (e != 0 || np.s1_fp == NULL) {
        if (e != 0)
            np.s1_fp = NULL;
        return BAD(1, PS5_NETPROBE_SHM, "shm.fget", e ? e : 1, " rc=%d\n", e);
    }
    OKL(1, "shm.fget", "\n");
    e = shm_size_now(&size, &flags);
    if (e != 0 || size != 0 || (flags & 1u) == 0)
        return BAD(1, PS5_NETPROBE_SHM, "shm.info0", e ? e : 1, " rc=%d size=%llu flags=%u\n", e, size, flags);
    OKL(1, "shm.info0", " size=0 flags=%u\n", flags);
    e = lki->kern_ftruncate(td, np.s1_fd, (lkl_s64)NP_OBJ);
    if (e != 0)
        return BAD(1, PS5_NETPROBE_SHM, "shm.truncate", e, " rc=%d len=%llu\n", e, (lkl_u64)NP_OBJ);
    OKL(1, "shm.truncate", " len=%llu\n", (lkl_u64)NP_OBJ);
    e = shm_size_now(&size, &flags);
    if (e != 0 || size != NP_OBJ)
        return BAD(1, PS5_NETPROBE_SHM, "shm.info", e ? e : 1, " rc=%d size=%llu\n", e, size);
    OKL(1, "shm.info", " size=%llu\n", size);
    e = lki->shm_map(np.s1_fp, NP_OBJ, 0, &mem);
    if (e != 0 || mem == NULL) {
        return BAD(1, PS5_NETPROBE_SHM, "shm.map", e ? e : 1, " rc=%d\n", e);
    }
    np.s1_map[0] = mem;
    OKL(1, "shm.map", " len=%llu\n", (lkl_u64)NP_OBJ);
    mem = NULL;
    e = lki->shm_map(np.s1_fp, NP_OBJ, 0, &mem);
    if (e == 0 && mem != NULL)
        np.s1_map[1] = mem;                    /* a window the kernel handed out is released whatever the checks say */
    if (e != 0 || mem == NULL || mem == np.s1_map[0])
        return BAD(1, PS5_NETPROBE_SHM, "shm.map2", e ? e : 2, " rc=%d same=%d\n", e, mem == np.s1_map[0]);

    OKL(1, "shm.map2", " distinct=1\n");
    pat_fill((volatile lkl_u64 *)np.s1_map[0]);
    bad = pat_check((const volatile lkl_u64 *)np.s1_map[0]);
    if (bad != 0)
        return BAD(1, PS5_NETPROBE_SHM, "shm.pattern", bad / NP_WORDS, " page=%llu word=%llu\n", (bad - 1) / NP_WORDS, (bad - 1) % NP_WORDS);
    OKL(1, "shm.pattern", " pages=16\n");
    bad = pat_check((const volatile lkl_u64 *)np.s1_map[1]);
    if (bad != 0)
        return BAD(1, PS5_NETPROBE_SHM, "shm.coherent", bad / NP_WORDS, " page=%llu word=%llu\n", (bad - 1) / NP_WORDS, (bad - 1) % NP_WORDS);
    OKL(1, "shm.coherent", " pages=16\n");
    e = lki->kern_ftruncate(td, np.s1_fd, (lkl_s64)NP_OBJ_SHRUNK);
    if (e != NP_EBUSY)
        return BAD(1, PS5_NETPROBE_SHM, "shm.shrink_busy", e, " rc=%d want=%d\n", e, NP_EBUSY);
    OKL(1, "shm.shrink_busy", " rc=%d\n", e);
    e = lki->shm_unmap(np.s1_fp, np.s1_map[0], NP_OBJ - NP_PAGE);
    if (e != NP_EINVAL) {
        if (e == 0)
            np.s1_map[0] = NULL;           /* the kernel took the whole entry for a part of it: it is gone */
        return BAD(1, PS5_NETPROBE_SHM, "shm.unmap_part", e, " rc=%d want=%d\n", e, NP_EINVAL);
    }
    OKL(1, "shm.unmap_part", " rc=%d\n", e);
    e = lki->shm_unmap(np.s1_fp, np.s1_map[0], NP_OBJ);
    if (e != 0)
        return BAD(1, PS5_NETPROBE_SHM, "shm.unmap", e, " rc=%d\n", e);
    mem = np.s1_map[0];
    np.s1_map[0] = NULL;
    OKL(1, "shm.unmap", " rc=0\n");
    e = lki->shm_unmap(np.s1_fp, mem, NP_OBJ);
    if (e != NP_EINVAL)
        return BAD(1, PS5_NETPROBE_SHM, "shm.unmap_twice", e, " rc=%d want=%d\n", e, NP_EINVAL);
    OKL(1, "shm.unmap_twice", " rc=%d\n", e);
    e = lki->kern_ftruncate(td, np.s1_fd, (lkl_s64)NP_OBJ_SHRUNK);
    if (e != NP_EBUSY)
        return BAD(1, PS5_NETPROBE_SHM, "shm.shrink_busy2", e, " rc=%d want=%d\n", e, NP_EBUSY);
    OKL(1, "shm.shrink_busy2", " rc=%d\n", e);
    e = lki->shm_unmap(np.s1_fp, np.s1_map[1], NP_OBJ);
    if (e != 0)
        return BAD(1, PS5_NETPROBE_SHM, "shm.unmap2", e, " rc=%d\n", e);
    np.s1_map[1] = NULL;
    OKL(1, "shm.unmap2", " rc=0\n");
    e = lki->kern_ftruncate(td, np.s1_fd, (lkl_s64)NP_OBJ_SHRUNK);
    if (e == 0)
        e = shm_size_now(&size, &flags);
    if (e != 0 || size != NP_OBJ_SHRUNK)
        return BAD(1, PS5_NETPROBE_SHM, "shm.shrink", e ? e : 1, " rc=%d size=%llu\n", e, size);
    OKL(1, "shm.shrink", " size=%llu\n", size);
    return 0;
}

static lkl_u32 s1_release(void *td)
{
    int k, e, eu = 0, ec;

    for (k = 0; k < 2; k++) {
        if (np.s1_map[k] == NULL)
            continue;
        e = lki->shm_unmap(np.s1_fp, np.s1_map[k], NP_OBJ);
        if (e != 0)
            e = lki->shm_unmap(np.s1_fp, np.s1_map[k], NP_OBJ);        /* once more: the adapter answers EINVAL for an entry that is already gone */
        if (e == 0)
            np.s1_map[k] = NULL;
        else
            eu = e;
    }
    if (eu == 0)
        rel_drop(td, &np.s1_fp);               /* a mapping that could not be removed keeps its file reference: the object stays pinned */
    ec = rel_close(td, &np.s1_fd);
    if (eu != 0 || ec != 0)
        return BAD(1, PS5_NETPROBE_SHM, "shm.release", eu ? eu : ec, " unmap=%d close=%d\n", eu, ec);
    OKL(1, "shm.release", "\n");
    return 0;
}

/* ================================================================ step 2: pair ================================================================ */
/* The descriptor flag byte of `fd` in the calling thread's process: 0 / 1, or -1 when the table cannot be read.  Pointers are read exactly as fget does; nothing else is touched. */
static int fd_cloexec(void *td, int fd)
{
    const lkl_u8 *proc, *fdp, *fdt;

    proc = *(const lkl_u8 *const *)((const lkl_u8 *)td + kab->thread_td_proc);
    if (proc == NULL)
        return -1;
    fdp = *(const lkl_u8 *const *)(proc + NP_PROC_P_FD);
    if (fdp == NULL)
        return -1;
    fdt = *(const lkl_u8 *const *)fdp;
    if (fdt == NULL || fd < 0 || (lkl_u32)fd >= *(const lkl_u32 *)fdt)
        return -1;
    return fdt[(lkl_u64)fd * NP_FDT_STRIDE + NP_FDT_FLAGS] & 1;
}

/* SIGPIPE pending on the calling thread (td_siglist word 0, signal n = bit n-1): 0 / 1, or -1 when the kabi has no such field */
static int sigpipe_pending(void *td)
{
    if (kab->thread_td_siglist == LKL_KABI_ABSENT)
        return -1;
    return (int)((__atomic_load_n((const lkl_u32 *)((const lkl_u8 *)td + kab->thread_td_siglist), __ATOMIC_SEQ_CST) >> (NP_SIGPIPE - 1)) & 1u);
}

static lkl_u32 s2_body(void *td)
{
    static const lkl_u8 msg[4] = { 0x4c, 0x4b, 0x4c, 0x31 };
    lkl_u8 buf[8];
    long resid = -1;
    int e, c0, c1, one = 1, k, before, after;

    if (!new_pair(td, np.s2_fd, &e))
        return BAD(2, PS5_NETPROBE_PAIR, "pair.socketpair", e, " rc=%d\n", e);
    OKL(2, "pair.socketpair", " fds=%d,%d\n", np.s2_fd[0], np.s2_fd[1]);
    c0 = fd_cloexec(td, np.s2_fd[0]);
    c1 = fd_cloexec(td, np.s2_fd[1]);
    if (c0 != 1 || c1 != 1)
        return BAD(2, PS5_NETPROBE_PAIR, "pair.cloexec", (c0 < 0 || c1 < 0) ? 0xff : (c0 | (c1 << 1)), " cloexec=%d,%d\n", c0, c1);
    OKL(2, "pair.cloexec", " cloexec=%d,%d\n", c0, c1);
    for (k = 0; k < 2; k++) {
        e = lki->kern_setsockopt(td, np.s2_fd[k], NP_SOL_SOCKET, NP_SO_NOSIGPIPE, &one, (int)kab->k_UIO_SYSSPACE, sizeof(one));
        if (e != 0)
            return BAD(2, PS5_NETPROBE_PAIR, "pair.nosigpipe", e, " rc=%d end=%d\n", e, k);
    }
    OKL(2, "pair.nosigpipe", " both\n");
    e = io_write(td, np.s2_fd[0], msg, sizeof(msg), &resid);
    if (e != 0 || resid != 0)
        return BAD(2, PS5_NETPROBE_PAIR, "pair.write", e ? e : 1, " rc=%d resid=%ld\n", e, resid);
    OKL(2, "pair.write", " n=4\n");
    lkl_zero(buf, sizeof(buf));
    e = io_read(td, np.s2_fd[1], buf, sizeof(msg), &resid);
    if (e != 0 || resid != 0 || !lkl_equal(buf, msg, sizeof(msg)))
        return BAD(2, PS5_NETPROBE_PAIR, "pair.read", e ? e : 1, " rc=%d resid=%ld data=%02x%02x%02x%02x\n", e, resid, buf[0], buf[1], buf[2], buf[3]);
    OKL(2, "pair.read", " n=4\n");
    e = rel_close(td, &np.s2_fd[0]);
    if (e != 0)
        return BAD(2, PS5_NETPROBE_PAIR, "pair.eof", e, " close rc=%d\n", e);
    e = io_read(td, np.s2_fd[1], buf, sizeof(buf), &resid);
    if (e != 0 || resid != (long)sizeof(buf))
        return BAD(2, PS5_NETPROBE_PAIR, "pair.eof", e ? e : 1, " rc=%d resid=%ld\n", e, resid);
    OKL(2, "pair.eof", " n=0\n");
    before = sigpipe_pending(td);
    e = io_write(td, np.s2_fd[1], msg, 1, &resid);
    after = sigpipe_pending(td);
    if (e != NP_EPIPE || (before == 0 && after != 0))
        return BAD(2, PS5_NETPROBE_PAIR, "pair.epipe", e == NP_EPIPE ? 0x100 : e, " rc=%d want=%d sigpipe=%d\n", e, NP_EPIPE, after);
    if (before < 0)
        OKL(2, "pair.epipe", " rc=%d sigpipe=not-checkable\n", e);
    else if (before > 0)
        OKL(2, "pair.epipe", " rc=%d sigpipe=pending-before not-checkable\n", e);
    else
        OKL(2, "pair.epipe", " rc=%d sigpipe=0\n", e);
    return 0;
}

static lkl_u32 s2_release(void *td)
{
    const int e0 = rel_close(td, &np.s2_fd[0]);
    const int e1 = rel_close(td, &np.s2_fd[1]);

    if (e0 != 0 || e1 != 0)
        return BAD(2, PS5_NETPROBE_PAIR, "pair.release", e0 ? e0 : e1, " close=%d,%d\n", e0, e1);
    OKL(2, "pair.release", "\n");
    return 0;
}

/* ================================================================ step 3: rights ================================================================ */
static void copy_out(void *dst, const void *src, unsigned long n)
{
    lkl_copy(dst, src, n);
}

/* A control mbuf carrying SCM_RIGHTS for `fd`; the bound table supplies the Sony cmsghdr layout and CMSG_SPACE. */
static void *rights_control(int fd)
{
    const lkl_u32 space = (lkl_u32)ps5_fw(PS5_FW_PS5_SIZE_CMSGHDR_RIGHTS_SPACE);
    lkl_u32 len = (lkl_u32)ps5_fw(PS5_FW_PS5_SIZE_CMSGHDR_RIGHTS), level = NP_SOL_SOCKET, type = NP_SCM_RIGHTS;
    void *m = lki->m_get2((int)space, NP_M_WAITOK, NP_MT_CONTROL, 0);
    lkl_u8 *d;

    if (m == NULL)
        return NULL;
    d = *(lkl_u8 **)((lkl_u8 *)m + kab->mbuf_m_data);
    if (d == NULL)
        return m;                               /* the caller sees the missing data pointer and frees the mbuf */
    lkl_zero(d, space);
    copy_out(d, &len, sizeof(len));
    copy_out(d + ps5_fw(PS5_FW_PS5_OFF_CMSGHDR_LEVEL), &level, sizeof(level));
    copy_out(d + ps5_fw(PS5_FW_PS5_OFF_CMSGHDR_TYPE), &type, sizeof(type));
    copy_out(d + ps5_fw(PS5_FW_PS5_OFF_CMSGHDR_DATA), &fd, sizeof(fd));
    *(int *)((lkl_u8 *)m + kab->mbuf_m_len) = (int)space;
    return m;
}

/* Walk the received chain like bridge.c rights_collect.  Stores the descriptors in np.s3_rfd (more than NP_MAXFD: the extras are closed at once) and returns the number of control
 * messages in *ncmsg, of them SCM_RIGHTS in *nrights; the return value is the TOTAL number of descriptors. */
static lkl_u32 rights_walk(void *td, void *chain, lkl_u32 *ncmsg, lkl_u32 *nrights)
{
    void *m, *next;
    const lkl_u32 header = (lkl_u32)ps5_fw(PS5_FW_PS5_SIZE_CMSGHDR_HEADER);
    const lkl_u32 data_off = (lkl_u32)ps5_fw(PS5_FW_PS5_OFF_CMSGHDR_DATA);
    const lkl_u32 level_off = (lkl_u32)ps5_fw(PS5_FW_PS5_OFF_CMSGHDR_LEVEL);
    const lkl_u32 type_off = (lkl_u32)ps5_fw(PS5_FW_PS5_OFF_CMSGHDR_TYPE);
    const lkl_u32 align_mask = (lkl_u32)ps5_fw(PS5_FW_PS5_CONST_CMSG_ALIGN_MASK);
    lkl_u32 nfd = 0;

    *ncmsg = *nrights = 0;
    for (m = chain; m != NULL; m = next) {
        const lkl_u8 *d = *(const lkl_u8 *const *)((const lkl_u8 *)m + kab->mbuf_m_data);
        long len = *(const int *)((const lkl_u8 *)m + kab->mbuf_m_len);
        long off = 0;

        next = *(void *const *)((const lkl_u8 *)m + kab->mbuf_m_next);
        while (d != NULL && off + (long)header <= len) {
            lkl_u32 clen;
            int level, type;

            copy_out(&clen, d + off, sizeof(clen));
            copy_out(&level, d + off + level_off, sizeof(level));
            copy_out(&type, d + off + type_off, sizeof(type));
            if (clen < header || (long)clen > len - off)
                break;
            (*ncmsg)++;
            if (level == NP_SOL_SOCKET && type == NP_SCM_RIGHTS && clen > data_off) {
                lkl_u32 n = (lkl_u32)((clen - data_off) / sizeof(int)), i;

                (*nrights)++;
                for (i = 0; i < n; i++) {
                    int fd;

                    copy_out(&fd, d + off + data_off + sizeof(fd) * i, sizeof(fd));
                    if (nfd < NP_MAXFD)
                        np.s3_rfd[nfd] = fd;
                    else
                        (void)lki->kern_close(td, fd);
                    nfd++;
                }
            }
            off += (long)((clen + align_mask) & ~align_mask);
        }
    }
    return nfd;
}

static lkl_u32 s3_body(void *td)
{
    lkl_u8 data = 0xa5, got = 0;
    struct np_iovec siov = { &data, 1 }, riov = { &got, 1 };
    struct np_msghdr mh;
    lkl_u8 uiob[ps5_fw(PS5_FW_KABI_SIZE_UIO)] __attribute__((aligned(8)));
    lkl_u64 size = 0;
    lkl_u32 flags = 0, nfd, ncmsg, nrights;
    void *control, *so, *ctl;
    int e, rflags = NP_MSG_DONTWAIT;
    long resid;

    if (!new_pair(td, np.s3_pair, &e))
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.socketpair", e, " rc=%d\n", e);
    OKL(3, "rights.socketpair", " fds=%d,%d\n", np.s3_pair[0], np.s3_pair[1]);
    e = lki->shm_create(td, &np.s3_obj);
    if (e == 0 && np.s3_obj < 0)
        e = 1;
    if (e == 0) {
        e = lki->fget(td, np.s3_obj, NULL, &np.s3_fps);
        if (e != 0)
            np.s3_fps = NULL;
        else if (np.s3_fps == NULL)
            e = 1;
    }
    if (e == 0)
        e = lki->shm_file_info(np.s3_fps, &size, &flags);
    if (e != 0)
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.object", e, " rc=%d\n", e);
    OKL(3, "rights.object", " fd=%d shm=1\n", np.s3_obj);
    ctl = rights_control(np.s3_obj);
    if (ctl == NULL || *(void **)((lkl_u8 *)ctl + kab->mbuf_m_data) == NULL) {
        np.s3_ctl = ctl;                        /* a data-less mbuf is freed by the release */
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.control", 12, " m_get2(%u) %s\n", (unsigned)ps5_fw(PS5_FW_PS5_SIZE_CMSGHDR_RIGHTS_SPACE), ctl == NULL ? "NULL" : "no data");
    }
    OKL(3, "rights.control", " len=%u\n", (unsigned)ps5_fw(PS5_FW_PS5_SIZE_CMSGHDR_RIGHTS_SPACE));
    lkl_zero(&mh, sizeof(mh));
    mh.iov = &siov;
    mh.iovlen = 1;
    e = lki->kern_sendit(td, np.s3_pair[0], &mh, NP_MSG_DONTWAIT | NP_MSG_NOSIGNAL, ctl, (int)kab->k_UIO_SYSSPACE);   /* consumes `ctl` whatever happens */
    if (e != 0 || retval0(td) != 1)
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.send", e ? e : 1, " rc=%d n=%ld\n", e, retval0(td));
    OKL(3, "rights.send", " n=1\n");
    e = lki->fget(td, np.s3_pair[1], NULL, &np.s3_fpb);
    if (e != 0 || np.s3_fpb == NULL) {
        if (e != 0)
            np.s3_fpb = NULL;
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.recv", e ? e : 1, " fget rc=%d\n", e);
    }
    so = *(void **)((lkl_u8 *)np.s3_fpb + kab->file_f_data);
    uio_init(uiob, &riov, 1, NP_UIO_READ, td);
    control = NULL;
    e = lki->soreceive(so, NULL, uiob, NULL, &control, &rflags);
    np.s3_recv = control;                       /* every received chain is freed by the release */
    nfd = rights_walk(td, control, &ncmsg, &nrights);   /* soreceive installed the descriptors in OUR table: collect them first, whatever the checks say (bridge.c op_recv) */
    resid = *(long *)(uiob + kab->uio_uio_resid);
    if (e != 0 || resid != 0 || got != data || control == NULL)
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.recv", e ? e : 1, " rc=%d resid=%ld byte=%02x control=%d\n", e, resid, got, control != NULL);
    OKL(3, "rights.recv", " n=1 control=1\n");

    if (nfd != 1 || ncmsg != 1 || nrights != 1 || np.s3_rfd[0] < 0)
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.chain", nfd, " fds=%u cmsgs=%u rights=%u\n", nfd, ncmsg, nrights);
    OKL(3, "rights.chain", " cmsgs=1 rights=1 fds=1\n");
    e = lki->fget(td, np.s3_rfd[0], NULL, &np.s3_fpr);
    if (e != 0)
        np.s3_fpr = NULL;
    else if (np.s3_fpr == NULL)
        e = 1;
    else
        e = lki->shm_file_info(np.s3_fpr, &size, &flags);
    if (e != 0)
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.file", e, " rc=%d not a DTYPE_SHM file\n", e);
    if (np.s3_fpr != np.s3_fps)
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.file", 2, " shm but not the sent file\n");
    OKL(3, "rights.file", " shm=1 same=1\n");
    return 0;
}

static lkl_u32 s3_release(void *td)
{
    int e[4] = { 0, 0, 0, 0 };
    lkl_u32 i;

    if (np.s3_ctl != NULL) {
        lki->m_freem(np.s3_ctl);
        np.s3_ctl = NULL;
    }
    if (np.s3_recv != NULL) {
        lki->m_freem(np.s3_recv);
        np.s3_recv = NULL;
    }
    rel_drop(td, &np.s3_fpr);
    for (i = 0; i < NP_MAXFD; i++)
        if (np.s3_rfd[i] >= 0 && rel_close(td, &np.s3_rfd[i]) != 0)
            e[0]++;
    rel_drop(td, &np.s3_fpb);
    rel_drop(td, &np.s3_fps);
    e[1] = rel_close(td, &np.s3_obj);
    e[2] = rel_close(td, &np.s3_pair[0]);
    e[3] = rel_close(td, &np.s3_pair[1]);
    if (e[0] != 0 || e[1] != 0 || e[2] != 0 || e[3] != 0)
        return BAD(3, PS5_NETPROBE_RIGHTS, "rights.release", e[1] ? e[1] : e[2] ? e[2] : e[3] ? e[3] : 1, " close=%d,%d,%d,%d\n", e[0], e[1], e[2], e[3]);
    OKL(3, "rights.release", "\n");
    return 0;
}

/* ================================================================ step 4: kq ================================================================ */
static lkl_u32 s4_body(void *td)
{
    struct lkl_kq_event ev[8];
    lkl_u8 byte = 0x42;
    long resid = -1;
    lkl_s64 t0, ms;
    int e, n;

    if (!new_pair(td, np.s4_pair, &e))
        return BAD(4, PS5_NETPROBE_KQ, "kq.socketpair", e, " rc=%d\n", e);
    OKL(4, "kq.socketpair", " fds=%d,%d\n", np.s4_pair[0], np.s4_pair[1]);
    e = lki->kq_op(td, LKL_KQ_CREATE, -1, -1, NULL, NULL, 0, 0);
    if (e < 0)
        return BAD(4, PS5_NETPROBE_KQ, "kq.create", -e, " rc=%d\n", e);
    np.s4_kq = e;
    OKL(4, "kq.create", " kq=%d\n", e);
    e = lki->kq_op(td, LKL_KQ_ADD_READ_ONESHOT, np.s4_kq, np.s4_pair[0], (void *)NP_KQ_COOKIE, NULL, 0, 0);
    if (e != 0)
        return BAD(4, PS5_NETPROBE_KQ, "kq.add", e < 0 ? -e : e, " rc=%d\n", e);
    OKL(4, "kq.add", " cookie=%#lx\n", NP_KQ_COOKIE);
    lkl_zero(ev, sizeof(ev));
    n = lki->kq_op(td, LKL_KQ_WAIT, np.s4_kq, -1, NULL, ev, 8, 0);
    if (n != 0)
        return BAD(4, PS5_NETPROBE_KQ, "kq.poll0", n < 0 ? -n : n, " n=%d want=0\n", n);
    OKL(4, "kq.poll0", " n=0\n");
    e = io_write(td, np.s4_pair[1], &byte, 1, &resid);
    if (e != 0 || resid != 0)
        return BAD(4, PS5_NETPROBE_KQ, "kq.write", e ? e : 1, " rc=%d resid=%ld\n", e, resid);
    OKL(4, "kq.write", " n=1\n");
    lkl_zero(ev, sizeof(ev));
    n = lki->kq_op(td, LKL_KQ_WAIT, np.s4_kq, -1, NULL, ev, 8, 1000);
    if (n != 1 || (unsigned long)ev[0].udata != NP_KQ_COOKIE || (ev[0].flags & LKL_KQ_EV_ERROR) != 0 || ev[0].data < 1)
        return BAD(4, PS5_NETPROBE_KQ, "kq.event", n < 0 ? -n : n, " n=%d cookie=%#lx data=%lld flags=%u\n", n, (unsigned long)ev[0].udata, (long long)ev[0].data, ev[0].flags);
    OKL(4, "kq.event", " n=1 cookie=%#lx data=%lld flags=%u\n", (unsigned long)ev[0].udata, (long long)ev[0].data, ev[0].flags);
    e = lki->kq_op(td, LKL_KQ_WAKE, np.s4_kq, -1, NULL, NULL, 0, 0);
    if (e != 0)
        return BAD(4, PS5_NETPROBE_KQ, "kq.wake", e < 0 ? -e : e, " rc=%d\n", e);
    lkl_zero(ev, sizeof(ev));
    t0 = now_ms();
    n = lki->kq_op(td, LKL_KQ_WAIT, np.s4_kq, -1, NULL, ev, 8, 1000);
    ms = now_ms() - t0;
    if (n != 0 || ms >= NP_WAKE_MAX_MS)
        return BAD(4, PS5_NETPROBE_KQ, "kq.wake", n < 0 ? -n : n ? n : 0x100, " n=%d ms=%lld want n=0 ms<%d\n", n, (long long)ms, NP_WAKE_MAX_MS);
    OKL(4, "kq.wake", " n=0 ms=%lld\n", (long long)ms);
    e = lki->kq_op(td, LKL_KQ_DEL, np.s4_kq, np.s4_pair[0], NULL, NULL, 0, 0);
    if (e != 0)
        return BAD(4, PS5_NETPROBE_KQ, "kq.del", e < 0 ? -e : e, " rc=%d\n", e);
    OKL(4, "kq.del", " rc=0\n");
    return 0;
}

static lkl_u32 s4_release(void *td)
{
    const int ek = rel_close(td, &np.s4_kq);
    const int e0 = rel_close(td, &np.s4_pair[0]);
    const int e1 = rel_close(td, &np.s4_pair[1]);

    if (ek != 0 || e0 != 0 || e1 != 0)
        return BAD(4, PS5_NETPROBE_KQ, "kq.release", ek ? ek : e0 ? e0 : e1, " close=%d,%d,%d\n", ek, e0, e1);
    OKL(4, "kq.release", "\n");
    return 0;
}

/* ================================================================ step 5: upcall ================================================================ */
/* The probe's socket upcall: runs in the kernel's wake path with the sockbuf lock held, so it only records.  It returns 0 (SU_OK). */
static int np_upcall(void *so, void *arg, int waitflag)
{
    np.up_so = so;
    np.up_arg = arg;
    np.up_wait = (lkl_u32)waitflag;
    __atomic_add_fetch(&np.up_calls, 1, __ATOMIC_SEQ_CST);
    return 0;
}

static lkl_u32 s5_body(void *td)
{
    lkl_u8 byte = 0x37;
    long resid = -1;
    int e;

    if (!new_pair(td, np.s5_pair, &e))
        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.socketpair", e, " rc=%d\n", e);
    OKL(5, "upcall.socketpair", " fds=%d,%d\n", np.s5_pair[0], np.s5_pair[1]);
    e = lki->fget(td, np.s5_pair[0], NULL, &np.s5_fp);
    if (e != 0 || np.s5_fp == NULL) {
        if (e != 0)
            np.s5_fp = NULL;
        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.arm", e ? e : 1, " fget rc=%d\n", e);
    }
    np.s5_so = *(void **)((lkl_u8 *)np.s5_fp + kab->file_f_data);
    __atomic_store_n(&np.up_calls, 0, __ATOMIC_SEQ_CST);
    np.s5_armed = 1;
    lki->soupcall_set(np.s5_so, (int)kab->k_SO_RCV, np_upcall, (void *)NP_UP_COOKIE);
    if (__atomic_load_n(&np.up_calls, __ATOMIC_SEQ_CST) != 0)
        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.arm", 1, " handler ran at arm time calls=%u\n", np.up_calls);
    OKL(5, "upcall.arm", " calls=0\n");
    e = io_write(td, np.s5_pair[1], &byte, 1, &resid);
    if (e != 0 || resid != 0)
        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.fire", e ? e : 1, " write rc=%d resid=%ld\n", e, resid);
    if (np.up_calls != 1 || np.up_wait != 1 || np.up_arg != (void *)NP_UP_COOKIE || np.up_so != np.s5_so)
        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.fire", np.up_calls, " calls=%u waitflag=%u arg_ok=%d so_ok=%d\n", np.up_calls, np.up_wait, np.up_arg == (void *)NP_UP_COOKIE, np.up_so == np.s5_so);
    OKL(5, "upcall.fire", " calls=1 waitflag=1 arg_ok=1 so_ok=1\n");
    np.s5_armed = 0;
    lki->soupcall_clear(np.s5_so, (int)kab->k_SO_RCV);
    e = io_write(td, np.s5_pair[1], &byte, 1, &resid);
    if (e != 0 || resid != 0 || np.up_calls != 1)
        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.clear", e ? (lkl_u32)e : np.up_calls, " write rc=%d calls=%u want=1\n", e, np.up_calls);
    OKL(5, "upcall.clear", " calls=1\n");
    return 0;
}

static lkl_u32 s5_release(void *td)
{
    int e0, e1;

    if (np.s5_armed) {
        np.s5_armed = 0;
        lki->soupcall_clear(np.s5_so, (int)kab->k_SO_RCV);        /* before any descriptor goes: a close would wake the handler (EOF) */
    }
    rel_drop(td, &np.s5_fp);
    e0 = rel_close(td, &np.s5_pair[0]);
    e1 = rel_close(td, &np.s5_pair[1]);
    if (e0 != 0 || e1 != 0)
        return BAD(5, PS5_NETPROBE_UPCALL, "upcall.release", e0 ? e0 : e1, " close=%d,%d\n", e0, e1);
    OKL(5, "upcall.release", "\n");
    return 0;
}

/* ================================================================ the probe ================================================================ */
static void np_reset(void)
{
    lkl_u32 i;

    lkl_zero(&np, sizeof(np));
    np.s1_fd = -1;
    np.s2_fd[0] = np.s2_fd[1] = -1;
    np.s3_pair[0] = np.s3_pair[1] = np.s3_obj = -1;
    for (i = 0; i < NP_MAXFD; i++)
        np.s3_rfd[i] = -1;
    np.s4_pair[0] = np.s4_pair[1] = np.s4_kq = -1;
    np.s5_pair[0] = np.s5_pair[1] = -1;
}

/* body, then the release on every path; the first failure wins */
#define STEP(n, body, release) \
    do { \
        np.chk = 0; \
        r = body(td); \
        { \
            const lkl_u32 rr = release(td); \
            if (r == 0) \
                r = rr; \
        } \
        if (r != 0) \
            goto done; \
    } while (0)

ps5_u32 ps5_netprobe(void *td)
{
    lkl_u32 r;

    np_reset();
    r = step_imports();
    if (r != 0)
        goto done;
    STEP(1, s1_body, s1_release);
    STEP(2, s2_body, s2_release);
    STEP(3, s3_body, s3_release);
    STEP(4, s4_body, s4_release);
    STEP(5, s5_body, s5_release);              /* last: an upcall is the one step whose failure could leave a kernel-side registration */
done:
    if (r == 0)
        lkl_printf("ps5: netprobe done ok\n");
    else
        lkl_printf("ps5: netprobe done FAIL result=%08x\n", r);
    return r;
}
