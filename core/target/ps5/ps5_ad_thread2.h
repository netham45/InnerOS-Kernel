/*
 * ps5_ad_thread2.h - PS5 (retail 10.60) adapters for the thread-copy / single-thread / credential imports (package "thread2"):
 * `cpu_copy_thread`, `thread_single`, `endpoint_cred_set`.  Evidence table and console questions: docs/ps5_ad/thread2.md.
 * Position independent, no libc, no kernel call except through `struct ps5_ad_thread2_raw`.
 *
 *   cpu_copy_thread(td, td0)          Sony 0xa50c70, same two-argument shape.  The raw entry trusts the layout `cpu_thread_alloc` (0xa50ae0) gives every
 *     thread: td_pcb = A - 0x1c0, td_frame = A - 0x2d0 with A = kstack + (pages << 14) - round64(cpu_max_ext_state_size) (the user FPU area, which the
 *     raw copies from A(td0) to pcb(td) + 0x1c0).  The adapter proves that layout for BOTH threads before it calls the entry (a thread that does not have it
 *     would make the raw copy overrun, 0xa50c9b-0xa50cf4), otherwise it refuses: one ring line, nothing called.  The import is void, so the core cannot
 *     see a refusal: docs/ps5_ad/thread2.md says what the caller has to do about that.
 *   thread_single(p, mode)            Sony 0xb89350, same shape; it is the FreeBSD 11 algorithm (0 = single-threaded now or never threaded, 1 = another
 *     thread is already single-threading) with the PS5 mode numbers 0/1/2/3 (3 = SINGLE_ALLPROC, which FreeBSD 11 does not have).  The core only ever asks for
 *     SINGLE_EXIT (1); the adapter passes exactly that mode, and only when the caller meets the contract the raw code relies on and never checks: the
 *     caller is a thread of `p` and holds the proc lock (word at proc + 0x148), which the raw code drops and retakes around its waits (0xb8946e, 0xb89874).
 *   endpoint_cred_set(p, td, cred)    NOT a kernel entry (a loader thunk on every tier).  The adapter is the FreeBSD 11 thunk over the Sony entries:
 *     lock p (0x4eec40 on proc + 0x148), crhold(cred) (0x2f7590), old = proc_set_cred(p, held) (0x2f57a0: p_ucred is proc + 0x40, p_gen proc + 0x20c),
 *     old_td = td_ucred, td_ucred (td + 0x140) = crhold(p_ucred), unlock (0x4ef1d0), crfree(old_td), crfree(old) (0x2f57c0): the sequence of the kernel's own
 *     credential setup at 0x55d73e-0x55d805, with the two crfree after the unlock as in the FreeBSD thunk.  The thread's credential generation (td + 0x418) is
 *     left alone: userret compares it with p + 0x20c and the refresh 0xb88da0 re-synchronises (0x42bd02, 0x42cff8, 0x5119a8).
 *
 * A request outside the proven contract is REFUSED: one ring line, the import's own failure value (void / 1 / EINVAL), nothing called.
 */
#ifndef PS5_AD_THREAD2_H
#define PS5_AD_THREAD2_H

#include "ps5_abi.h"
#include "lkl_kimports.h"

/* Raw 10.60 entries (raw image offsets, text-relative; docs/ps5_ad/thread2.md carries the disassembly ranges). */
#define PS5_RAW_CPU_COPY_THREAD     0xa50c70ull   /* void cpu_copy_thread(td, td0) */
#define PS5_RAW_THREAD_SINGLE       0xb89350ull   /* int thread_single(p, mode) */
#define PS5_RAW_PROC_SET_CRED       0x2f57a0ull   /* struct ucred *proc_set_cred(p, newcred): returns the old p_ucred */
#define PS5_RAW_CRHOLD              0x2f7590ull   /* struct ucred *crhold(cred): lock add [cred], 1; returns cred */
#define PS5_RAW_CRFREE              0x2f57c0ull   /* void crfree(cred) */
#define PS5_RAW_MTX_LOCK            0x4eec40ull   /* void mtx_lock_flags_(lockword, opts, file, line) */
#define PS5_RAW_MTX_UNLOCK          0x4ef1d0ull   /* void mtx_unlock_flags_(lockword, opts, file, line) */
#define PS5_RAW_EXT_STATE_SIZE      0x39f5f08ull  /* u32 cpu_max_ext_state_size (data, text-relative: KNOWN_FACTS 55) */

