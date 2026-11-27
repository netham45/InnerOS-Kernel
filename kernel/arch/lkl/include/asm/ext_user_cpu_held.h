/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_EXT_USER_CPU_HELD_H
#define _ASM_LKL_EXT_USER_CPU_HELD_H

#include <asm/ext_user.h>

struct mm_struct;
struct task_struct;

/* Entries called with the CPU lease already held; no nested lease or host TLS. */
int lkl_ext_user_lifecycle_started_cpu_held(struct lkl_external_task *,
					 enum lkl_ext_user_action);
int lkl_external_task_prepare_halt_cpu_held(struct lkl_external_task *);
int lkl_external_task_commit_cpu_held(struct lkl_external_task *);
int lkl_external_task_rollback(struct lkl_external_task *);
int lkl_ext_user_begin_cpu_held(struct lkl_external_task *);
void lkl_ext_user_end_cpu_held(struct lkl_external_task *);
long lkl_ext_user_exec_cpu_held(struct lkl_external_task *, const char *,
                              const char *const [], const char *const []);
long lkl_ext_user_stop_cpu_held_mode(struct lkl_external_task *,
		struct lkl_ext_user_regs *, const struct lkl_ext_user_stop_fault *,
		const struct lkl_ext_user_xstate *, struct lkl_ext_user_xstate *,
		struct lkl_ext_user_signal_events *, bool);
int lkl_ext_user_copy_from_task_cpu_held(struct lkl_external_task *,
					 u64 address, void *to, u64 size,
					 u64 *copied);
int lkl_ext_user_attach_vmspace_task_cpu_held(struct task_struct *, void *,
					      bool prepared);




int lkl_ext_user_validate_xstate_cpu_held(
	const struct lkl_ext_user_xstate *);
int lkl_ext_user_set_xstate_task_cpu_held(struct task_struct *,
					   const struct lkl_ext_user_xstate *);
int lkl_ext_user_get_xstate_task_cpu_held(struct task_struct *,
					   struct lkl_ext_user_xstate *);
int lkl_ext_user_project_page_cpu_held(struct lkl_external_task *, u64);

long lkl_ext_user_page_fault_cpu_held(struct lkl_external_task *,
	u64, u32, struct lkl_ext_user_regs *);



int lkl_ext_user_flush_projection_cpu_held(struct lkl_external_task *);
u64 lkl_ext_user_mm_identity_cpu_held(struct mm_struct *);
int lkl_ext_user_vfork_complete_cpu_held(struct lkl_external_task *);
bool lkl_ext_user_projection_registered(void);

#endif /* _ASM_LKL_EXT_USER_CPU_HELD_H */
