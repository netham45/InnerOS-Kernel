#ifndef _ASM_LKL_THREAD_INFO_H
#define _ASM_LKL_THREAD_INFO_H

#define THREAD_SIZE	       (4096)

#ifndef __ASSEMBLY__
#include <asm/types.h>
#include <asm/processor.h>
#include <asm/host_ops.h>

#define __HAVE_ARCH_OBJECT_IS_ON_STACK
static inline int arch_object_is_on_stack(const void *obj)
{
	unsigned long addr = (unsigned long)obj;
	unsigned long stack_size;
	unsigned long stack;

	if (!lkl_ops || !lkl_ops->thread_stack)
		return 0;

	stack = (unsigned long)lkl_ops->thread_stack(&stack_size);
	if (!stack)
		return 0;

	return addr >= stack && addr - stack < stack_size;
}

struct thread_info {
	struct task_struct *task;
	unsigned long flags;
	unsigned long syscall_work;
	int preempt_count;
	struct lkl_sem *sched_sem;
	struct lkl_jmp_buf sched_jb;
	struct lkl_jmp_buf ext_user_exit_jb;
	bool dead;
	lkl_thread_t tid;
	struct task_struct *prev_sched;
	unsigned long stackend;
};

#define INIT_THREAD_INFO(tsk)				\
{							\
	.task		= &tsk,				\
	.preempt_count	= INIT_PREEMPT_COUNT,		\
	.flags		= 0,				\
}

/* how to get the thread information struct from C */
extern struct thread_info *_current_thread_info;
static inline struct thread_info *current_thread_info(void)
{
	return _current_thread_info;
}

/* thread information allocation */
unsigned long *arch_alloc_thread_stack_node(struct task_struct *, int node);
void arch_free_thread_stack(struct task_struct *tsk);

int threads_init(void (*fn)(void *), void *arg);
void threads_cleanup(void);

#define TIF_SYSCALL_TRACE		0
#define TIF_NOTIFY_RESUME		1
#define TIF_SIGPENDING			2
#define TIF_NEED_RESCHED		3
#define TIF_RESTORE_SIGMASK		4
#define TIF_MEMDIE			5
#define TIF_NOHZ			6
#define TIF_SCHED_JB			7
#define TIF_HOST_THREAD			8
#define TIF_NOTIFY_SIGNAL		9
#define TIF_EXIT_JB			10
#define TIF_SECCOMP			11
#define TIF_EXT_USER_EXIT_JB		12
#define TIF_SYSCALL_TRACEPOINT		13
#define TIF_SINGLESTEP			14	/* PTRACE_SINGLESTEP: the native context returns to user mode with TF set */
#define TIF_FORCED_TF			15	/* TF was set by the debugger, not by the tracee (hidden from PTRACE_GETREGS, cleared again by user_disable_single_step) */

#define _TIF_SYSCALL_TRACE		(1UL << TIF_SYSCALL_TRACE)
#define _TIF_NOTIFY_RESUME		(1UL << TIF_NOTIFY_RESUME)
#define _TIF_SIGPENDING			(1UL << TIF_SIGPENDING)
#define _TIF_NEED_RESCHED		(1UL << TIF_NEED_RESCHED)
#define _TIF_RESTORE_SIGMASK		(1UL << TIF_RESTORE_SIGMASK)
#define _TIF_NOTIFY_SIGNAL		(1UL << TIF_NOTIFY_SIGNAL)
#define _TIF_SECCOMP			(1UL << TIF_SECCOMP)
#define _TIF_SYSCALL_TRACEPOINT		(1UL << TIF_SYSCALL_TRACEPOINT)
#define _TIF_SINGLESTEP			(1UL << TIF_SINGLESTEP)

#define __HAVE_THREAD_FUNCTIONS

#define task_thread_info(task)	((struct thread_info *)(task)->stack)
#define task_stack_page(task)	((task)->stack)
void setup_thread_stack(struct task_struct *p, struct task_struct *org);
#define end_of_stack(p) (&task_thread_info(p)->stackend)

#endif /* __ASSEMBLY__ */

#endif