/* struct thread (td) offsets */
#define PS5_T2_TD_PROC             0x008u
#define PS5_T2_TD_UCRED            0x140u         /* kabi thread_td_ucred = 320 */
#define PS5_T2_TD_PCB              0x3f8u         /* kabi thread_td_pcb = 1016 */
#define PS5_T2_TD_FRAME            0x460u         /* kabi thread_td_frame = 1120 */
#define PS5_T2_TD_KSTACK           0x470u         /* kabi thread_td_kstack = 1136 */
#define PS5_T2_TD_KSTACK_PAGES     0x478u         /* kabi thread_td_kstack_pages = 1144 (u32; one page = 16 KiB, shift 14) */
/* struct proc offsets */
#define PS5_T2_P_UCRED             0x040u         /* kabi proc_p_ucred = 64 */
#define PS5_T2_P_LOCK              0x148u         /* mutex word: kabi proc_p_mtx 0x130 + mtx_mtx_lock 0x18 */
/* thread_alloc layout (cpu_thread_alloc 0xa50ae0-0xa50b23) */
#define PS5_T2_PCB_SIZE            0x1c0u         /* bcopy length of the pcb (0xa50c8e); the user FPU area follows it */
#define PS5_T2_FRAME_BELOW_PCB     0x110u         /* sizeof(struct trapframe) = kabi sizeof_trapframe 272: frame = pcb - 0x110 */
#define PS5_T2_PAGE_SHIFT          14u
#define PS5_T2_FPU_ALIGN           64u
/* thread_single modes: FreeBSD 11 sys/proc.h numbers, identical on 10.60 (0xb893ac-0xb893d2); 3 is the PS5-only SINGLE_ALLPROC */
#define PS5_T2_SINGLE_EXIT         1
/* mutex word: owner thread pointer | MTX_RECURSED 1 | MTX_CONTESTED 2; unowned = 4 (0x4eec70-0x4eec7b lock, 0x4ef213-0x4ef223 unlock) */
#define PS5_T2_MTX_FLAGS           7ull

#define PS5_T2_EINVAL              22

struct ps5_ad_thread2_raw {
    void (*cpu_copy_thread)(void *td, void *td0);
    int (*thread_single)(void *p, int mode);
    void *(*proc_set_cred)(void *p, void *newcred);
    void *(*crhold)(void *cred);
    void (*crfree)(void *cred);
    void (*mtx_lock)(void *lockword, int opts, const char *file, int line);
    void (*mtx_unlock)(void *lockword, int opts, const char *file, int line);
    const volatile ps5_u32 *ext_state_size;
};

struct ps5_ad_thread2_stats {
    ps5_u32 copy_calls;         /* requests that reached the Sony entry */
    ps5_u32 copy_refused;
    ps5_u32 single_calls;
    ps5_u32 single_refused;
    ps5_u32 cred_calls;
    ps5_u32 cred_refused;
};

void ps5_ad_thread2_bind(const struct ps5_bases *b);                    /* text + raw offsets */
void ps5_ad_thread2_bind_raw(const struct ps5_ad_thread2_raw *raw);     /* host tests bind a scripted model */
void ps5_ad_thread2_get_raw(struct ps5_ad_thread2_raw *out);            /* what is bound (host tests compare with text + raw offset) */
void ps5_ad_thread2_install(struct lkl_kimports *imp);                  /* stores cpu_copy_thread, thread_single, endpoint_cred_set */
void ps5_ad_thread2_stats(struct ps5_ad_thread2_stats *out);

/* lkl_kimports.h signatures */
void ps5_ki_cpu_copy_thread(lki_ptr td, lki_ptr td0);
int ps5_ki_thread_single(lki_ptr p, int mode);
int ps5_ki_endpoint_cred_set(lki_ptr p, lki_ptr td, lki_ptr cred);

#endif
