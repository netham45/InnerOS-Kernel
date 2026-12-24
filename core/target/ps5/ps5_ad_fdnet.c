/*
 * ps5_ad_fdnet.c - see ps5_ad_fdnet.h and docs/ps5_ad/fdnet.md (every constant below carries its evidence in that table: `dis A-B` = kernel_1060.bin, raw image
 * offsets, capstone via build/ps5core-work/kdis.py).  Position independent, no libc, no recursion, nothing sleeps except through the Sony entries themselves.
 */
#include "ps5_ad_fdnet.h"
#include "lkl_net.h"
#include "ps5_fw.h"
#include "ps5_cfi.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"
#include "lkl_kabi.h"
#include "uapi/asm/host_ops.h"

extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) fdnet_u64a;
#define U64(p) (*(fdnet_u64a *)&(p))

static struct ps5_fdnet_raw raw;
static struct ps5_fdnet_stats stats;
static int (*fdnet_pause)(const char *wmesg, lki_sbt sbt, lki_sbt pr, int flags);
/* Keep the freestanding adapter independent of libc memset. */
static void fdnet_clear(ps5_u8 *bytes, ps5_u64 length)
{
    volatile ps5_u8 *dst = bytes;
    ps5_u64 i;
    for (i = 0; i < length; ++i)
        dst[i] = 0;
}

#define E_BADF   9
#define E_FAULT  14
#define E_INVAL  22
#define E_PIPE   32
#define E_AGAIN  35             /* EWOULDBLOCK */
#define E_NOTCONN 57

/* malloc(9) / mbuf(9) flags and protocol flags (FreeBSD ABI values; the Sony m_uiotombuf takes `how` as sosend passes it, dis 0x530802-0x53080a). */
#define FB_M_NOWAIT       0x0001u
#define FB_M_USE_RESERVE  0x0400u
#define FB_M_PKTHDR       0x0002
#define FB_PR_ATOMIC      0x01u
#define FB_MSG_DONTWAIT   0x80
#define FB_SS_ISCONNECTED 0x0002u
#define FB_SS_ISCONFIRMING 0x0400u
#define SEND_CHUNK_MAX    (256u << 10)   /* one stream chain: a longer one is likelier to fail a non-sleeping allocation */
#define SEND_ALIGN_ATOMIC 0x60           /* room for the headers ahead of a datagram (Sony passes max_hdr, dis 0x5301c8) */
#define SEND_RETRY_TICK   ((1000000ull << 32) / 1000000000ull)   /* 1 ms as sbintime */
#define SEND_RETRY_MAX    5000u          /* a blocking channel send keeps trying this many ticks before EAGAIN */

#define UIO_USER 0
#define SOCK_CLOEXEC_BIT ps5_fw(PS5_FW_PS5_CONST_SOCK_CLOEXEC_BIT) /*  dis 0x5558b9: cleared from the type and never turned into a descriptor flag (falloc gets 0) */
#define SOCK_NONBLOCK_BIT ps5_fw(PS5_FW_PS5_CONST_SOCK_NONBLOCK_BIT) /*  dis 0x555843: the only type flag the Sony body honours */
#define MSG_NOSIGNAL_BIT ps5_fw(PS5_FW_PS5_CONST_MSG_NOSIGNAL_BIT)
#define MSG_SONY_BIT ps5_fw(PS5_FW_PS5_CONST_MSG_SONY_BIT) /*  dis 0x557b28: a Sony-only message flag with its own validity mask */
#define SO_NOSIGPIPE_BIT ps5_fw(PS5_FW_PS5_CONST_SO_NOSIGPIPE_BIT)
#define ACCEPT4_INHERIT ps5_fw(PS5_FW_PS5_CONST_ACCEPT4_INHERIT) /*  dis 0x556fbe (sys_accept passes 1) and 0x556c2c (bit 0: inherit the listener's file flags) */
#define SIGPIPE_NO ps5_fw(PS5_FW_PS5_CONST_SIGPIPE_NO) /*  dis 0x557fe8 */

#define TD_RETVAL0 ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL)
#define TD_PROC ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC)
#define PROC_MTX ps5_fw(PS5_FW_PS5_OFF_PROC_LOCK_WORD) /*  dis 0x557fd8-0x557fe0, 0x557ff2-0x558003: [td+8]+0x148 around tdsignal */
#define FILE_DATA ps5_fw(PS5_FW_KABI_OFFSET_FILE_F_DATA) /*  struct file: f_data, R:G Q34 / dis 0x7497fb.. and 0x5556ff-0x556716 */
#define SO_OPTIONS ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_OPTIONS) /*  dis 0x557fae-0x557fb6 */
#define SO_FLAGS12 ps5_fw(PS5_FW_PS5_OFF_SOCKET_FLAGS12) /*  dis 0x557f97, 0x558052: bit 0x80 cleared after every sosend */

/* The empty rights set cap_rights_init(&r) writes (dis 0x3089fe-0x308a05) and the rights records of the syscall bodies (movabs operands, dis 0x558b7f,
 * 0x558cdf, 0x558a78, 0x557d4c): they are carried only so the lookups are called exactly as the bodies call them; 0x5556b0 / 0x746c50 never read them. */
#define RIGHTS_W1 ps5_fw(PS5_FW_PS5_CONST_RIGHTS_W1)
#define RIGHTS_EMPTY0 ps5_fw(PS5_FW_PS5_CONST_RIGHTS_EMPTY0)
#define RIGHTS_SEND0 ps5_fw(PS5_FW_PS5_CONST_RIGHTS_SEND0)
#define RIGHTS_SEND_NAME0 ps5_fw(PS5_FW_PS5_CONST_RIGHTS_SEND_NAME0)
#define RIGHTS_SETSOCKOPT0 ps5_fw(PS5_FW_PS5_CONST_RIGHTS_SETSOCKOPT0)
#define RIGHTS_GETSOCKOPT0 ps5_fw(PS5_FW_PS5_CONST_RIGHTS_GETSOCKOPT0)
#define RIGHTS_SHUTDOWN0 ps5_fw(PS5_FW_PS5_CONST_RIGHTS_SHUTDOWN0)

/* struct sockbuf behind struct socket (dis 0x534cc0-0x534cf7, 0x9244c0-0x924577, 0x924444-0x92445e, 0x487880-0x48789e) */
#define SB_RCV_OFF ps5_fw(PS5_FW_PS5_OFF_SB_RCV_OFF)
#define SB_SND_OFF ps5_fw(PS5_FW_PS5_OFF_SB_SND_OFF)
#define SB_LOCK ps5_fw(PS5_FW_PS5_OFF_SOCKBUF_LOCK_WORD) /*  mutex lock word of the sockbuf (rcv: so+0xf0, snd: so+0x238) */
#define SB_FLAGS ps5_fw(PS5_FW_PS5_OFF_SOCKBUF_FLAGS) /*  u16; SB_UPCALL 0x20 in the low byte */
#define SB_UPCALL_FN ps5_fw(PS5_FW_PS5_OFF_SOCKBUF_UPCALL_FN)
#define SB_UPCALL_AR ps5_fw(PS5_FW_PS5_OFF_SOCKBUF_UPCALL_ARG)
#define SB_UPCALL_BIT ps5_fw(PS5_FW_PS5_CONST_SB_UPCALL_BIT)
#define SO_SEL_RCV   1                      /* kabi SO_RCV */
#define SO_SEL_SND   2                      /* kabi SO_SND */

