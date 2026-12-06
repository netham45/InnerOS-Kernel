/*
 * ps5_ad_signal.h - PS5 (retail 10.60) adapters for the core's two signal imports: tdsignal and kern_sigaction.
 * Evidence for every constant: docs/ps5_ad/signal.md (raw image offsets of kernel_1060.bin, text-relative).
 *
 *   tdsignal(td, sig)                       Sony 0x5877a0(td, sig), same call shape; the adapter refuses what the producer would corrupt or silently drop
 *                                           (a proc lock the caller does not own, a signal outside 1..128).
 *   kern_sigaction(td, sig, act, oact, 0)   Sony has NO kernel-pointer entry: 0x583680(td, uap) is the sigaction SYSCALL body and copyin/copyouts the 0x20-byte
 *                                           action through USER pointers.  The adapter stages the action in a core-owned scratch page that is mapped in the
 *                                           CALLING thread's address space (callback struct below), builds the 0x18-byte uap in its own frame and calls the body.
 *
 * Raw entries are reached through `struct ps5_sig_raw` (bound to text + offset by ps5_ad_signal_bind, to mocks by tests/ps5_ad_signal_host.c).
 */
#ifndef PS5_AD_SIGNAL_H
#define PS5_AD_SIGNAL_H

#include "ps5_abi.h"
#include "lkl_kimports.h"

/* Raw 10.60 entries (docs/ps5_ad/signal.md). */
#define PS5_RAW_TDSIGNAL     0x5877a0ull   /* void tdsignal(td, sig): stack ksiginfo {signo, code = SI_KERNEL 0x10006} -> producer 0x586af0([td+8], td, sig, &ksi) */
#define PS5_RAW_SIGACTION    0x583680ull   /* int sigaction(td, uap): uap = { int sig @0; user act* @8; user oact* @0x10 }; returns errno */

#define PS5_SIG_NSIG         128u          /* signals 1..128: the producer and the sigaction body both reject sig-1 >= 0x80 (0x586b0b-0x586b1d, 0x583700-0x583707) */
#define PS5_SIG_ACTSIZE      0x20u         /* sizeof(struct sigaction): copyin/copyout length (0x5836e3, 0x583b47); handler @0, flags @8, mask @0xc (16 bytes) */
#define PS5_SIG_SCRATCH_USE  0x40u         /* bytes of the scratch page used: action in at +0, old action out at +0x20 */
#define PS5_SIG_OFF_ACT      0u
#define PS5_SIG_OFF_OLD      0x20u
#define PS5_SIG_USER_LIMIT   0x800000000000ull  /* copyin/copyout reject a user range whose end exceeds this (0x28e51e-0x28e52b, 0x28e448-0x28e455) */
#define PS5_SIG_PAGE         16384u        /* the scratch mapping is one 16 KiB page (PS5 granule): the used bytes must not leave it */
#define PS5_PROC_LOCK_WORD   0x148u        /* proc + 0x148: p_mtx 0x130 + mtx_lock 0x18; what the Sony entries lock (0x58374c-0x58375a) */
#define PS5_MTX_FLAGMASK     7ull          /* low three bits of a lock word are flags, the rest is the owner (0x4eed92-0x4eed99, unowned == 4 at 0x4eec70) */

struct ps5_sig_uap {                       /* sigaction_args: amd64 syscall argument record, one register-sized slot per argument */
    ps5_u32 sig;
    ps5_u32 pad;
    ps5_u64 act;                           /* USER address of the 0x20-byte action, or 0 */
    ps5_u64 oact;                          /* USER address the old action is copied out to, or 0 */
};

struct ps5_sig_raw {
    void (*tdsignal)(void *td, int sig);
    int (*sigaction)(void *td, struct ps5_sig_uap *uap);
};

/*
 * The scratch page, supplied by the core (core/proc owns the endpoint vmspace).  Contract of `map`:
 *   - maps ONE 16 KiB page, read/write, RESIDENT and WIRED (a copyin/copyout against it must neither fault nor sleep on a fault), into the address space
 *     of the calling thread (the Sony body copies through the CURRENT pmap, never td's), at a user address below 0x800000000000 and outside every range
 *     the Linux guest can map;
 *   - returns 0 and stores *kva (a kernel virtual address of the page's first byte, readable/writable by the adapter) and *uva (the user address of the SAME
 *     byte).  kva and uva must have the same offset inside the 16 KiB page and 0x40 bytes from them must lie inside it;
 *   - the page belongs to the caller until `unmap`; one outstanding map per call, the core serialises concurrent users of a shared page itself.
 *   - returns a nonzero errno on failure (passed on unchanged as the kern_sigaction result).
 * `unmap` marks the end of one use: it is called exactly once per successful `map`, also after an error of the Sony body, and the adapter touches neither
 * address afterwards.  The core MAY keep the mapping alive across calls (e.g. unmap for real once, after the 124 registrations of an endpoint start) as long as
 * the next `map` hands out a usable pair again.  The mapping needs no Linux-visible footprint after the last use.
 */
struct ps5_sig_scratch {
    int (*map)(void *ctx, void **kva, ps5_u64 *uva);
    void (*unmap)(void *ctx);
    void *ctx;
};

struct ps5_ad_signal_stats {
    ps5_u32 tdsignal_calls;                /* calls that reached the Sony entry */
    ps5_u32 tdsignal_refused;
    ps5_u32 sigaction_calls;               /* calls that reached the Sony body */
    ps5_u32 sigaction_refused;             /* requests refused without calling it (flags, no scratch, contract violation) */
    ps5_u32 scratch_maps;
};

/* text-relative raw offsets -> function pointers; `scratch` may be NULL and be supplied later by ps5_ad_signal_set_scratch. */
void ps5_ad_signal_bind(const struct ps5_bases *b, const struct ps5_sig_scratch *scratch);
void ps5_ad_signal_bind_raw(const struct ps5_sig_raw *raw, const struct ps5_sig_scratch *scratch);   /* tests */
void ps5_ad_signal_set_scratch(const struct ps5_sig_scratch *scratch);                                /* NULL withdraws it: kern_sigaction refuses again */
void ps5_ad_signal_install(struct lkl_kimports *imp);
void ps5_ad_signal_stats(struct ps5_ad_signal_stats *out);

/* kimports-shaped adapters (lkl_kimports.h signatures). */
void ps5_ki_tdsignal(void *td, int sig);
int ps5_ki_kern_sigaction(void *td, int sig, const void *act, void *oact, int flags);

#ifdef PS5_HOST_TEST
extern void *ps5_host_curthread;        /* the thread `%gs:0` stands for in the host harness */
#endif

#endif
