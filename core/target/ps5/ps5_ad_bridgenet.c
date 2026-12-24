/*
 * ps5_ad_bridgenet.c - see ps5_ad_bridgenet.h and docs/ps5_ad/bridgenet.md (every constant below carries its evidence in that table: `dis A-B` = kernel_1060.bin,
 * raw image offsets, capstone via build/ps5core-work/kdis.py).  Position independent, no libc, no recursion, nothing sleeps except through the Sony entries
 * themselves.
 */
#include "ps5_ad_bridgenet.h"
#include "ps5_fw.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) bn_u64a;
#define U64(p) (*(bn_u64a *)&(p))

static struct ps5_bridgenet_raw raw;
static struct ps5_bridgenet_stats stats;

#define E_FAULT  14
#define E_INVAL  22

#define AF_UNIX_DOMAIN ps5_fw(PS5_FW_PS5_CONST_AF_UNIX_DOMAIN) /*  dis 0x5558fe-0x55590f (kern_socket: domain 1 selects the DTYPE 0xf below) */
#define SOCK_CLOEXEC_BIT ps5_fw(PS5_FW_PS5_CONST_SOCK_CLOEXEC_BIT) /*  dis 0x5576ba-0x5576c5: both type flag bits are removed from the type passed to socreate */
#define SOCK_NONBLOCK_BIT ps5_fw(PS5_FW_PS5_CONST_SOCK_NONBLOCK_BIT) /*  dis 0x5576ad-0x5576b4, 0x5576c1: bit 29 -> fflag bit 2 (>> 27) */
#define SOCK_DGRAM_TYPE ps5_fw(PS5_FW_PS5_CONST_SOCK_DGRAM_TYPE) /*  dis 0x557834 (cmp r12d, 2) */
#define O_CLOEXEC_FLAG ps5_fw(PS5_FW_PS5_CONST_O_CLOEXEC_FLAG) /*  dis 0x7481eb-0x748210: finstall stores (flags >> 20) & 1 into the table entry's flag byte (+0x30), the byte FIOCLEX sets (0x5147df-0x5147f0) */
#define FALLOC_TAG ps5_fw(PS5_FW_PS5_CONST_FALLOC_TAG) /*  dis 0x557718, 0x557742: r8d of both falloc calls of the socketpair body (kern_socket passes 6, 0x555894) */
#define DTYPE_UNIX ps5_fw(PS5_FW_PS5_CONST_DTYPE_UNIX) /*  dis 0x557882: edx of both finit calls */
#define FFLAG_RW ps5_fw(PS5_FW_PS5_CONST_FFLAG_RW) /*  dis 0x55787e: or r15d, 3 */
#define FFLAG_NONBLOCK ps5_fw(PS5_FW_PS5_CONST_FFLAG_NONBLOCK) /*  dis 0x5576c1 (0x20000000 >> 27) and 0x51482a (FIONBIO sets f_flag |= 4) */
#define PR_CONNREQUIRED ps5_fw(PS5_FW_PS5_CONST_PR_CONNREQUIRED) /*  dis 0x557855: test byte [proto + 0x12], 4 */
#define FIONBIO_COM ps5_fw(PS5_FW_PS5_CONST_FIONBIO_COM) /*  dis 0x5578fd, 0x557940 (the body's own ioctl) and 0x514817 (kern_ioctl's case) */
#define FGET_READ ps5_fw(PS5_FW_PS5_CONST_FGET_READ) /*  dis 0x7498b4-0x7498bd: fget_read = 0x749750 with ecx = 1 */
#define FGET_WRITE ps5_fw(PS5_FW_PS5_CONST_FGET_WRITE) /*  dis 0x7498d4-0x7498dd: fget_write = 0x749750 with ecx = 2 */

