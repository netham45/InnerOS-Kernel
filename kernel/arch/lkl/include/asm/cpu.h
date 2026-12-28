#ifndef _ASM_LKL_CPU_H
#define _ASM_LKL_CPU_H

#include <asm/cpu_acct.h>
#include <uapi/asm/host_ops.h>

struct lkl_cpu_lease_state;
void lkl_cpu_lease_snapshot(struct lkl_cpu_lease_state *state);
struct lkl_cpu_fatal_state;
void lkl_cpu_fatal_snapshot(struct lkl_cpu_fatal_state *state,
			    unsigned long dead_owner);

int lkl_cpu_get(void);
int lkl_cpu_try_get(void);
void lkl_cpu_put(void);
int lkl_cpu_try_run_irq(int irq);
unsigned long lkl_irq_target_mask(int irq);
int lkl_cpu_init(void);
void lkl_cpu_abort_init(void);
void lkl_cpu_shutdown(void);
int lkl_cpu_quiesce_try(void);
int lkl_cpu_quiesce_confirm(void);
void lkl_cpu_quiesce_arm(void (*notify)(void));
void lkl_cpu_wait_shutdown(void);
void lkl_cpu_change_owner(lkl_thread_t owner);
unsigned int lkl_ncpus(void);
int lkl_cpu_self(void);
unsigned long lkl_cpu_owner(int cpu);
unsigned long lkl_cpu_lease_owner(void);
bool lkl_cpu_held_by_self(void);

#define LKL_CPU_EV_RESCHED	1UL
#define LKL_CPU_EV_CALL		2UL
#define LKL_CPU_EV_CALL_SINGLE	4UL
#define LKL_CPU_EV_IRQ_WORK	8UL
#define LKL_CPU_EV_TIMER	16UL
#define LKL_CPU_EV_IRQ		32UL
void lkl_cpu_kick(int cpu, unsigned long events);
bool lkl_cpu_events_pending(int cpu);
unsigned long lkl_cpu_events_take(int cpu);

/* The fairness pass of lkl_cpu_put() leaves out runnable tasks that are parked in user mode (kernel/sched/core.c). */
struct task_struct;
void lkl_cpu_register_idle_host(int cpu, struct task_struct *task);
#ifdef CONFIG_LKL_SMP
u64 lkl_cpu_carrier_passes(unsigned int cpu); /* idle carrier's schedule() calls */
int lkl_cpu_self_host(void);
void lkl_cpu_idle_release(int cpu);
void lkl_cpu_finalize_count(void);
void lkl_cpu_acct_alloc_logs(void);
void lkl_cpu_flush_idle_wakes(int sender);
/* CPU bootstrap owns its already-bound task, before this CPU accepts entrants. */
int lkl_cpu_boot_get(int cpu);
void lkl_cpu_put_for_bind(void);
/* Top-level re-entry for a task that cannot migrate to an any-token grant. */
int lkl_cpu_get_for(int cpu);
/* Callers that cannot sleep until they bind an endpoint, or finish a
 * read-only RCU snapshot, may use the idle carrier without reserving the
 * shared control task. */
int lkl_cpu_get_borrowed(void);
int lkl_cpu_try_get_borrowed(void);
/* Reserve the control task for a caller that needs Linux sleepable context;
 * @site is the caller credited for the reservation. */