/* Sony records are sized and addressed by the bound firmware table. */
#define FIELD32(buf, id) (*(ps5_u32 *)((buf) + ps5_fw(id)))
#define FIELD64(buf, id) (*(ps5_u64 *)((buf) + ps5_fw(id)))
#define UIO_WRITE_RW 1

/* struct msghdr / iovec (user-visible FreeBSD layout; kabi sizeof_msghdr 48, sizeof_iovec 16; dis 0x557e3a-0x557e53 reads iov +0x10, iovlen +0x18 and name +0) */
struct fdnet_msghdr {
    ps5_u64 name;
    ps5_u32 namelen;
    ps5_u32 pad;
    ps5_u64 iov;
    ps5_u32 iovlen;
    ps5_u32 pad2;
    ps5_u64 control;
    ps5_u32 controllen;
    ps5_u32 flags;
};
_Static_assert(sizeof(struct fdnet_msghdr) == 48, "msghdr");
struct fdnet_iovec {
    ps5_u64 base;
    ps5_u64 len;
};

#define SET_RAW(f) raw.f = r->f
#define SET_RAW_TO(f) r->f = raw.f

void ps5_ad_fdnet_bind_raw(const struct ps5_fdnet_raw *r)
{
    SET_RAW(fget);
    SET_RAW(fdrop);
    SET_RAW(openat);
    SET_RAW(fsync);
    SET_RAW(socket_body);
    SET_RAW(listen_body);
    SET_RAW(accept4);
    SET_RAW(getsock);
    SET_RAW(soshutdown);
    SET_RAW(sosend);
    SET_RAW(sosetopt);
    SET_RAW(sogetopt);
    SET_RAW(m_freem);
    SET_RAW(soupcall_clear);
    SET_RAW(mtx_lock);
    SET_RAW(mtx_unlock);
    SET_RAW(tdsignal);
    SET_RAW(upcall_lo);
    SET_RAW(upcall_n);
    SET_RAW(uio_sysspace);
    SET_RAW(m_uiotombuf);
}

void ps5_ad_fdnet_raw_get(struct ps5_fdnet_raw *r)
{
    SET_RAW_TO(fget);
    SET_RAW_TO(fdrop);
    SET_RAW_TO(openat);
    SET_RAW_TO(fsync);
    SET_RAW_TO(socket_body);
    SET_RAW_TO(listen_body);
    SET_RAW_TO(accept4);
    SET_RAW_TO(getsock);
    SET_RAW_TO(soshutdown);
    SET_RAW_TO(sosend);
    SET_RAW_TO(sosetopt);
    SET_RAW_TO(sogetopt);
    SET_RAW_TO(m_freem);
    SET_RAW_TO(soupcall_clear);
    SET_RAW_TO(mtx_lock);
    SET_RAW_TO(mtx_unlock);
    SET_RAW_TO(tdsignal);
    SET_RAW_TO(upcall_lo);
    SET_RAW_TO(upcall_n);
    SET_RAW_TO(uio_sysspace);
    SET_RAW_TO(m_uiotombuf);
}

void ps5_ad_fdnet_bind(const struct ps5_bases *b)
{
    struct ps5_fdnet_raw r;

    r.fget = (int (*)(void *, int, void **, int))(ps5_fw_text(PS5_FW_KIMPORTS_FGET, b));
    r.fdrop = (int (*)(void *, void *))(ps5_fw_text(PS5_FW_KIMPORTS_FDROP, b));
    r.openat = (int (*)(void *, int, const char *, int, int, int, int))(ps5_fw_text(PS5_FW_KIMPORTS_KERN_OPENAT, b));
    r.fsync = (int (*)(void *, int, int))(ps5_fw_text(PS5_FW_KIMPORTS_KERN_FSYNC, b));
    r.socket_body = (int (*)(void *, const ps5_u64 *))(ps5_fw_text(PS5_FW_KIMPORTS_KERN_SOCKET, b));
    r.listen_body = (int (*)(void *, const ps5_u64 *))(ps5_fw_text(PS5_FW_KIMPORTS_KERN_LISTEN, b));
    r.accept4 = (int (*)(void *, int, void **, ps5_u32 *, int, void **))(ps5_fw_text(PS5_FW_KIMPORTS_KERN_ACCEPT, b));
    r.getsock = (int (*)(void *, int, const ps5_u64 *, void **, ps5_u32 *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_GETSOCK, b));
    r.soshutdown = (int (*)(void *, int))(ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOSHUTDOWN, b));
    r.sosend = (int (*)(void *, void *, void *, void *, void *, int, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOSEND, b));
    r.sosetopt = (int (*)(void *, void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOSETOPT, b));
    r.sogetopt = (int (*)(void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_SOGETOPT, b));
    r.m_freem = (void (*)(void *))(ps5_fw_text(PS5_FW_KIMPORTS_M_FREEM, b));
    r.soupcall_clear = (void (*)(void *, int))(ps5_fw_text(PS5_FW_KIMPORTS_SOUPCALL_CLEAR, b));
    r.mtx_lock = (void (*)(void *, int, const char *, int))(ps5_fw_text(PS5_FW_KIMPORTS_MTX_LOCK_FLAGS_, b));
    r.mtx_unlock = (void (*)(void *, int, const char *, int))(ps5_fw_text(PS5_FW_KIMPORTS_MTX_UNLOCK_FLAGS_, b));
    r.tdsignal = (void (*)(void *, int))(ps5_fw_text(PS5_FW_KIMPORTS_TDSIGNAL, b));
    r.upcall_lo = ps5_fw_text(PS5_FW_PS5_CFI_TABLE_UPCALL, b);
    r.upcall_n = ps5_fw(PS5_FW_PS5_CONST_UPCALL_THUNKS);
    r.uio_sysspace = ps5_fw(PS5_FW_KABI_CONSTANT_UIO_SYSSPACE);
    r.m_uiotombuf = (void *(*)(void *, int, int, int, int))(ps5_fw_text(PS5_FW_PS5_FUNC_FDNET_M_UIOTOMBUF, b));
    ps5_ad_fdnet_bind_raw(&r);
}

