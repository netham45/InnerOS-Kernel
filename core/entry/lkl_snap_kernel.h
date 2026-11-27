/* SNAPSHOT producers that read the LKL kernel's accounting/census (snap_kernel.c). */
#ifndef LKL_SNAP_KERNEL_H
#define LKL_SNAP_KERNEL_H
#include "lkl_core_abi.h"

int lkl_core_snap_cpu_acct_fill(void *arg);       /* struct lkl_snap_cpu_acct *; guarded entry */
int lkl_core_snap_irq_timer_fill(void *arg);      /* struct lkl_snap_irq_timer *; guarded entry */
int lkl_core_snap_ext_user_fill(void *arg);       /* struct lkl_snap_ext_user *; guarded entry */
int lkl_core_snap_census_run(void *td);              /* 0, LKL_EBUSY (lease busy / DEAD), LKL_EINVAL */
const struct lkl_snap_census_task *lkl_core_snap_census_tasks(lkl_u32 *count, lkl_u64 *scanned, lkl_u64 *overflow,
                                                              lkl_u64 *sleep_base, lkl_u32 *valid);
#endif