#define SO_PCB ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_PCB) /*  dis 0x55785f-0x557867: so->so_pcb */
#define SO_PROTO ps5_fw(PS5_FW_PS5_OFF_SOCKET_SO_PROTO) /*  dis 0x557851: so->so_proto */
#define PROTO_FLAGS ps5_fw(PS5_FW_PS5_OFF_PROTOSW_FLAGS) /*  dis 0x557855: byte holding PR_CONNREQUIRED */
#define FILE_DATA ps5_fw(PS5_FW_KABI_OFFSET_FILE_F_DATA) /*  dis 0x55774e, 0x5577de: f_data */
#define FILE_COUNT ps5_fw(PS5_FW_PS5_OFF_FILE_F_COUNT) /*  dis 0x557771-0x55777b: the inlined drop (lock xadd dword [fp+0x28], -1) */
#define TD_UCRED ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_UCRED) /*  dis 0x5576d3: socreate's fifth argument */

#define SET_RAW(f) raw.f = r->f
#define SET_RAW_TO(f) r->f = raw.f

static int (*mbuf_pause)(const char *wmesg, lki_sbt sbt, lki_sbt pr, int flags);

void ps5_ad_bridgenet_bind_raw(const struct ps5_bridgenet_raw *r)
{
    SET_RAW(fget);
    SET_RAW(fdrop_last);
    SET_RAW(dofileread);
    SET_RAW(dofilewrite);
    SET_RAW(socreate);
    SET_RAW(soclose);
    SET_RAW(soconnect2);
    SET_RAW(falloc);
    SET_RAW(fdclose);
    SET_RAW(finit);
    SET_RAW(unp_peercred);
    SET_RAW(kern_ioctl);
    SET_RAW(kern_close);
    SET_RAW(m_get2);
    SET_RAW(socketops);
}

void ps5_ad_bridgenet_raw_get(struct ps5_bridgenet_raw *r)
{
    SET_RAW_TO(fget);
    SET_RAW_TO(fdrop_last);
    SET_RAW_TO(dofileread);
    SET_RAW_TO(dofilewrite);
    SET_RAW_TO(socreate);
    SET_RAW_TO(soclose);
    SET_RAW_TO(soconnect2);
    SET_RAW_TO(falloc);
    SET_RAW_TO(fdclose);
    SET_RAW_TO(finit);
    SET_RAW_TO(unp_peercred);
    SET_RAW_TO(kern_ioctl);
    SET_RAW_TO(kern_close);
    SET_RAW_TO(m_get2);
    SET_RAW_TO(socketops);
}

void ps5_ad_bridgenet_bind(const struct ps5_bases *b)
{
    struct ps5_bridgenet_raw r;

    r.fget = (int (*)(void *, int, void **, int))(ps5_fw_text(PS5_FW_KIMPORTS_FGET, b));
    r.fdrop_last = (int (*)(void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_FDROP_LAST, b));
    r.dofileread = (int (*)(void *, int, void *, void *, long long, int))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_DOFILEREAD, b));
    r.dofilewrite = (int (*)(void *, int, void *, void *, long long, int))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_DOFILEWRITE, b));
    r.socreate = (int (*)(int, void **, int, int, void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_SOCREATE, b));
    r.soclose = (int (*)(void *))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_SOCLOSE, b));
    r.soconnect2 = (int (*)(void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_SOCONNECT2, b));
    r.falloc = (int (*)(void *, void **, int *, int, int, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_FALLOC, b));
    r.fdclose = (int (*)(void *, void *, int))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_FDCLOSE, b));
    r.finit = (void (*)(void *, int, int, void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_FINIT, b));
    r.unp_peercred = (void (*)(void *, void *, void *, void *))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_UNP_PEERCRED, b));
    r.kern_ioctl = (int (*)(void *, int, unsigned long, void *))(ps5_fw_text(PS5_FW_KIMPORTS_KERN_IOCTL, b));
    r.kern_close = (int (*)(void *, int))(ps5_fw_text(PS5_FW_KIMPORTS_KERN_CLOSE, b));
    r.m_get2 = (void *(*)(int, int, short, int))(ps5_fw_text(PS5_FW_PS5_FUNC_BRIDGENET_M_GET2, b));
    r.socketops = ps5_fw_text(PS5_FW_PS5_DATA_BRIDGENET_SOCKETOPS, b);
    ps5_ad_bridgenet_bind_raw(&r);
}

