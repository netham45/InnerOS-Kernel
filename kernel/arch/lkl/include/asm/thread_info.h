#ifndef _ASM_LKL_THREAD_INFO_H
#define _ASM_LKL_THREAD_INFO_H

#define THREAD_SIZE	       (4096)

#ifndef __ASSEMBLY__
#include <asm/types.h>
#include <asm/processor.h>
#include <asm/host_ops.h>
#ifdef CONFIG_LKL_SMP
#include <linux/compiler.h>
#endif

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
#ifdef CONFIG_LKL_SMP
	unsigned int cpu;
	/* PREEMPT_NONE does not count held raw spinlocks. */
	unsigned int spinlock_depth;
#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
	/* The currently attempted raw lock, for diagnostic host-nap attribution. */
	unsigned long contended_lock_ip;
	const void *contended_lock;
#endif
#endif
	struct lkl_sem *sched_sem;
	struct lkl_jmp_buf sched_jb;
	struct lkl_jmp_buf ext_user_exit_jb;
	bool dead;
	lkl_thread_t tid;
#ifdef CONFIG_LKL_SMP
	bool sched_handoff;
	void *bootstrap_arg;
#else
	struct task_struct *prev_sched;
#endif
	unsigned long stackend;
};

#define INIT_THREAD_INFO(tsk)				\
{							\
	.task		= &tsk,				\
	.preempt_count	= INIT_PREEMPT_COUNT,		\
	.flags		= 0,				\
}

/* how to get the thread information struct from C */
#ifdef CONFIG_LKL_SMP
static __always_inline void **lkl_thread_current_slot(void)
{
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
	unsigned long td, off = READ_ONCE(lkl_smp_ops.pc_curthread_off);
	void *const *node = READ_ONCE(lkl_smp_ops.thread_cur_root);

	__asm__ volatile("movq %%gs:(%1), %0" : "=r"(td) : "r"(off));
	node = smp_load_acquire(&node[(td >> (3 * LKL_SMP_SLOT_BITS)) &
				      (LKL_SMP_SLOT_WIDTH - 1)]);
	if (!node)
		return NULL;
	node = smp_load_acquire(&node[(td >> (2 * LKL_SMP_SLOT_BITS)) &
				      (LKL_SMP_SLOT_WIDTH - 1)]);
	if (!node)
		return NULL;
	node = smp_load_acquire(&node[(td >> LKL_SMP_SLOT_BITS) &
				      (LKL_SMP_SLOT_WIDTH - 1)]);
	if (!node)
		return NULL;
	return smp_load_acquire(&node[td & (LKL_SMP_SLOT_WIDTH - 1)]);
#else
	return lkl_smp_ops.thread_cur_slot();
#endif
}

static inline struct thread_info *current_thread_info(void)
{
	void **slot = lkl_thread_current_slot();

	return slot ? READ_ONCE(*slot) : NULL;
}

#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
struct lkl_nap_lock_site {
	unsigned long ip;
	const void *lock;
};

static inline struct lkl_nap_lock_site
lkl_nap_lock_site_enter(unsigned long ip, const void *lock)
{
	struct thread_info *ti = current_thread_info();
	struct lkl_nap_lock_site prior = { 0 };

	if (ti) {
		prior.ip = ti->contended_lock_ip;
		prior.lock = ti->contended_lock;
		/* A nested wrapper for the same lock must retain the outer callsite. */
		if (prior.lock != lock) {
			ti->contended_lock_ip = ip;
			ti->contended_lock = lock;
		}
	}
	return prior;
}

static inline void lkl_nap_lock_site_leave(struct lkl_nap_lock_site prior)
{
	struct thread_info *ti = current_thread_info();

	if (ti) {
		ti->contended_lock_ip = prior.ip;
		ti->contended_lock = prior.lock;
	}
}
#endif
static inline void lkl_thread_set_current(struct thread_info *ti)
{
	WRITE_ONCE(*lkl_thread_current_slot(), ti);
}

void lkl_thread_token_enter(int cpu);
void lkl_thread_token_leave(void);
bool lkl_thread_schedule_allowed(struct task_struct *prev, unsigned long site);
u64 lkl_thread_borrowed_schedule_refusals(void);
int lkl_thread_borrowed_schedule_site(unsigned int cpu, unsigned int recent,
				     unsigned long *site, u64 *count,
				     int *pid, unsigned long *state);
void lkl_thread_sched_jb(void);
struct task_struct *lkl_thread_switch_resume(struct thread_info *ti);
void lkl_thread_switch_finish(void);
#define finish_arch_post_lock_switch() lkl_thread_switch_finish()

struct task_struct *lkl_sched_token_current(int cpu);
bool lkl_sched_migrate_parked(struct task_struct *p, int cpu);
bool lkl_sched_wake_host(struct task_struct *p, lkl_thread_t tid);
#else
extern struct thread_info *_current_thread_info;
static inline struct thread_info *current_thread_info(void)
{
	return _current_thread_info;
}
#endif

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
#ifdef CONFIG_LKL_SMP
#define TIF_LKL_PARK_PENDING		16
#endif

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