int lkl_cpu_get_task(unsigned long site);
bool lkl_cpu_can_block(void);
void lkl_cpu_put_blocked(bool wake_first);
int lkl_cpu_resume_detached(struct task_struct *p, int pinned_cpu);
struct lkl_hostop_park {
	struct task_struct *task;
	int pinned_cpu;
	unsigned int acct_hint;
	u16 acct_key;
};
bool lkl_cpu_hostop_release(struct lkl_hostop_park *state);
void lkl_cpu_hostop_reacquire(struct lkl_hostop_park *state);
void lkl_cpu_yield_detached(struct task_struct *p);
void lkl_irq_enable_for_release(int cpu);
void lkl_thread_wait_blocked(struct task_struct *p, int pinned_cpu);
void lkl_thread_wake_blocked(struct task_struct *p);
void lkl_cpu_switch_owner(lkl_thread_t owner, bool carrier);
void lkl_cpu_carrier_ready(int cpu, struct lkl_sem *sem);
void lkl_cpu_carrier_retire(int cpu, struct lkl_sem *sem);
void lkl_cpu_carrier_switch_wait(int cpu, struct lkl_sem *sem);
bool lkl_cpu_is_idle_host(const struct task_struct *task);
void lkl_sched_carrier_sleep(void);
void lkl_sched_carrier_wake(void);
unsigned int lkl_sched_nr_running(int cpu);
bool lkl_cpu_stopping(void);
void lkl_cpu_dead_release(void);
void __noreturn lkl_cpu_stop_local(void);
bool lkl_sched_migrate_parked(struct task_struct *p, int cpu);
struct task_struct *lkl_sched_token_current(int cpu);
bool lkl_sched_wake_host(struct task_struct *p, lkl_thread_t tid);
bool lkl_sched_rq_busy(int cpu);
bool lkl_cpu_slot_free_quiet(void);
bool lkl_sched_attach_parked(struct task_struct *p, lkl_thread_t tid);
struct task_struct *lkl_thread_detached_task(int cpu);
void lkl_thread_charge_detached(struct task_struct *p);
void lkl_thread_clear_detached(int cpu);
bool lkl_thread_enter_detached(struct task_struct *p);
enum lkl_host_bind_kind {
	LKL_HOST_BIND_FIRST,
	LKL_HOST_BIND_SLEEP,
	LKL_HOST_BIND_EXIT,
	LKL_HOST_BIND_KERNEL_WORK,
	LKL_HOST_BIND_OTHER,
	LKL_HOST_BIND_KINDS,
};
void lkl_thread_attach(enum lkl_host_bind_kind kind);
void lkl_sched_finish_bind(struct task_struct *prev, bool enable_preempt);
struct lkl_cpu_bind_acct {
	u64 binds;
	u64 by_kind[LKL_HOST_BIND_KINDS];
	u64 native_time_flushes;
};
void lkl_cpu_acct_bind_snapshot(struct lkl_cpu_bind_acct *out);
void lkl_flush_native_time(struct task_struct *p);
void lkl_flush_native_time_locked(struct task_struct *p);
u64 lkl_native_time_flush_count(void);
bool lkl_native_time_due(struct task_struct *p);
void lkl_sched_handoff_release(struct task_struct *prev,
			       struct task_struct *next);
#endif

void lkl_sched_park(struct task_struct *p);
void lkl_sched_unpark_bind(struct task_struct *p);
void lkl_sched_unpark(struct task_struct *p);
bool lkl_sched_needs_pass(void);

/* CPU-time timers of natively running tasks (kernel/external_cputime.inc, kernel/kernel/time/posix-cpu-timers.c). */
void lkl_cputime_poll_arm(void);
bool lkl_cpu_timers_armed(struct task_struct *tsk);
#ifdef CONFIG_LKL_SMP
void lkl_cputime_sync_native(void);
void lkl_cputime_native_cpu(unsigned int cpu, u64 *user, u64 *nice);
void lkl_cputime_unplace_native(unsigned int cpu, u64 *user, u64 *nice);
void lkl_account_native_user_task_time(struct task_struct *tsk, u64 ns);
bool lkl_cputime_sample_native_running(unsigned int *running);
void lkl_sched_start_native_load(void);
#endif
void lkl_run_posix_cpu_timers_for(struct task_struct *tsk);
#ifndef CONFIG_LKL_SMP
void lkl_account_native_user_time(struct task_struct *tsk, u64 ns);
#endif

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