void ps5_ad_bridgenet_install(struct lkl_kimports *imp)
{
    U64(imp->kern_socketpair) = (ps5_u64)ps5_ki_kern_socketpair;
    U64(imp->kern_writev) = (ps5_u64)ps5_ki_kern_writev;
    U64(imp->kern_readv) = (ps5_u64)ps5_ki_kern_readv;
    U64(imp->m_get2) = (ps5_u64)ps5_ki_m_get2;
    mbuf_pause = imp->pause_sbt;
}

void ps5_ad_bridgenet_stats(struct ps5_bridgenet_stats *out)
{
    PS5_STATS_READ(out, stats);
}

/* The inlined drop of every Sony syscall body that holds a reference (dis 0x5139bf-0x5139d0, 0x513fda-0x513ff0, 0x557771-0x557787): atomic decrement, the
 * destructor only when this was the last reference. */
static void file_drop(void *td, void *fp)
{
    if (__atomic_fetch_sub((int *)((char *)fp + FILE_COUNT), 1, __ATOMIC_SEQ_CST) == 1)
        (void)raw.fdrop_last(fp, td);
}

/* ---- readv / writev ---- */

/* The tail of sys_readv with the iovec copy-in removed (dis 0x513920-0x5139d5): fget_read (0x7498b0 -> 0x749750 mode 1), the read dispatcher 0x513a10 with
 * offset -1 (the descriptor's own position, 0x5139a4) and flags 0 (0x5139ab), the inline drop.  The dispatcher stores `uio_td`, `uio_rw = UIO_READ`,
 * `uio_offset` itself (dis 0x513a2f-0x513a47), returns 0 at once for a zero resid (0x513a21), maps a partial transfer stopped by EINTR/ERESTART/EWOULDBLOCK to success
 * (0x513abc-0x513ad9) and writes the byte count to td+0x408 (0x513b06).  The KTRACE hooks of the dispatcher (0xb033b0) are the Sony body's own. */
int ps5_ki_kern_readv(void *td, int fd, void *uio)
{
    void *fp = 0;
    int e;

    if (uio == 0)
        return E_INVAL;                 /* the dispatcher stores through it first (dis 0x513a21) */
    e = raw.fget(td, fd, &fp, FGET_READ);
    if (e != 0)
        return e;                       /* EBADF: bad descriptor or no FREAD (dis 0x749814, 0x749852-0x749869) */
    e = raw.dofileread(td, fd, fp, uio, -1, 0);
    file_drop(td, fp);
    return e;
}

/* The tail of sys_writev (dis 0x513f40-0x513ff5): fget_write (0x7498d0 -> 0x749750 mode 2), the write dispatcher 0x514030 with offset -1 and flags 0, the inline
 * drop.  The dispatcher sets `uio_rw = UIO_WRITE`, `uio_td`, `uio_offset` (0x51405f-0x51406a) and queues SIGPIPE (proc mutex word proc+0x148, tdsignal) for a
 * non-socket file that failed EPIPE (0x5141e9-0x514233); sockets (f_type 2 / 0xf / 0x12) get theirs from the socket write op 0x431640, which skips it when
 * so_options & SO_NOSIGPIPE (0x431672: byte [so+9] & 8) is set. */
int ps5_ki_kern_writev(void *td, int fd, void *uio)
{
    void *fp = 0;
    int e;

    if (uio == 0)
        return E_INVAL;                 /* the dispatcher stores through it first (dis 0x51405f) */
    e = raw.fget(td, fd, &fp, FGET_WRITE);
    if (e != 0)
        return e;                       /* EBADF: bad descriptor or no FWRITE (dis 0x749814, 0x749852-0x749869) */
    e = raw.dofilewrite(td, fd, fp, uio, -1, 0);
    file_drop(td, fp);
    return e;
}

