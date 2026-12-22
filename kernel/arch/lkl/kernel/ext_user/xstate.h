/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LKL_EXT_USER_XSTATE_H
#define LKL_EXT_USER_XSTATE_H

#include <linux/string.h>
#include <asm/ext_user.h>

/* Bytes of data[] in every task's image (ext_user/xstate.c); never more than LKL_EXT_USER_XSAVE_MAX_SIZE. */
extern unsigned int lkl_xstate_capacity;

/* copy_thread(): every task but the static init_task owns an image; arch_release_task_struct() frees it. */
int lkl_xstate_alloc(struct task_struct *task);
/* ext_user/ptrace.c: the NT_X86_XSTATE regset's size, known once the CPU has been asked. */
void lkl_ptrace_set_xstate_size(unsigned int size);

static inline void lkl_xstate_clear(struct lkl_ext_user_xstate *xstate)
{
	memset(xstate, 0, sizeof(*xstate) + lkl_xstate_capacity);
}

/* CPU lease held. Callbacks always receive the target task's endpoint cookie,
 * including ptrace accesses from a different task's host thread. Unbound tasks
 * retain their initial/clone/exec image until registration installs it. */
int lkl_ext_user_pull_xstate(struct task_struct *task);
int lkl_ext_user_push_xstate(struct task_struct *task);

#endif
