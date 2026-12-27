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

#if defined(LKL_PF) && LKL_PF
struct lkl_pf_wait {
	u64 start, wake, post, sem_return, token;
	u64 attrs, site, object;
	u32 waker;
	u16 wake_flags;
	u8 wake_path;
};

void lkl_pf_wait_begin(struct task_struct *p, u64 start_tsc, unsigned long site,
		       unsigned int state, unsigned int class, unsigned int cpu);
void lkl_pf_wait_wake(struct task_struct *p, u64 now, unsigned int path,
		      unsigned int flags, u32 waker);
void lkl_pf_wait_finish(struct task_struct *p);
#endif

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
#if defined(LKL_PF) && LKL_PF
	struct lkl_pf_wait pf_wait;
	unsigned long long pf_sched_post;	/* native sem_up stamps before publication */
#endif
	struct lkl_jmp_buf sched_jb;
	struct lkl_jmp_buf ext_user_exit_jb;
	bool dead;
	lkl_thread_t tid;
#ifdef CONFIG_LKL_SMP
	bool sched_handoff;
	void *bootstrap_arg;
	/* Allocated only for a native guest endpoint, never for kthreads. */
	struct lkl_host_priority_irq_work *host_priority_work;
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
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
void __noreturn lkl_current_invalid(void);
void lkl_current_check(struct lkl_td_rec *rec, struct thread_info *ti);
#endif

static __always_inline struct lkl_td_rec *lkl_current_record(void)
{
	struct lkl_td_rec *rec;
	unsigned long td, off = lkl_smp_ops.pc_curthread_off;

	/* Native kernel entry has already done swapgs. Never read user TLS. */
	__asm__ volatile("movq %%gs:(%1), %0" : "=r"(td) : "r"(off));
	rec = READ_ONCE(*(struct lkl_td_rec **)(td + lkl_smp_ops.td_emuldata_off));
#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
	if (unlikely(!rec))
		lkl_current_invalid();
#endif
	return rec;
}

static __always_inline struct thread_info *current_thread_info(void)
{
	struct lkl_td_rec *rec = lkl_current_record();
	struct thread_info *ti = READ_ONCE(rec->ti);

#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
	if (unlikely(!(rec->lookups++ & 1023)))
		lkl_current_check(rec, ti);
#endif
	return ti;
}
#else
static inline struct lkl_td_rec *lkl_current_record(void)
{
	return lkl_smp_ops.thread_cur_record();
}

static inline struct thread_info *current_thread_info(void)
{
	struct lkl_td_rec *rec = lkl_current_record();

	return rec ? READ_ONCE(rec->ti) : NULL;
}
#endif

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
	/* Only this native thread writes its record. The scheduler publishes
	 * the token's new owner first; that owner installs its own ti on wake.
	 */
	WRITE_ONCE(lkl_current_record()->ti, ti);
}

/* Written and read only by the thread itself. */
static inline void lkl_thread_set_outside(bool outside)
{
	WRITE_ONCE(lkl_current_record()->outside, outside);
}

static inline bool lkl_thread_outside(void)
{
	struct lkl_td_rec *rec = lkl_current_record();

	return rec && READ_ONCE(rec->outside);
}

void lkl_thread_token_enter(int cpu);
void lkl_thread_token_leave(bool charged);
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
#define TIF_SYSCALL_USER_DISPATCH	17	/* prctl(PR_SET_SYSCALL_USER_DISPATCH) */

#define _TIF_SYSCALL_TRACE		(1UL << TIF_SYSCALL_TRACE)
#define _TIF_NOTIFY_RESUME		(1UL << TIF_NOTIFY_RESUME)
#define _TIF_SIGPENDING			(1UL << TIF_SIGPENDING)
#define _TIF_NEED_RESCHED		(1UL << TIF_NEED_RESCHED)
#define _TIF_RESTORE_SIGMASK		(1UL << TIF_RESTORE_SIGMASK)
#define _TIF_NOTIFY_SIGNAL		(1UL << TIF_NOTIFY_SIGNAL)
#define _TIF_SECCOMP			(1UL << TIF_SECCOMP)
#define _TIF_SYSCALL_TRACEPOINT		(1UL << TIF_SYSCALL_TRACEPOINT)
#define _TIF_SINGLESTEP			(1UL << TIF_SINGLESTEP)
#define _TIF_SYSCALL_USER_DISPATCH	(1UL << TIF_SYSCALL_USER_DISPATCH)

#define __HAVE_THREAD_FUNCTIONS

#define task_thread_info(task)	((struct thread_info *)(task)->stack)
#define task_stack_page(task)	((task)->stack)
void setup_thread_stack(struct task_struct *p, struct task_struct *org);
#define end_of_stack(p) (&task_thread_info(p)->stackend)

#endif /* __ASSEMBLY__ */

#endif