/* ---- socketpair ---- */

/* kern_socketpair from the pieces the Sony body 0x557650 calls, in its order (the body ends by copying the two descriptors to a user pointer, 0x5579a2-0x5579ae,
 * which fails EFAULT for a kernel address, dis 0x28e420-0x28e455: that tail is replaced by the store into the caller's kernel array).
 *   1. socreate x2 (0x5576dd, 0x557700): failure closes what exists (0x5577a1-0x5577b1).
 *   2. falloc x2 (0x557723, 0x557753) with tag 0xb; the file's f_data is set to the socket right after each (0x55774e, 0x5577de).  The flags argument is
 *      O_CLOEXEC when the type carries SOCK_CLOEXEC: the Sony body passes 0 (0x55771e, 0x557751) and so drops the flag, but falloc forwards it to finstall, which
 *      honours it (0x7482f1-0x748305, 0x7481eb-0x748210); this adapter passes it (the FreeBSD contract the core relies on).
 *   3. soconnect2(so1, so2) (0x5577e5-0x5577f2), then DGRAM: soconnect2(so2, so1) (0x55783a-0x557849); otherwise a PR_CONNREQUIRED protocol copies the peer credentials
 *      (0x557855-0x55786e: unp_copy_peercred(td, unp1, unp2, unp1)).  Failure unwinds the files (fdclose + drop, 0x5577f6-0x55782f, 0x55775f-0x557787) and then
 *      closes the sockets themselves (they are not owned by a file yet: f_ops is still the bad-file table).
 *   4. finit x2 (0x557890, 0x5578a7), then FIONBIO on both when SOCK_NONBLOCK was asked: the body calls the file's own ioctl op through f_ops (0x5578d0-0x557943);
 *      kern_ioctl 0x514690 is that same operation by descriptor (it sets f_flag bit 2 and calls the op, 0x514817-0x51482f, 0x51486c-0x5148c3) and avoids
 *      re-implementing the CFI range check on the op pointer.
 *   5. drop the two caller references (0x557945-0x557983).  A failed FIONBIO closes both descriptors with kern_close like the body's failed copyout (0x5579c5, 0x5579d0).
 * The body's hook for threads with byte [curthread+0xef] bit 0 set (0x483510, a per-thread audit record), the user-access hook 0xc16230 and the
 * socket-descriptor accounting of kern_socket (so+0x440, 0xc32420) are not reproduced: none changes sockets, files or descriptors. */
