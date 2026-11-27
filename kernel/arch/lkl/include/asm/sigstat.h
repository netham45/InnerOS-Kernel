/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_SIGSTAT_H
#define _ASM_LKL_SIGSTAT_H

#include <linux/types.h>
#include <linux/compiler.h>

struct task_struct;
extern bool lkl_sigstat_on;
void lkl_sigstat_note_sent(struct task_struct *t, int sig);
void lkl_sigstat_note_dequeued(struct task_struct *t, int sig);

/* Spurious-flag recorder (default off, memory only): TIF_SIGPENDING set on a task with nothing deliverable (every pending signal blocked, no jobctl). */
void lkl_sigstat_note_wake(struct task_struct *t, unsigned long caller);
void lkl_sigstat_note_exit_flag(struct task_struct *t);
void lkl_sigstat_note_syscall_exit(struct task_struct *t, long nr, long result);

static inline void lkl_sigstat_wake(struct task_struct *t, unsigned long caller)
{
	if (unlikely(READ_ONCE(lkl_sigstat_on)))
		lkl_sigstat_note_wake(t, caller);
}
static inline void lkl_sigstat_exit_flag(struct task_struct *t)
{
	if (unlikely(READ_ONCE(lkl_sigstat_on)))
		lkl_sigstat_note_exit_flag(t);
}
static inline void lkl_sigstat_syscall_exit(struct task_struct *t, long nr, long result)
{
	if (unlikely(READ_ONCE(lkl_sigstat_on)))
		lkl_sigstat_note_syscall_exit(t, nr, result);
}

/* Default off: one predictable branch on the send and on the dequeue path. */
static inline void lkl_sigstat_sent(struct task_struct *t, int sig)
{
	if (unlikely(READ_ONCE(lkl_sigstat_on)))
		lkl_sigstat_note_sent(t, sig);
}

static inline void lkl_sigstat_dequeued(struct task_struct *t, int sig)
{
	if (unlikely(READ_ONCE(lkl_sigstat_on)))
		lkl_sigstat_note_dequeued(t, sig);
}

#endif
