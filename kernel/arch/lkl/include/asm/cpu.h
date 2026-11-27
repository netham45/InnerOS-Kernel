#ifndef _ASM_LKL_CPU_H
#define _ASM_LKL_CPU_H

#include <asm/cpu_acct.h>

struct lkl_cpu_lease_state;
void lkl_cpu_lease_snapshot(struct lkl_cpu_lease_state *state);
struct lkl_cpu_fatal_state;
void lkl_cpu_fatal_snapshot(struct lkl_cpu_fatal_state *state,
			    unsigned long dead_owner);

int lkl_cpu_get(void);
int lkl_cpu_try_get(void);
void lkl_cpu_put(void);
int lkl_cpu_try_run_irq(int irq);
int lkl_cpu_init(void);
void lkl_cpu_abort_init(void);
void lkl_cpu_shutdown(void);
int lkl_cpu_quiesce_try(void);
int lkl_cpu_quiesce_confirm(void);
void lkl_cpu_quiesce_arm(void (*notify)(void));
void lkl_cpu_wait_shutdown(void);
void lkl_cpu_change_owner(lkl_thread_t owner);
void lkl_cpu_set_irqs_pending(void);

/* The fairness pass of lkl_cpu_put() leaves out runnable tasks that are parked in user mode (kernel/sched/core.c). */
struct task_struct;
void lkl_sched_park(struct task_struct *p);
void lkl_sched_unpark_bind(struct task_struct *p);
void lkl_sched_unpark(struct task_struct *p);
bool lkl_sched_needs_pass(void);

/* CPU-time timers of natively running tasks (kernel/external_cputime.inc, kernel/kernel/time/posix-cpu-timers.c). */
void lkl_cputime_poll_arm(void);
bool lkl_cpu_timers_armed(struct task_struct *tsk);
void lkl_run_posix_cpu_timers_for(struct task_struct *tsk);
void lkl_account_native_user_time(struct task_struct *tsk, u64 ns);

/* kernel/sched/membarrier.c: one host-wide barrier (an IPI round trip to every host CPU) for the process's natively running threads (external_membarrier.inc). */
bool lkl_host_membarrier_available(void);
void lkl_host_membarrier(void);

/* DEAD check points (irq.c): `lkl_irq_slow` is zero until a rare condition needs the slow path; the cost on the hot path is one load. */
#define LKL_IRQ_SLOW_LEASE_CHECK 1UL
#define LKL_IRQ_SLOW_DEAD 2UL
/* hidden: a default-visibility global is reached through the GOT in this -fPIC blob (two extra loads on the arch_local_irq_restore fast path) */
extern unsigned long lkl_irq_slow __attribute__((visibility("hidden")));
void lkl_cpu_dead_mark(void (*unwind)(void));
void lkl_cpu_dead_clear(void);
void lkl_cpu_dead_point(void);
static inline void lkl_cpu_dead_check(void)
{
	if (unlikely(READ_ONCE(lkl_irq_slow) & LKL_IRQ_SLOW_DEAD))
		lkl_cpu_dead_point();
}

#endif /* _ASM_LKL_CPU_H */
