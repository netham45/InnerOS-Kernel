/* Private lease snapshot layouts shared by lease.c and native layout tests.
 * Mirrors of kernel/arch/lkl/include/asm/cpu_acct.h (a Linux header the core cannot include); sizes are asserted.
 * Keep this header freestanding; it defines no storage or host operations.
 */
#ifndef LKL_LEASE_INTERNAL_H
#define LKL_LEASE_INTERNAL_H
#include "lkl_core_abi.h"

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
};
_Static_assert(sizeof(struct k_holdhist) == 8 + 2 * 8 * HIST_KINDS * HIST_BUCKETS + 5 * 8, "holdhist mirror");
_Static_assert(sizeof(struct k_peek) == 160, "peek mirror");

int lkl_cpu_lease_peek(struct k_peek *out);
int lkl_cpu_lease_peek_cpu(int cpu, struct k_peek *out);
#if LKL_SMP
unsigned int lkl_ncpus(void);
int lkl_cpu_token_acct_snapshot(unsigned int cpu, struct lkl_snap_lease_cpu_acct *out);
#endif

#endif
