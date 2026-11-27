/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LKL_EXT_USER_XSTATE_H
#define LKL_EXT_USER_XSTATE_H

#include <asm/ext_user.h>

/* CPU lease held. Callbacks always receive the target task's endpoint cookie,
 * including ptrace accesses from a different task's host thread. Unbound tasks
 * retain their initial/clone/exec image until registration installs it. */
int lkl_ext_user_pull_xstate(struct task_struct *task);
int lkl_ext_user_push_xstate(struct task_struct *task);

#endif
