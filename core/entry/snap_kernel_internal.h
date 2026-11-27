/* Private LKL snapshot layouts shared by snap_kernel.c and native layout tests.
 * Linux headers cannot be included in the core: these are its existing mirrors
 * of kernel/arch/lkl/include/asm/{cpu_acct,ext_user,external_tasks}.h.
 * Keep this header freestanding; it defines no storage or host operations.
 */
#ifndef LKL_SNAP_KERNEL_INTERNAL_H
#define LKL_SNAP_KERNEL_INTERNAL_H
#include "lkl_core_abi.h"

struct k_cpu_acct {                 /* struct lkl_cpu_acct_snapshot */
    lkl_u64 version;
    lkl_u64 gets, waits, wait_tsc, max_waiters;
    lkl_u64 holds[LKL_SNAP_ACCT_HOLD_KINDS], held_tsc[LKL_SNAP_ACCT_HOLD_KINDS];
    lkl_u64 waiters_hist[LKL_SNAP_ACCT_WAIT_BUCKETS];
    lkl_u64 exec_replace_count, exec_replace_tsc, exec_image_count, exec_image_tsc;
    lkl_u64 exit_count, exit_tsc, mm_teardown_count, mm_teardown_tsc;
};
_Static_assert(sizeof(struct k_cpu_acct) == 33 * 8, "cpu_acct mirror");

struct k_irq_timer {                 /* struct lkl_cpu_acct_irqs */
    lkl_u64 version;
    lkl_u64 sirq_count[LKL_SNAP_SIRQS], sirq_tsc[LKL_SNAP_SIRQS], sirq_max[LKL_SNAP_SIRQS];
    lkl_u64 irq_count[LKL_SNAP_IRQS], irq_tsc[LKL_SNAP_IRQS], irq_max[LKL_SNAP_IRQS];
    lkl_u64 irq_exit_count, irq_exit_tsc, irq_exit_max;
    lkl_u64 defer_count, defer_tsc, defer_max;
};
_Static_assert(sizeof(struct k_irq_timer) == (1 + 3 * LKL_SNAP_SIRQS + 3 * LKL_SNAP_IRQS + 6) * 8, "irq accounting mirror");

struct k_fault_profile {            /* struct lkl_ext_user_fault_profile */
    lkl_u64 calls, wait_cycles, lease_cycles, mm_fault_cycles, major_calls, major_cycles, file_calls, write_calls, retries,
            project_calls, project_cycles, max_lease_cycles;
    lkl_u64 class_calls[8], class_blocks[8], class_cycles[8];
};
_Static_assert(sizeof(struct k_fault_profile) == 36 * 8, "fault_profile mirror");
struct k_fault_profile_ext {        /* struct lkl_ext_user_fault_profile with the appended split counters */
    struct k_fault_profile base;
    lkl_u64 queue_cycles, bind_cycles, release_cycles, contended_calls, handoff_calls, handoff_cycles, tail_cycles, total_cycles, queue_hist[24];
};
_Static_assert(sizeof(struct k_fault_profile_ext) == 68 * 8, "fault_profile ext mirror");
void lkl_vec_fault_perf_get(lkl_u64 *calls, lkl_u64 *pre, lkl_u64 *ext, lkl_u64 *post);   /* core/vec/vec_dispatch.c */
struct k_native_ready { lkl_u64 hits, misses; };
struct k_inval_profile { lkl_u64 count[9][8]; };

struct k_guest_census {             /* struct lkl_external_guest_census */
    lkl_u64 version, scanned, count, overflow, sleep_base, valid;
    struct lkl_snap_census_task tasks[LKL_SNAP_CENSUS_MAX];
};
_Static_assert(sizeof(struct k_guest_census) == 6 * 8 + 192 * LKL_SNAP_CENSUS_MAX, "guest_census mirror");

#endif