void ps5_ad_fdnet_install(struct lkl_kimports *imp)
{
    U64(imp->fget) = (ps5_u64)ps5_ki_fget;
    U64(imp->kern_openat) = (ps5_u64)ps5_ki_kern_openat;
    U64(imp->kern_fsync) = (ps5_u64)ps5_ki_kern_fsync;
    U64(imp->kern_socket) = (ps5_u64)ps5_ki_kern_socket;
    U64(imp->kern_listen) = (ps5_u64)ps5_ki_kern_listen;
    U64(imp->kern_accept) = (ps5_u64)ps5_ki_kern_accept;
    U64(imp->kern_sendit) = (ps5_u64)ps5_ki_kern_sendit;
    U64(imp->sosend) = (ps5_u64)ps5_ki_sosend;
    U64(imp->kern_recvit) = (ps5_u64)ps5_ki_kern_recvit;
    U64(imp->kern_setsockopt) = (ps5_u64)ps5_ki_kern_setsockopt;
    U64(imp->kern_getsockopt) = (ps5_u64)ps5_ki_kern_getsockopt;
    U64(imp->kern_shutdown) = (ps5_u64)ps5_ki_kern_shutdown;
    U64(imp->soupcall_set) = (ps5_u64)ps5_ki_soupcall_set;
    U64(imp->soupcall_clear) = (ps5_u64)ps5_ki_soupcall_clear;
    U64(imp->solisten_upcall_set) = (ps5_u64)ps5_ki_solisten_upcall_set;
    U64(imp->so_setsockopt) = (ps5_u64)ps5_ki_so_setsockopt;
    U64(imp->so_getsockopt) = (ps5_u64)ps5_ki_so_getsockopt;
    U64(imp->so_shutdown) = (ps5_u64)ps5_ki_so_shutdown;
    U64(imp->so_sockaddr) = (ps5_u64)ps5_ki_so_sockaddr;
    fdnet_pause = imp->pause_sbt;
}

void ps5_ad_fdnet_stats(struct ps5_fdnet_stats *out)
{
    PS5_STATS_READ(out, stats);
}

#ifdef PS5_HOST_TEST
void ps5_ad_fdnet_test_set_live(unsigned n)       /* host tests of FINI: pretend `n` records are armed */
{
    PS5_STAT_SET(stats.upcall_live, n);
}
#endif

static void *file_so(void *fp)
{
    return *(void *volatile *)((char *)fp + FILE_DATA);
}

static ps5_u64 retval_set(void *td, ps5_u64 v)
{
    *(volatile ps5_u64 *)((char *)td + TD_RETVAL0) = v;
    return v;
}

/* ---- fget: (td, fd, rights, fpp) -> (td, fd, fpp, mode) ---- */

/* The Sony lookup takes a numeric access mode where FreeBSD takes a rights set.  The core only ever passes NULL or the EMPTY set (cap_rights_init_(0, r, 0):
 * dev_blk_file.c:218, dev_gpu.c:1886, dev_snd.c:1613), which means "no restriction" = mode 0 (dis 0x749808-0x749840: mode 0 skips every flag test).  Any other
 * set cannot be expressed as a mode without guessing the right -> mode map: refused. */
int ps5_ki_fget(void *td, int fd, const void *cap_rights, void **fpp)
{
    if (fpp == 0)
        return E_INVAL;                 /* the Sony entry stores through it first (dis 0x74975e) */
    if (cap_rights != 0) {
        const ps5_u64 *w = (const ps5_u64 *)cap_rights;

        if (w[0] != RIGHTS_EMPTY0 || w[1] != RIGHTS_W1) {
            PS5_STAT_INC(stats.refused);
            lkl_printf("ps5: fdnet fget refused: non-empty cap rights %llx %llx\n", w[0], w[1]);
            return PS5_FDNET_ENOSYS;
        }
    }
    return raw.fget(td, fd, fpp, 0);
}

/* ---- files ---- */

/* The surveyed 0x8fc610 takes a 7th argument (dis 0x8fc610-0x8fc8f8: `[rbp+0x10]`, the 4th argument of the descriptor allocator 0x748390, 0x8fc7ee-0x8fc800).
 * The Sony syscall bodies pass 0 (0x8fc570-0x8fc59b open, 0x8fc5c0-0x8fc608 openat) and so does the 6-argument wrapper 0x8fc5a0 that in-kernel callers use
 * (0x74961b, 0x749658, 0x7496c9, 0xc87a41 with AT_FDCWD, a kernel path, UIO_SYSSPACE).  The adapter calls 0x8fc610 with 0 itself: that exact call
 * (td, -100, "/dev/null", 1, flags, 0600, 0) is what the console fixture ran (ps5/iface/families/function_file_vfs.h ps5_io_open; ledger 10.60|kimports.kern_openat good,
 * batch4).  The descriptor lands in td+0x408 (0x8fca7a). */
int ps5_ki_kern_openat(void *td, int fd, const char *path, int pathseg, int flags, int mode)
{
    return raw.openat(td, fd, path, pathseg, flags, mode, 0);
}

/* fullsync is not a selector in the Sony entry (dis 0x900b13: the only test of it has no consumer); passed as a clean 0/1. */
int ps5_ki_kern_fsync(void *td, int fd, _Bool fullsync)
{
    return raw.fsync(td, fd, fullsync ? 1 : 0);
}

/* ---- socket / listen: (td, args *) syscall bodies ---- */

int ps5_ki_kern_socket(void *td, int domain, int type, int protocol)
{
    ps5_u64 args[3];

    if (((ps5_u32)type & SOCK_CLOEXEC_BIT) != 0) {
        PS5_STAT_INC(stats.refused);
        lkl_printf("ps5: fdnet kern_socket refused: SOCK_CLOEXEC is cleared and not honoured by the Sony body (type %x)\n", type);
        return PS5_FDNET_ENOSYS;
    }
    args[0] = (ps5_u32)domain;
    args[1] = (ps5_u32)type;
    args[2] = (ps5_u32)protocol;
    return raw.socket_body(td, args);       /* fd in td+0x408, which is where the core's td_retval kabi offset points */
}

int ps5_ki_kern_listen(void *td, int s, int backlog)
{
    ps5_u64 args[2];

    args[0] = (ps5_u32)s;
    args[1] = (ps5_u32)backlog;
    return raw.listen_body(td, args);
}

/* kern_accept = the 6-argument entry with ACCEPT4_INHERIT, exactly what the Sony sys_accept passes (0x556fbe); (name, namelen) may be NULL (0x557125-0x557146
 * calls it so); *fpp is zeroed on failure and carries the new descriptor's reference on success (0x556b71, 0x556bae). */
int ps5_ki_kern_accept(void *td, int s, void **name, unsigned int *namelen, void **fp)
{
    return raw.accept4(td, s, name, namelen, ACCEPT4_INHERIT, fp);
}

