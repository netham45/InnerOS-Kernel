/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LKL_OBSERVABILITY_INTERNAL_H
#define _LKL_OBSERVABILITY_INTERNAL_H

#include <linux/jump_label.h>
#include <linux/types.h>

struct task_struct;

#define LKL_KOBS_SYSCALL_BINS 20
#define LKL_KOBS_SYSCALL_NR 463
#define LKL_KOBS_SYSCALL_ROWS 128
#define LKL_KOBS_SYSCALL_TOP 32

struct lkl_kobs_syscall_metric {
	u64 attempted;
	u64 entered;
	u64 completed;
	u64 succeeded;
	u64 failed;
	u64 interrupted;
	u64 service_ns;
	u64 maximum_ns;
	u64 bins[LKL_KOBS_SYSCALL_BINS];
};

struct lkl_kobs_syscall_export {
	char comm[16];
	s64 nr;
	u32 scope;
	struct lkl_kobs_syscall_metric metric;
};

#ifdef CONFIG_LKL_OBSERVABILITY
extern struct static_key_false lkl_observe_key;
static inline bool lkl_kobs_active(void)
{
	return static_branch_unlikely(&lkl_observe_key);
}
int lkl_kobs_syscalls_init(void);
void lkl_kobs_syscalls_exit(void);
void lkl_kobs_syscall_attempt(long nr);
void lkl_kobs_syscall_rejected(void);
void lkl_kobs_syscall_nonreturn(struct task_struct *task);
u16 lkl_kobs_syscall_export_count(void);
int lkl_kobs_syscall_export(u16 index, struct lkl_kobs_syscall_export *value);
u64 lkl_kobs_syscall_row_overflow(void);
u64 lkl_kobs_syscall_unmatched(void);
u32 lkl_kobs_syscall_active(void);
u64 lkl_kobs_syscall_aggregation_ns(void);
u64 lkl_kobs_syscall_aggregation_calls(void);
#else
static inline void lkl_kobs_syscall_attempt(long nr) { }
static inline void lkl_kobs_syscall_rejected(void) { }
static inline void lkl_kobs_syscall_nonreturn(struct task_struct *task) { }
#endif

#endif
