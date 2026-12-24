/* Private lease snapshot layouts shared by lease.c and native layout tests.
 * Mirrors of kernel/arch/lkl/include/asm/cpu_acct.h (a Linux header the core cannot include); sizes are asserted.
 * Keep this header freestanding; it defines no storage or host operations.
 */
#ifndef LKL_LEASE_INTERNAL_H
#define LKL_LEASE_INTERNAL_H
#include "lkl_core_abi.h"
#include "lkl_target.h"

#define HIST_KINDS   LKL_LEASE_KINDS
#define HIST_BUCKETS LKL_LEASE_HIST
struct k_holdhist {
    lkl_u64 version;
    lkl_u64 count[HIST_KINDS][HIST_BUCKETS];
    lkl_u64 tsc[HIST_KINDS][HIST_BUCKETS];
    lkl_u64 max_tsc, max_kind, max_key, max_switches;
    lkl_u64 switches;
};
struct k_peek {
    lkl_u64 version, owner, count, sleepers, reserved, handoffs, held_ms, hold_hint, pc, caller_pc, switches;
    lkl_s32 cur_pid;
    lkl_u32 cur_state, cur_key, irq_flags;
    char cur_comm[16];
    lkl_u64 hostop_ph, hostop_ip, hostop_a, hostop_b, hostop_ms;
    lkl_u64 irq_pend_ms, irq_events, irq_carrier;
};
_Static_assert(sizeof(struct k_holdhist) == 8 + 2 * 8 * HIST_KINDS * HIST_BUCKETS + 5 * 8, "holdhist mirror");
_Static_assert(sizeof(struct k_peek) == 184, "peek mirror");

#if defined(LKL_PF) && LKL_PF && LKL_SMP && LKL_TARGET_LEASE_STACKS
/* Mirror of the asynchronous holder stack ring in asm/cpu_acct.h. */
#define LEASE_STACK_DEPTH 10u
#define LEASE_STACK_RING 64u
struct k_lease_stack_entry {
    lkl_u64 tsc, pc[LEASE_STACK_DEPTH];
    lkl_u32 key, n;
    char comm[16];
};
struct k_lease_stack_ring {
    lkl_u64 version, requested, taken, missed, wr;
    struct k_lease_stack_entry ring[LEASE_STACK_RING];
};
_Static_assert(sizeof(struct k_lease_stack_entry) == 112 &&
               sizeof(struct k_lease_stack_ring) == 40 + LEASE_STACK_RING * 112,
               "holder stack ring mirror");
#endif

int lkl_cpu_lease_peek(struct k_peek *out);
int lkl_cpu_lease_peek_cpu(int cpu, struct k_peek *out);
#if LKL_SMP
unsigned int lkl_ncpus(void);
int lkl_cpu_token_acct_snapshot(unsigned int cpu, struct lkl_snap_lease_cpu_acct *out);
int lkl_lease_free_watch_get(unsigned int cpu, lkl_u64 *cur_ms, lkl_u64 *max_ms, lkl_u64 *reports, lkl_u64 *irq_pend_max_ms);
unsigned int lkl_irq_resteer_cpu(int cpu);       /* kernel irq.c: re-deliver the device IRQs queued to a CPU through any free token */
#endif

#endif