int ps5_ki_so_shutdown(void *so, int how, void *td)
{
    (void)td;
    return raw.soshutdown(so, how);
}

/* The protocol's name call, as kern_getsockname / kern_getpeername make it (dis 0x558e3c-0x558e77, 0x559123-0x559165): so->so_proto->pr_usrreqs->
 * pru_sockaddr / pru_peeraddr (so, &sa), the peer only of a connected socket. */
int ps5_ki_so_sockaddr(void *so, int peer, void **sa)
{
    char *proto, *usrreqs;
    int (*name)(void *, void **);

    if (peer && (*(volatile ps5_u16 *)((char *)so + lkl_core_kabi.socket_so_state) & (FB_SS_ISCONNECTED | FB_SS_ISCONFIRMING)) == 0)
        return E_NOTCONN;
    proto = *(char *volatile *)((char *)so + ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_PROTO));
    usrreqs = *(char *volatile *)(proto + ps5_fw(PS5_FW_PS5_OFF_PROTOSW_USRREQS));
    name = *(int (*volatile *)(void *, void **))(usrreqs + ps5_fw(peer ? PS5_FW_PS5_OFF_PR_USRREQS_PEERADDR : PS5_FW_PS5_OFF_PR_USRREQS_SOCKADDR));
    *sa = 0;
    return name(so, sa);
}

/* ---- shutdown ---- */

/* Same lookup / soshutdown / drop as the Sony body 0x558a30, but WITHOUT its ENOTCONN -> 0 normalisation (0x558abb): the FreeBSD 11.4 and 14.4 tiers return
 * ENOTCONN to a current-osrel caller and core/net/net_xlate.c:60 maps it. */
int ps5_ki_kern_shutdown(void *td, int s, int how)
{
    ps5_u64 rights[2];
    void *fp = 0;
    int e;

    rights[0] = RIGHTS_SHUTDOWN0;
    rights[1] = RIGHTS_W1;
    e = raw.getsock(td, s, rights, &fp, 0, 0);
    if (e != 0)
        return e;
    e = raw.soshutdown(file_so(fp), how);
    (void)raw.fdrop(fp, td);
    return e;
}

/* ---- socket options ---- */

/* sosetopt / sogetopt on the socket; sopt_td names the thread whose user memory `val` is, 0 for kernel memory. */
static int fdnet_sopt(void *so, int dir, int level, int name, const void *val, ps5_u32 *valsize, void *sopt_td, void *td)
{
    ps5_u8 sopt[ps5_fw(PS5_FW_PS5_SIZE_SOCKOPT)] __attribute__((aligned(8)));
    int e;

    fdnet_clear(sopt, ps5_fw(PS5_FW_PS5_SIZE_SOCKOPT));
    FIELD32(sopt, PS5_FW_PS5_OFF_SOCKOPT_DIR) = (ps5_u32)dir;
    FIELD32(sopt, PS5_FW_PS5_OFF_SOCKOPT_LEVEL) = (ps5_u32)level;
    FIELD32(sopt, PS5_FW_PS5_OFF_SOCKOPT_NAME) = (ps5_u32)name;
    FIELD64(sopt, PS5_FW_PS5_OFF_SOCKOPT_VAL) = (ps5_u64)val;
    FIELD64(sopt, PS5_FW_PS5_OFF_SOCKOPT_VALSIZE) = *valsize;
    FIELD64(sopt, PS5_FW_PS5_OFF_SOCKOPT_TD) = (ps5_u64)sopt_td;
    if (dir != 0)
        return raw.sosetopt(so, sopt, td);
    e = raw.sogetopt(so, sopt);
    if (e == 0)
        *valsize = (ps5_u32)FIELD64(sopt, PS5_FW_PS5_OFF_SOCKOPT_VALSIZE);       /* the Sony wrapper stores the low 32 bits (dis 0x558d20) */
    return e;
}

int ps5_ki_so_setsockopt(void *so, int level, int name, const void *val, unsigned int valsize, void *td)
{
    ps5_u32 size = valsize;

    return fdnet_sopt(so, 1, level, name, val, &size, 0, td);
}

int ps5_ki_so_getsockopt(void *so, int level, int name, void *val, unsigned int *valsize, void *td)
{
    return fdnet_sopt(so, 0, level, name, val, valsize, 0, td);
}

int ps5_ki_kern_setsockopt(void *td, int s, int level, int name, const void *val, int valseg, unsigned int valsize)
{
    ps5_u64 rights[2];
    void *fp = 0;
    int e;

    if (val == 0 && valsize != 0)
        return E_FAULT;                 /* dis 0x558b2e-0x558b3a */
    if ((int)valsize < 0)
        return E_INVAL;                 /* dis 0x558b40-0x558be4 */
    if (valseg != (int)raw.uio_sysspace && valseg != UIO_USER) {
        PS5_STAT_INC(stats.refused);
        lkl_printf("ps5: fdnet kern_setsockopt refused: segment %d\n", valseg);
        return PS5_FDNET_ENOSYS;
    }
    rights[0] = RIGHTS_SETSOCKOPT0;
    rights[1] = RIGHTS_W1;
    e = raw.getsock(td, s, rights, &fp, 0, 0);
    if (e != 0)
        return e;
    e = fdnet_sopt(file_so(fp), 1, level, name, val, &valsize, valseg == UIO_USER ? td : 0, td);
    (void)raw.fdrop(fp, td);
    return e;
}

int ps5_ki_kern_getsockopt(void *td, int s, int level, int name, void *val, int valseg, unsigned int *valsize)
{
    ps5_u64 rights[2];
    ps5_u32 in = 0;
    void *fp = 0;
    int e;

    if (valseg != (int)raw.uio_sysspace && valseg != UIO_USER) {
        PS5_STAT_INC(stats.refused);
        lkl_printf("ps5: fdnet kern_getsockopt refused: segment %d\n", valseg);
        return PS5_FDNET_ENOSYS;
    }
    if (val != 0 && valsize != 0)
        in = *valsize;
    if ((int)in < 0)
        return E_INVAL;                 /* dis 0x558c81-0x558c88 */
    rights[0] = RIGHTS_GETSOCKOPT0;
    rights[1] = RIGHTS_W1;
    e = raw.getsock(td, s, rights, &fp, 0, 0);
    if (e != 0)
        return e;
    e = fdnet_sopt(file_so(fp), 0, level, name, val, &in, valseg == UIO_USER ? td : 0, td);
    (void)raw.fdrop(fp, td);
    if (e == 0 && valsize != 0)
        *valsize = in;
    return e;
}

/* ---- send / receive ---- */

/* How much of `resid` one send takes: all of it for an atomic protocol (a datagram or record goes whole or not at all), else what the send buffer
 * holds now, at least the low-water mark (sosend then waits or answers EWOULDBLOCK as it would for its own chain). */