int ps5_ki_kern_socketpair(void *td, int domain, int type, int protocol, int *rsv)
{
    void *so1 = 0, *so2 = 0, *fp1 = 0, *fp2 = 0;
    void *cred;
    int fd1 = -1, fd2 = -1, e, one = 1;
    ps5_u32 t = (ps5_u32)type;
    int st = (int)(t & ~(SOCK_CLOEXEC_BIT | SOCK_NONBLOCK_BIT));
    int oflag = (t & SOCK_CLOEXEC_BIT) != 0 ? O_CLOEXEC_FLAG : 0;
    int nb = (t & SOCK_NONBLOCK_BIT) != 0;
    int fflag = FFLAG_RW | (nb ? FFLAG_NONBLOCK : 0);

    if (rsv == 0)
        return E_FAULT;
    if (domain != (int)AF_UNIX_DOMAIN) {
        PS5_STAT_INC(stats.refused);
        lkl_printf("ps5: bridgenet kern_socketpair refused: domain %d (the Sony body hardcodes the AF_UNIX descriptor type)\n", domain);
        return PS5_BRIDGENET_ENOSYS;
    }
    cred = *(void *volatile *)((char *)td + TD_UCRED);
    e = raw.socreate(domain, &so1, st, protocol, cred, td);
    if (e != 0)
        return e;
    e = raw.socreate(domain, &so2, st, protocol, cred, td);
    if (e != 0) {
        (void)raw.soclose(so1);
        return e;
    }
    e = raw.falloc(td, &fp1, &fd1, oflag, FALLOC_TAG, 0);
    if (e != 0)
        goto close_socks;
    *(void *volatile *)((char *)fp1 + FILE_DATA) = so1;
    e = raw.falloc(td, &fp2, &fd2, oflag, FALLOC_TAG, 0);
    if (e != 0)
        goto close_file1;
    *(void *volatile *)((char *)fp2 + FILE_DATA) = so2;
    e = raw.soconnect2(so1, so2);
    if (e == 0) {
        if (st == (int)SOCK_DGRAM_TYPE) {
            e = raw.soconnect2(so2, so1);
        } else {
            char *proto = *(char *volatile *)((char *)so1 + SO_PROTO);

            if ((*(volatile ps5_u8 *)(proto + PROTO_FLAGS) & PR_CONNREQUIRED) != 0) {
                void *unp1 = *(void *volatile *)((char *)so1 + SO_PCB);
                void *unp2 = *(void *volatile *)((char *)so2 + SO_PCB);

                raw.unp_peercred(td, unp1, unp2, unp1);
            }
        }
    }
    if (e != 0) {
        (void)raw.fdclose(td, fp2, fd2);
        file_drop(td, fp2);
        goto close_file1;
    }
    raw.finit(fp1, fflag, DTYPE_UNIX, so1, (void *)raw.socketops);
    raw.finit(fp2, fflag, DTYPE_UNIX, so2, (void *)raw.socketops);
    if (nb) {
        e = raw.kern_ioctl(td, fd1, FIONBIO_COM, &one);
        if (e == 0)
            e = raw.kern_ioctl(td, fd2, FIONBIO_COM, &one);
    }
    file_drop(td, fp1);
    file_drop(td, fp2);
    if (e != 0) {
        (void)raw.kern_close(td, fd1);
        (void)raw.kern_close(td, fd2);     /* the files own the sockets now: nothing else to free */
        return e;
    }
    rsv[0] = fd1;
    rsv[1] = fd2;
    PS5_STAT_INC(stats.socketpairs);
    return 0;

close_file1:
    (void)raw.fdclose(td, fp1, fd1);
    file_drop(td, fp1);
close_socks:
    (void)raw.soclose(so2);
    (void)raw.soclose(so1);
    return e;
}

/* ---- mbuf ---- */

/* 0x4683d0 is FreeBSD 11's m_get2 (size <= MLEN without a packet header: the mbuf zone; <= 0x800: the packet+cluster zone; <= 0x2000: mbuf + jumbo page; else
 * NULL, dis 0x4683f4-0x468490) and is what the Sony sendit calls for its control mbuf (0x557ba4-0x557bb6: edi = size, esi = 2 = M_WAITOK, edx = 0xe = MT_CONTROL,
 * ecx = 0), followed by the same `m_len = size` / data-pointer use the core makes through the kabi (mbuf+0x18, +0x10: 0x557bbb, 0x557bcf).
 * An M_WAITOK request (the core's control messages) does not sleep in the page allocator: M_NOWAIT, drawing on the kernel's page reserve like the core's
 * channel sends (ps5_ad_fdnet.c), again after a 1 ms pause until it is there.  Every other request is forwarded untouched. */
void *ps5_ki_m_get2(int size, int how, short type, int flags)
{
    void *m;

    if ((how & 0x0002 /* M_WAITOK */) == 0 || size > 0x2000 /* too big for any mbuf: NULL at once */)
        return raw.m_get2(size, how, type, flags);
    for (;;) {
        m = raw.m_get2(size, (how & ~0x0002) | 0x0401 /* M_NOWAIT | M_USE_RESERVE */, type, flags);
        if (m != 0)
            return m;
        (void)mbuf_pause("lklmbuf", (lki_sbt)((1000000ull << 32) / 1000000000ull), 0, 0);
    }
}
