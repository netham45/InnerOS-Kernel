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