static ps5_u64 fdnet_send_length(void *so, ps5_u64 resid, int *atomic)
{
    const struct lkl_kabi *k = &lkl_core_kabi;
    const char *proto = *(char *volatile *)((char *)so + ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_PROTO));
    const char *sb = (const char *)so + k->socket_so_snd;
    long long space, mbspace, lowat;

    *atomic = (*(const volatile ps5_u16 *)(proto + ps5_fw(PS5_FW_PS5_OFF_PROTOSW_FLAGS)) & FB_PR_ATOMIC) != 0;
    if (*atomic)
        return resid;
    space = (long long)*(const volatile ps5_u32 *)(sb + k->sockbuf_sb_hiwat) - (long long)*(const volatile ps5_u32 *)(sb + k->sockbuf_sb_ccc);
    mbspace = (long long)*(const volatile ps5_u32 *)(sb + k->sockbuf_sb_mbmax) - (long long)*(const volatile ps5_u32 *)(sb + k->sockbuf_sb_mbcnt);
    if (mbspace < space)
        space = mbspace;
    lowat = *(const volatile ps5_u32 *)(sb + k->sockbuf_sb_lowat);
    if (space < lowat)
        space = lowat;
    if (space < 1)
        space = 1;
    if (space > SEND_CHUNK_MAX)
        space = SEND_CHUNK_MAX;
    return resid < (ps5_u64)space ? resid : (ps5_u64)space;
}

/* One sosend without sleeping for memory: Sony's sosend builds its mbufs with a fixed "may sleep" (dis 0x530802, 0x5301d1), which no MSG_DONTWAIT or
 * send timeout bounds, so the chain is built here with `how` and handed over as `top` (sosend consumes it, sent or not).  LKL_SOSEND_NOMBUF: no memory,
 * nothing consumed.  Preserves the partial-send bit and per-call flag cleanup of the Sony sendit. */
static int fdnet_send(void *so, void *to, void *uio, void *control, int flags, void *td, unsigned how)
{
    ps5_u64 before = FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RESID), len;
    int atomic, err;
    void *m;

    len = fdnet_send_length(so, before, &atomic);
    m = raw.m_uiotombuf(uio, (int)how, (int)len, atomic ? SEND_ALIGN_ATOMIC : 0, FB_M_PKTHDR);
    if (m == 0)
        return LKL_SOSEND_NOMBUF;
    err = raw.sosend(so, to, 0, m, control, flags, td);
    if (err != 0)
        FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RESID) = before;           /* a chain is queued whole or not at all */
    *(volatile ps5_u8 *)((char *)so + SO_FLAGS12) &= ps5_fw(PS5_FW_PS5_CONST_SOCKET_SEND_CLEAR_MASK);
    return err;
}

/* Guest sends (core/net, on the guest's own thread): never wait for memory; the guest retries on a timer. */
int ps5_ki_sosend(void *so, void *to, void *uio, void *top,
                  void *control, int flags, void *td)
{
    if (top != 0)
        return raw.sosend(so, to, uio, top, control, flags, td);
    return fdnet_send(so, to, uio, control, flags, td, FB_M_NOWAIT);
}

/* kern_sendit over sosend with a caller-chosen segment: the Sony 0x557b00 is `sendit` (it copies name/control in from user memory and hardcodes UIO_USERSPACE,
 * dis 0x557e3e-0x557e59), so the tail of its body is rebuilt here: lookup (0x557dbd), uio (0x557e3a-0x557ea0), sosend (0x557f1b-0x557f3d), result mapping
 * (0x557f42-0x558056), SIGPIPE (0x557fa7-0x558003), drop.  `control` is consumed on every path (the Sony body frees it on the two early exits itself,
 * 0x557dcc and 0x557eea, and sosend consumes it afterwards).  KTRACE hooks (0x557e00, 0x557ea3) are not reproduced.
 * msg_name is a KERNEL sockaddr (the Sony body has already copied it in at this point, 0x557cf5). */
int ps5_ki_kern_sendit(void *td, int s, void *msghdr, int flags, void *control, int segflg)
{
    const struct fdnet_msghdr *mp = (const struct fdnet_msghdr *)msghdr;
    const struct fdnet_iovec *iov;
    ps5_u8 uio[ps5_fw(PS5_FW_KABI_SIZE_UIO)] __attribute__((aligned(8)));
    ps5_u64 rights[2], len = 0;
    void *fp = 0, *so;
    int e, err, i, n;
    unsigned tries;

    if ((flags & MSG_SONY_BIT) != 0 || (segflg != (int)raw.uio_sysspace && segflg != UIO_USER)) {
        PS5_STAT_INC(stats.refused);
        lkl_printf("ps5: fdnet kern_sendit refused: flags %x segflg %d\n", flags, segflg);
        if (control != 0)
            raw.m_freem(control);
        return flags & MSG_SONY_BIT ? PS5_FDNET_ENOSYS : E_INVAL;
    }
    rights[0] = mp->name != 0 ? RIGHTS_SEND_NAME0 : RIGHTS_SEND0;
    rights[1] = RIGHTS_W1;
    e = raw.getsock(td, s, rights, &fp, 0, 0);
    if (e != 0) {
        if (control != 0)
            raw.m_freem(control);
        return e;
    }
    so = file_so(fp);
    iov = (const struct fdnet_iovec *)mp->iov;
    n = (int)mp->iovlen;                                /* a signed int: a count <= 0 sums nothing (dis 0x557e53-0x557e73) */
    for (i = 0; i < n; i++) {
        len += iov[i].len;
        if ((long long)len < 0) {
            if (control != 0)
                raw.m_freem(control);
            (void)raw.fdrop(fp, td);
            return E_INVAL;                             /* dis 0x557e87, 0x557eea-0x557f0a */
        }
    }
    fdnet_clear(uio, ps5_fw(PS5_FW_KABI_SIZE_UIO));
    FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_IOV) = mp->iov;
    FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_IOVCNT) = (ps5_u32)mp->iovlen;
    FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_OFFSET) = 0;
    FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RESID) = len;
    FIELD32(uio, PS5_FW_KABI_OFFSET_UIO_UIO_SEGFLG) = (ps5_u32)segflg;
    FIELD32(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RW) = UIO_WRITE_RW;
    FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_TD) = (ps5_u64)td;
    /* The core's own channels (GPU, sound, display, bridge, USB): they may draw on the kernel's page reserve (M_USE_RESERVE), which guest sockets
     * cannot, and wait for memory in short pauses instead of an unbounded sleep in the page allocator. */
    for (tries = 0;; tries++) {
        err = fdnet_send(so, (void *)mp->name, uio, control, flags, td, FB_M_NOWAIT | FB_M_USE_RESERVE);
        if (err != LKL_SOSEND_NOMBUF)
            break;
        (void)fdnet_pause("lklsnd", (lki_sbt)SEND_RETRY_TICK, 0, 0);
        if ((flags & FB_MSG_DONTWAIT) != 0 || tries >= SEND_RETRY_MAX) {
            if (control != 0)
                raw.m_freem(control);
            (void)raw.fdrop(fp, td);
            return E_AGAIN;
        }
    }
    /* A chain is queued whole or not at all (fdnet_send), so there is no partial transfer to report over an error (the Sony body's 0x557f86 path). */
    if (err == E_PIPE && (*(volatile ps5_u32 *)((char *)so + SO_OPTIONS) & SO_NOSIGPIPE_BIT) == 0 && (flags & MSG_NOSIGNAL_BIT) == 0) {
        char *proc = *(char *volatile *)((char *)td + TD_PROC);        /* dis 0x557fa7-0x558003 */

        raw.mtx_lock(proc + PROC_MTX, 0, 0, 0);
        raw.tdsignal(td, SIGPIPE_NO);
        raw.mtx_unlock(proc + PROC_MTX, 0, 0, 0);
        PS5_STAT_INC(stats.sigpipe);
    }
    if (err == 0)
        retval_set(td, len - FIELD64(uio, PS5_FW_KABI_OFFSET_UIO_UIO_RESID));
    (void)raw.fdrop(fp, td);
    return err;
}

