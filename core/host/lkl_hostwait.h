/*
 * lkl_hostwait.h - the publish side of the blk host-call wait sampler (core/target/ps5/ps5_hostwait.c, docs/PS5_FIRST_CORE_RUN.md "Host-call wait sampler").
 *
 * A blk worker brackets every host file call (kern_preadv / kern_pwritev / kern_fsync) with lkl_hw_enter() / lkl_hw_leave(): it publishes {op, start tsc, its struct thread pointer} in
 * one of LKL_HW_SLOTS slots, lock-free (one CAS to claim a slot, plain stores, a release store of an odd sequence number; leave stores the next even number and frees the claim).
 * The sampler reads a slot with the usual sequence check, so a torn read is refused, never used.  The worker does no work when the sampler is off (core BOOT pf= without core_hostwait,
 * or a build without PF): one relaxed load.  Nothing here changes how the disk backend does I/O.
 */
#ifndef LKL_HOSTWAIT_H
#define LKL_HOSTWAIT_H

#include "lkl_target.h"
#include "lkl_core_abi.h"

enum { LKL_HW_NONE, LKL_HW_READ, LKL_HW_WRITE, LKL_HW_FSYNC, LKL_HW_GPUSEND, LKL_HW_OPS };   /* GPUSEND: the gpu worker's send to the renderer */

#if LKL_TARGET_PF

#define LKL_HW_SLOTS 32u

struct lkl_hw_slot {
    lkl_u32 claim;                  /* 0 free, 1 owned by one worker */
    lkl_u32 seq;                    /* odd while the owner is inside the host call */
    lkl_u64 tsc;                    /* rdtsc at entry */
    lkl_u64 td;                     /* the owner's struct thread pointer */
    lkl_u32 op, pad;
} __attribute__((aligned(64)));

struct lkl_hw_pub {
    lkl_u32 on;                     /* the sampler is running (set/cleared by ps5_hostwait.c) */
    lkl_u32 pad;
    lkl_u64 calls[LKL_HW_OPS];      /* host calls that finished per op since the window began (counted at leave, with their time) */
    lkl_u64 host_tsc[LKL_HW_OPS];   /* cycles those calls spent inside the host call */
    lkl_u64 lost;                   /* entries that found every slot taken */
    struct lkl_hw_slot slot[LKL_HW_SLOTS];
};
extern struct lkl_hw_pub lkl_hw_pub;

static inline int lkl_hw_enter(unsigned op, void *td)
{
    unsigned i, n = (unsigned)(((unsigned long)td >> 8) % LKL_HW_SLOTS);

    if (__builtin_expect(!__atomic_load_n(&lkl_hw_pub.on, __ATOMIC_RELAXED), 1))
        return -1;
    for (i = 0; i < LKL_HW_SLOTS; i++, n = (n + 1) % LKL_HW_SLOTS) {
        struct lkl_hw_slot *s = &lkl_hw_pub.slot[n];
        lkl_u32 free = 0;

        if (__atomic_load_n(&s->claim, __ATOMIC_RELAXED) ||
            !__atomic_compare_exchange_n(&s->claim, &free, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            continue;
        __atomic_store_n(&s->tsc, __builtin_ia32_rdtsc(), __ATOMIC_RELAXED);
        __atomic_store_n(&s->td, (lkl_u64)(unsigned long)td, __ATOMIC_RELAXED);
        __atomic_store_n(&s->op, op, __ATOMIC_RELAXED);
        __atomic_store_n(&s->seq, s->seq + 1u, __ATOMIC_RELEASE);
        return (int)n;
    }
    __atomic_fetch_add(&lkl_hw_pub.lost, 1, __ATOMIC_RELAXED);
    return -1;
}

static inline void lkl_hw_leave(int slot)
{
    struct lkl_hw_slot *s;
    lkl_u64 t;

    if (slot < 0)
        return;
    s = &lkl_hw_pub.slot[slot];
    t = __builtin_ia32_rdtsc();
    __atomic_fetch_add(&lkl_hw_pub.calls[s->op], 1, __ATOMIC_RELAXED);
    if (t >= s->tsc)
        __atomic_fetch_add(&lkl_hw_pub.host_tsc[s->op], t - s->tsc, __ATOMIC_RELAXED);
    __atomic_store_n(&s->seq, s->seq + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s->claim, 0, __ATOMIC_RELEASE);
}

#else

static inline int lkl_hw_enter(unsigned op, void *td) { (void)op; (void)td; return -1; }
static inline void lkl_hw_leave(int slot) { (void)slot; }

#endif

#endif /* LKL_HOSTWAIT_H */