/* No core caller (receive goes through soreceive, lkl_kimports.h:231).  The Sony 0x5581f0 has three parameters and a user iov by construction; the FreeBSD 11
 * import forces UIO_USERSPACE for the iov as well, which a kernel thread cannot satisfy: nothing to adapt, refuse. */
int ps5_ki_kern_recvit(void *td, int s, void *msghdr, int fromseg, void **controlp)
{
    (void)td;
    (void)s;
    (void)msghdr;
    (void)fromseg;
    (void)controlp;
    PS5_STAT_INC(stats.refused);
    lkl_printf("ps5: fdnet kern_recvit refused (receive through soreceive)\n");
    return PS5_FDNET_ENOSYS;
}

/* ---- socket upcalls: one routed thunk, one record per armed sockbuf ----
 *
 * The wake path calls the sockbuf's callback only when it is one of the 0xa5 CFI thunks of the table at 0x2b7670 (dis 0x924528-0x924555, a violation is `ud2`).  The core's handlers are plain
 * blob functions, so every armed sockbuf gets the SAME callback, the thunk of route PS5_ROUTE_UPCALL (its landing jumps to ps5_upcall_dispatch), and as its argument the address of a record
 * {fn, arg, so, which, gen} of the static table below; the dispatcher calls rec->fn(so, rec->arg, waitflag).  docs/ps5_ad/upcall.md has the evidence and the console step.
 *
 * Lock discipline (proven, dis 0x9244c0-0x924599): the wake function is ENTERED with the sockbuf mutex held (its callers take it: 0x92446a-0x92447a, and it releases it itself at 0x924577 / 0x924599),
 * reads fn at 0x92451c and the argument at 0x924546 and calls fn at 0x924555 all under that mutex.  Setters and clear therefore run under the same mutex (sb+0x68), so a dispatch and a
 * set/clear of one sockbuf never overlap, and once ps5_ki_soupcall_clear returns no dispatch of the old record is running or can start.
 *
 * Records are type-stable (a static array, never freed): a stale pointer is always memory-safe to read.  `gen` counts the record's lifetimes in bits 2.. and keeps its state in bits 0-1: 0 free,
 * 1 armed, 3 being released.  Every claim and every release step changes it, so a record that was released, or released and re-armed, between two reads is detected and never called.  A record
 * also names its socket and selector: the dispatcher accepts it only for that `so`, and the setters and clear find a socket's record through the sockbuf's own argument slot and release it only when
 * it is armed for exactly that (so, which).  A record is claimed lock-free (one compare-and-swap), published by a release store of `so`, and released by exactly one winner of a compare-and-swap
 * (the same pattern as the shmmap table), so a double release of one arming cannot free a record that was re-armed. */
struct upc_rec {
    ps5_u64 fn;                         /* the core's handler: int (*)(void *so, void *arg, int waitflag) */
    ps5_u64 arg;                        /* its argument, passed back verbatim */
    ps5_u64 so;                         /* the socket the record is armed for; 0 until published and after release */
    ps5_u32 gen;                        /* lifetime counter << 2 | UPC_FREE / UPC_ARMED / UPC_RELEASING */
    ps5_u32 which;                      /* SO_SEL_RCV / SO_SEL_SND */
};
#define UPC_FREE       0u
#define UPC_ARMED      1u
#define UPC_RELEASING  3u
#define UPC_STATE(g)   ((g) & 3u)
_Static_assert(sizeof(struct upc_rec) == 32, "upcall record");
_Static_assert((PS5_FDNET_UPCALL_RECORDS & (PS5_FDNET_UPCALL_RECORDS - 1)) == 0, "upcall record count is a power of two");
_Static_assert(PS5_FDNET_UPCALL_RECORDS >= LKL_NET_FLOWS * 2 + LKL_HOST_USB_CONNECTIONS * 2 + 64 * 2 + 32, "room for the router's, USB/IP's, the bridge's and the relays' upcalls");
static struct upc_rec upc[PS5_FDNET_UPCALL_RECORDS] __attribute__((aligned(32)));
static ps5_u32 upc_hint;                /* where the next claim starts looking */
#ifdef PS5_HOST_TEST
void (*ps5_upcall_test_hook)(void);     /* host test only: see ps5_upcall_dispatch */
#endif

int ps5_ad_fdnet_upcall_ok(ps5_u64 func)
{
    ps5_u64 d = func - raw.upcall_lo;
    ps5_u64 r = (d >> 3) | (d << 61);           /* ror 3: an unaligned pointer lands far above any table size (dis 0x924528-0x924540) */

    return raw.upcall_lo != 0 && r < (ps5_u64)raw.upcall_n;
}

static int sel_ok(void *so, int which)
{
    return so != 0 && (which == SO_SEL_RCV || which == SO_SEL_SND);
}

static void sb_geometry(void *so, int which, char **sb, void **lock)
{
    *sb = (char *)so + (which == SO_SEL_RCV ? SB_RCV_OFF : SB_SND_OFF);
    *lock = *sb + SB_LOCK;
}

/* The record a pointer names: inside the table and on a record boundary, else 0 (a wrapped difference is far above the table size). */
static struct upc_rec *upc_at(ps5_u64 p)
{
    const ps5_u64 d = p - (ps5_u64)(unsigned long)upc;

    if (d >= sizeof(upc) || (d & (sizeof(struct upc_rec) - 1)) != 0)
        return 0;
    return &upc[d / sizeof(struct upc_rec)];
}

/* The record armed for exactly (so, which) that `p` names, else 0. */
static struct upc_rec *upc_owned(ps5_u64 p, void *so, int which)
{
    struct upc_rec *r = upc_at(p);

    if (r == 0 || UPC_STATE(__atomic_load_n(&r->gen, __ATOMIC_ACQUIRE)) != UPC_ARMED ||
        __atomic_load_n(&r->so, __ATOMIC_RELAXED) != (ps5_u64)(unsigned long)so || PS5_STAT_GET(r->which) != (ps5_u32)which)
        return 0;
    return r;
}

/* A free record, now claimed (armed state, `so` still 0: nobody can match it yet), or 0 when the table is full. */
static struct upc_rec *upc_claim(void)
{
    const ps5_u32 start = __atomic_load_n(&upc_hint, __ATOMIC_RELAXED);
    ps5_u32 i;

    for (i = 0; i < PS5_FDNET_UPCALL_RECORDS; i++) {
        const ps5_u32 k = (start + i) & (PS5_FDNET_UPCALL_RECORDS - 1);
        struct upc_rec *r = &upc[k];
        ps5_u32 g = __atomic_load_n(&r->gen, __ATOMIC_RELAXED);

        if (UPC_STATE(g) == UPC_FREE && __atomic_compare_exchange_n(&r->gen, &g, g + 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            __atomic_store_n(&upc_hint, k + 1u, __ATOMIC_RELAXED);
            return r;
        }
    }
    return 0;
}

static void upc_publish(struct upc_rec *r, void *so, int which, ps5_u64 fn, ps5_u64 arg)
{
    PS5_STAT_SET(r->fn, fn);
    PS5_STAT_SET(r->arg, arg);
    PS5_STAT_SET(r->which, (ps5_u32)which);
    __atomic_store_n(&r->so, (ps5_u64)(unsigned long)so, __ATOMIC_RELEASE);
    __atomic_add_fetch(&stats.upcall_live, 1u, __ATOMIC_RELAXED);
}

/* Frees an armed record: exactly one caller wins the armed -> releasing step, clears the fields and only then makes the record free (a claimer never sees a free record with fields still set, and a second
 * release of the same arming finds it releasing or free and does nothing, so it can never free a record that was re-armed in between). */
#ifdef LKL_SMP
static int upc_release_gen(struct upc_rec *r, ps5_u32 g)
{
#else
static void upc_release(struct upc_rec *r)
{
    ps5_u32 g = __atomic_load_n(&r->gen, __ATOMIC_RELAXED);
#endif

    if (UPC_STATE(g) != UPC_ARMED || !__atomic_compare_exchange_n(&r->gen, &g, g + 2u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
#ifdef LKL_SMP
        return 0;
#else
        return;
#endif
    __atomic_store_n(&r->so, 0, __ATOMIC_RELAXED);
    PS5_STAT_SET(r->fn, 0);
    PS5_STAT_SET(r->arg, 0);
    PS5_STAT_SET(r->which, 0);
    __atomic_store_n(&r->gen, g + 3u, __ATOMIC_RELEASE);            /* free, next lifetime */
    __atomic_sub_fetch(&stats.upcall_live, 1u, __ATOMIC_RELAXED);
#ifdef LKL_SMP
    return 1;
#endif
}

#ifdef LKL_SMP
static void upc_release(struct upc_rec *r)
{
    (void)upc_release_gen(r, __atomic_load_n(&r->gen, __ATOMIC_ACQUIRE));
}

/* An unrelated socket may release and rearm an inspected slot. Take only
 * the generation whose socket and selector matched. */
static unsigned upc_release_key(void *so, int which)
{
    unsigned n = 0;

    for (unsigned i = 0; i < PS5_FDNET_UPCALL_RECORDS; i++) {
        struct upc_rec *r = &upc[i];
        ps5_u32 g = __atomic_load_n(&r->gen, __ATOMIC_ACQUIRE);

        if (UPC_STATE(g) == UPC_ARMED &&
            __atomic_load_n(&r->so, __ATOMIC_ACQUIRE) == (ps5_u64)(unsigned long)so &&
            PS5_STAT_GET(r->which) == (ps5_u32)which)
            n += upc_release_gen(r, g);
    }
    return n;
}
#endif

/* The kernel destroys a socket by itself when its holder dies (an endpoint process killed: the kernel closes its descriptors; soclose -> sofree -> sbdestroy never calls soupcall_clear, so the sockbuf's callback
 * and argument vanish with the socket and the memory is reused), while the core's layer still closes ITS side later with a soupcall_clear on that address.  That clear finds no record named by the sockbuf and, before
 * this release, left the armed record behind forever: R29 left 18 of them and FINI refused for good (docs/PS5_FDNET_STALE_UPCALLS.md).  A sockbuf names exactly one record, so any record still armed for
 * (so, which) when the clear finds the sockbuf empty is stale: released here (slow path only: the table scan runs on a clear that found nothing). */
static void upc_release_stale(void *so, int which)
{
#ifdef LKL_SMP
    unsigned n = upc_release_key(so, which);

    if (n)
        __atomic_add_fetch(&stats.upcall_stale_released, n, __ATOMIC_RELAXED);
#else
    ps5_u32 i;

    for (i = 0; i < PS5_FDNET_UPCALL_RECORDS; i++)
        if (__atomic_load_n(&upc[i].so, __ATOMIC_RELAXED) == (ps5_u64)(unsigned long)so && upc[i].which == (ps5_u32)which && UPC_STATE(__atomic_load_n(&upc[i].gen, __ATOMIC_RELAXED)) == UPC_ARMED) {
            __atomic_add_fetch(&stats.upcall_stale_released, 1u, __ATOMIC_RELAXED);
            upc_release(&upc[i]);
        }
#endif
}

/* FINI refusal diagnostic: the armed records, `max` of them (the socket pointer is only printed, never dereferenced: it may be freed memory). */
void ps5_ad_fdnet_dump_armed(unsigned max)
{
    ps5_u32 i;
    unsigned shown = 0;

    for (i = 0; i < PS5_FDNET_UPCALL_RECORDS && shown < max; i++) {
        const ps5_u32 g = __atomic_load_n(&upc[i].gen, __ATOMIC_RELAXED);

        if (UPC_STATE(g) == UPC_ARMED) {
            shown++;
            lkl_printf("ps5: fdnet armed record %u so=%llx which=%u fn=%llx\n", (unsigned)i, (unsigned long long)__atomic_load_n(&upc[i].so, __ATOMIC_RELAXED), (unsigned)PS5_STAT_GET(upc[i].which), (unsigned long long)PS5_STAT_GET(upc[i].fn));
        }
    }
}

/* The kernel called ps5_upcall_dispatch from the wake path (CFI-checked thunk -> landing -> here) with the sockbuf mutex held.  A record that is not armed for this socket, or that changed
 * while it was read, is never called: the wake continues as if no upcall were set (SU_OK = 0, which keeps the registration and does not trigger the wake path's clear). */
int ps5_upcall_dispatch(void *so, void *recp, int waitflag)
{
    struct upc_rec *r = upc_at((ps5_u64)(unsigned long)recp);
    ps5_u64 fn, arg;
    ps5_u32 g;
    int ret;

    if (r == 0 || so == 0)
        goto stale;
    g = __atomic_load_n(&r->gen, __ATOMIC_ACQUIRE);
    if (UPC_STATE(g) != UPC_ARMED || __atomic_load_n(&r->so, __ATOMIC_ACQUIRE) != (ps5_u64)(unsigned long)so)
        goto stale;
    fn = PS5_STAT_GET(r->fn);
    arg = PS5_STAT_GET(r->arg);
#ifdef PS5_HOST_TEST
    if (ps5_upcall_test_hook != 0)
        ps5_upcall_test_hook();         /* the host test changes the record here: what another CPU's release/re-arm would do between the reads and the re-check */
#endif
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (fn == 0 || __atomic_load_n(&r->gen, __ATOMIC_RELAXED) != g)
        goto stale;
    __atomic_add_fetch(&stats.upcall_calls, 1u, __ATOMIC_RELAXED);
    ret = ((int (*)(void *, void *, int))(unsigned long)fn)(so, (void *)(unsigned long)arg, waitflag);
    if (ret == 1) {
        /* SU_ISCONNECTED: the wake path now clears the RECEIVE upcall itself (dis 0x924558-0x924565, selector constant 1): that arming is gone from the socket, so its record is released. */
#ifdef LKL_SMP
        (void)upc_release_key(so, SO_SEL_RCV);
#else
        ps5_u32 i;

        for (i = 0; i < PS5_FDNET_UPCALL_RECORDS; i++)
            if (__atomic_load_n(&upc[i].so, __ATOMIC_RELAXED) == (ps5_u64)(unsigned long)so && upc[i].which == (ps5_u32)SO_SEL_RCV)
                upc_release(&upc[i]);
#endif
    }
    return ret;
stale:
    __atomic_add_fetch(&stats.upcall_stale, 1u, __ATOMIC_RELAXED);
    return 0;
}

/* No Sony setter exists (R:G Q33).  Under the sockbuf's own mutex: record, callback (the routed thunk), argument (the record), then SB_UPCALL last (the wake path reads all three under the same lock,
 * dis 0x92451c-0x924555).  Refused, storing nothing, when the route is not installed (or its thunk is not in the CFI table) and when the record table is full.  Re-arming a sockbuf replaces its record. */
void ps5_ki_soupcall_set(void *so, int which, int (*func)(void *so, void *arg, int waitflag), void *arg)
{
    struct upc_rec *rec, *old;
    ps5_u64 thunk;
    char *sb;
    void *lock;

    thunk = ps5_cfi_thunk(PS5_ROUTE_UPCALL);
    if (!sel_ok(so, which) || func == 0 || thunk == 0 || !ps5_ad_fdnet_upcall_ok(thunk)) {
        PS5_STAT_INC(stats.refused);
        PS5_STAT_INC(stats.upcall_refused);
        lkl_printf("ps5: fdnet soupcall_set refused: which %d func %llx (invalid request, or the upcall route is not installed: thunk %llx)\n", which, (ps5_u64)func, thunk);
        return;
    }
    sb_geometry(so, which, &sb, &lock);
    raw.mtx_lock(lock, 0, 0, 0);
    rec = upc_claim();
    if (rec == 0) {
        raw.mtx_unlock(lock, 0, 0, 0);
        PS5_STAT_INC(stats.refused);
        PS5_STAT_INC(stats.upcall_refused);
        __atomic_add_fetch(&stats.upcall_full, 1u, __ATOMIC_RELAXED);
        lkl_printf("ps5: fdnet soupcall_set refused: which %d, all %d upcall records are armed\n", which, (int)PS5_FDNET_UPCALL_RECORDS);
        return;
    }
    old = *(volatile ps5_u64 *)(sb + SB_UPCALL_FN) == thunk ? upc_owned(*(volatile ps5_u64 *)(sb + SB_UPCALL_AR), so, which) : 0;
    upc_publish(rec, so, which, (ps5_u64)(unsigned long)func, (ps5_u64)(unsigned long)arg);
    *(volatile ps5_u64 *)(sb + SB_UPCALL_FN) = thunk;
    *(volatile ps5_u64 *)(sb + SB_UPCALL_AR) = (ps5_u64)(unsigned long)rec;
    __asm__ volatile("" ::: "memory");
    *(volatile ps5_u8 *)(sb + SB_FLAGS) |= SB_UPCALL_BIT;
    if (old != 0)
        upc_release(old);                                   /* re-armed: the sockbuf names the new record now */
    raw.mtx_unlock(lock, 0, 0, 0);
}

/* 0x534cc0(so, which) requires the caller to hold that sockbuf's lock (it locks nothing, dis 0x534cc0-0x534cf7).  The wake path calls the handler with the same lock held (entered with it,
 * handler at 0x924555, released at 0x924577), so when this returns no invocation of the old handler is running.  The record the sockbuf names (if it is armed for this exact socket and
 * selector) is released under the same lock; a second clear finds an empty slot and releases nothing. */
void ps5_ki_soupcall_clear(void *so, int which)
{
    struct upc_rec *rec;
    char *sb;
    void *lock;

    if (!sel_ok(so, which)) {
        PS5_STAT_INC(stats.refused);
        PS5_STAT_INC(stats.upcall_refused);
        lkl_printf("ps5: fdnet soupcall_clear refused: which %d\n", which);
        return;
    }
    sb_geometry(so, which, &sb, &lock);
    raw.mtx_lock(lock, 0, 0, 0);
    rec = upc_owned(*(volatile ps5_u64 *)(sb + SB_UPCALL_AR), so, which);
    raw.soupcall_clear(so, which);
    if (rec != 0)
        upc_release(rec);
    else
        upc_release_stale(so, which);                       /* the sockbuf does not name a record any more */
    raw.mtx_unlock(lock, 0, 0, 0);
}

/* The Sony 10.60 listener has no solisten union: its accept wake is the ordinary receive wake on so+0x88 (TCP listener 0x534acc -> 0x9244c0), so this is the
 * 11.4 form: set on the receive buffer, NULL clears it. */
void ps5_ki_solisten_upcall_set(void *so, int (*func)(void *so, void *arg, int waitflag), void *arg)
{
    if (func != 0)
        ps5_ki_soupcall_set(so, SO_SEL_RCV, func, arg);
    else
        ps5_ki_soupcall_clear(so, SO_SEL_RCV);
}
