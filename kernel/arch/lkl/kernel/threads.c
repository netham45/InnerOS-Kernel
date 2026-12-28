#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sched.h>
#ifdef CONFIG_LKL_SMP
#include <linux/irq_work.h>
#endif
#include <linux/cpumask.h>
#include <linux/kernel_stat.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <linux/spinlock.h>
#include <linux/smp.h>
#include <asm/host_ops.h>
#include <asm/ext_user_mm.h>
#include <asm/ext_user.h>
#include <asm/cpu.h>
#include <asm/sched.h>
#include <asm/switch_to.h>
#include <asm/task_stack.h>
#include "ext_user/xstate.h"

#if defined(LKL_PF) && LKL_PF
#include <asm/lkl_pf.h>
#include <asm/external_tasks.h>

/* The host can call this even when it has no guest current record. A native
 * binding pins the guest task while a thread is outside the token.
 */
u32 lkl_pf_host_gtid(void);
u32 lkl_pf_host_gtid(void)
{
	if (!READ_ONCE(lkl_ops))
		return 0;
#ifdef CONFIG_LKL_SMP
	{
		struct task_struct *p = lkl_host_bound_task();
		struct thread_info *ti;

		if (p)
			return p->pid;
		if (lkl_cpu_self_host() < 0)
			return 0;
		ti = current_thread_info();
		if (!ti || READ_ONCE(ti->tid) != lkl_ops->thread_self())
			return 0;	/* a borrowed carrier is not the caller's task */
		return ti->task->pid;
	}
#else
	return lkl_cpu_held_by_self() ? current->pid : 0;
#endif
}

static __always_inline void lkl_pf_handoff(struct task_struct *next, u32 from_tid)
{
	struct lkl_pf_wait *w = &task_thread_info(next)->pf_wait;

	if (smp_load_acquire(&w->start) && ((w->attrs >> 32) & 0xff) >= 2)
		lkl_pf_wait_wake(next, 0, 3, 0, from_tid);
}

/* Between sem_down and reacquire there may be no valid current task. */
static __always_inline void lkl_pf_wait_sem(struct thread_info *ti)
{
	struct lkl_pf_wait *w = &ti->pf_wait;
	u64 start = READ_ONCE(w->start);
	u64 post, now;

	if (!start)
		return;
	post = READ_ONCE(ti->pf_sched_post);
	now = lkl_pf_now_ns();
	w->sem_return = now;
	w->post = post >= start && post <= now ? post : 0;
}

static __always_inline void lkl_pf_wait_token(struct thread_info *ti)
{
	if (READ_ONCE(ti->pf_wait.start))
		ti->pf_wait.token = lkl_pf_now_ns();
}
#endif

#ifdef CONFIG_LKL_SMP
#include <linux/sched/clock.h>
#include <linux/sched/mm.h>
#endif
#line 17
#include "observability_internal.h"

static int init_ti(struct thread_info *ti)
{
	ti->sched_sem = lkl_ops->sem_alloc(0);
	if (!ti->sched_sem)
		return -ENOMEM;
#if defined(LKL_PF) && LKL_PF
	ti->pf_wait.start = 0;
	ti->pf_sched_post = 0;
	if (lkl_ops->pf_sem_bind)
		lkl_ops->pf_sem_bind(ti->sched_sem, &ti->pf_sched_post);
#endif

	ti->dead = false;
#ifdef CONFIG_LKL_SMP
	ti->sched_handoff = false;
	ti->spinlock_depth = 0;
	ti->bootstrap_arg = NULL;
	ti->host_priority_work = NULL;
#else
	ti->prev_sched = NULL;
#endif
	ti->tid = 0;

	return 0;
}

unsigned long *arch_alloc_thread_stack_node(struct task_struct *task, int node)
{
	struct thread_info *ti;

	ti = kmalloc(sizeof(*ti), GFP_KERNEL);
	if (!ti)
		return NULL;

	if (init_ti(ti)) {
		kfree(ti);
		return NULL;
	}
	ti->task = task;

	return (unsigned long *)ti;
}

/*
 * The only new tasks created are kernel threads that have a predefined starting
 * point thus no stack copy is required.
 */
void setup_thread_stack(struct task_struct *p, struct task_struct *org)
{
	struct thread_info *ti = task_thread_info(p);
	struct thread_info *org_ti = task_thread_info(org);

	ti->flags = org_ti->flags;
	ti->preempt_count = org_ti->preempt_count;
}

static void kill_thread(struct thread_info *ti)
{
	if (ti->tid && !test_ti_thread_flag(ti, TIF_HOST_THREAD)) {
		ti->dead = true;
		lkl_ops->sem_up(ti->sched_sem);
		lkl_ops->thread_join(ti->tid);
#ifdef CONFIG_LKL_SMP
		kfree(ti->bootstrap_arg);
		ti->bootstrap_arg = NULL;
#endif
	}
	lkl_ops->sem_free(ti->sched_sem);
}

void arch_free_thread_stack(struct task_struct *tsk)
{
	struct thread_info *ti = task_thread_info(tsk);

	kill_thread(ti);
#ifdef CONFIG_LKL_SMP
	lkl_sched_host_priority_free(tsk);
#endif
	kfree(ti);
}

#ifndef CONFIG_LKL_SMP
struct thread_info *_current_thread_info = &init_thread_union.thread_info;
#endif

/*
 * schedule() expects the return of this function to be the task that we
 * switched away from. Returning prev is not going to work because we are
 * actually going to return the previous task that was scheduled before the
 * task we are going to wake up, and not the current task, e.g.:
 *
 * swapper -> init: saved prev on swapper stack is swapper
 * init -> ksoftirqd0: saved prev on init stack is init
 * ksoftirqd0 -> swapper: returned prev is swapper
 */
#ifdef CONFIG_LKL_SMP
struct lkl_switch_state {
	struct task_struct *prev;
	struct task_struct *detached;
	/* Switch stamps and the syscall/fault bind in flight on this token. */
	u64 sw_enter, sw_exit;
	struct task_struct *bind_target;
	bool bind;
	bool borrowed;
	bool wake_idle;
	u64 window_start;
} ____cacheline_aligned_in_smp;

static struct lkl_switch_state switch_state[NR_CPUS] = {
	{ .prev = &init_task },
};

static u64 borrowed_schedule_refusals;
#define LKL_BORROWED_SITES 4
static struct {
	unsigned long site;
	u64 count;
	int pid;
	unsigned long state;
} borrowed_sites[NR_CPUS][LKL_BORROWED_SITES];
static unsigned int borrowed_site_head[NR_CPUS];

struct lkl_smp_host_operations lkl_smp_ops;

int lkl_register_smp_host_ops(const struct lkl_smp_host_operations *ops,
			     unsigned long size)
{
	if (lkl_is_running())
		return -EBUSY;
	if (!ops || size < sizeof(*ops))
		return -EINVAL;
	if (ops->version != LKL_SMP_HOST_OPS_VERSION ||
	    !ops->mutex_trylock || !ops->sem_down_cleanup ||
	    !ops->sem_down_carrier || !ops->dead_unwind || !ops->thread_yield)
		return -EOPNOTSUPP;
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
	if (ops->pc_curthread_off > 4096 - sizeof(void *) ||
	    !ops->td_emuldata_off ||
	    ops->td_emuldata_off > 4096 - sizeof(void *))
		return -EOPNOTSUPP;
#endif
#if !defined(CONFIG_LKL_HOST_FREEBSD_KERNEL) || \
	(defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG)
	if (!ops->thread_cur_record)
		return -EOPNOTSUPP;
#endif

	lkl_smp_ops = *ops;
	return 0;
}

#if defined(CONFIG_LKL_HOST_FREEBSD_KERNEL) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
void __noreturn lkl_current_invalid(void)
{
	static const char error[] = "lkl: invalid native current record (missing td_emuldata or radix mismatch)\n";

	/* BUG()/panic() formatting itself uses current. Log directly, then
	 * trap instead of recursively entering the scheduler or logger.
	 */
	lkl_ops->print(error, sizeof(error) - 1);
	__builtin_trap();
}

void lkl_current_check(struct lkl_td_rec *rec, struct thread_info *ti)
{
	struct lkl_td_rec *old = lkl_smp_ops.thread_cur_record();

	if (old != rec || READ_ONCE(old->ti) != ti)
		lkl_current_invalid();
}
#endif

/*
 * The parked rq current is the scheduling context for an outer token
 * borrower, until it binds to its own task. Never rewrite the parked task's
 * native tid here: in particular an idle carrier may also be waiting on it.
 */
void lkl_thread_token_enter(int cpu)
{
	struct thread_info *ti = task_thread_info(lkl_sched_token_current(cpu));

	switch_state[cpu].borrowed = READ_ONCE(ti->tid) != lkl_cpu_owner(cpu);
	lkl_thread_set_current(ti);
}

struct task_struct *lkl_thread_detached_task(int cpu)
{
	return READ_ONCE(switch_state[cpu].detached);
}

/* Only the token owner samples the detached interval, including on its tick. */
void lkl_thread_charge_detached(struct task_struct *p)
{
	u64 now = sched_clock();

	atomic64_add(now - p->thread.detached_since_ns, &p->thread.pending_kernel_ns);
	p->thread.detached_since_ns = now;
}

void lkl_thread_clear_detached(int cpu)
{
	struct task_struct *p = lkl_thread_detached_task(cpu);

	lkl_thread_charge_detached(p);
	WRITE_ONCE(switch_state[cpu].detached, NULL);
}

bool lkl_thread_enter_detached(struct task_struct *p)
{
	struct thread_info *ti;
	int cpu;

	if (!READ_ONCE(p->thread.ext_user_parked))
		return false;
	cpu = raw_smp_processor_id();
	/* A migration-disabled task finishes on its source even if the mask changed. */
	if ((task_cpu(p) != cpu ||
	     (!READ_ONCE(p->migration_disabled) && !cpumask_test_cpu(cpu, p->cpus_ptr))) &&
	    !lkl_sched_migrate_parked(p, cpu))
		return false;

	ti = task_thread_info(p);
	WRITE_ONCE(ti->tid, lkl_cpu_owner(cpu));
	lkl_thread_set_current(ti);
	WRITE_ONCE(p->on_cpu, 1);
	p->thread.detached_since_ns = sched_clock();
	/* Pair CPU snapshot's pre-read barrier with detached publication. */
	smp_store_mb(switch_state[cpu].detached, p);
	return true;
}

/* @charged: the caller has just charged the detached interval. */
void lkl_thread_token_leave(bool charged)
{
	struct thread_info *ti = current_thread_info();

	if (ti && lkl_thread_detached_task(ti->cpu) == ti->task) {
		if (charged)
			WRITE_ONCE(switch_state[ti->cpu].detached, NULL);
		else
			lkl_thread_clear_detached(ti->cpu);
		lkl_thread_set_current(NULL);
		return;
	}
	if (ti && READ_ONCE(ti->tid) != lkl_ops->thread_self())
		lkl_thread_set_current(NULL);
}

struct lkl_host_priority_irq_work {
	struct irq_work work;
	struct task_struct *task;
};

static void lkl_sched_host_priority_irqwork(struct irq_work *work)
{
	struct lkl_host_priority_irq_work *pw =
		container_of(work, struct lkl_host_priority_irq_work, work);
	struct task_struct *p = pw->task;

	/* A detached owner may execute user code indefinitely. The queued
	 * callback runs after the mutator released Linux rq and PI locks. */
	lkl_sched_host_priority_apply(p);
	put_task_struct(p);
}

void lkl_sched_host_priority_init(struct task_struct *p)
{
	/* copy_process copies thread_struct from the parent before sched_fork:
	 * its native handle may still refer to the parent's live endpoint. */
	WRITE_ONCE(p->thread.host_priority_handle, NULL);
	WRITE_ONCE(p->thread.host_priority_generation, 0);
}

int lkl_sched_host_priority_alloc(struct task_struct *p)
{
	struct lkl_host_priority_irq_work *pw;

	pw = kzalloc(sizeof(*pw), GFP_KERNEL);
	if (!pw)
		return -ENOMEM;
	pw->task = p;
	init_irq_work(&pw->work, lkl_sched_host_priority_irqwork);
	task_thread_info(p)->host_priority_work = pw;
	return 0;
}

void lkl_sched_host_priority_free(struct task_struct *p)
{
	kfree(task_thread_info(p)->host_priority_work);
}

void lkl_sched_host_priority_changed(struct task_struct *p)
{
	unsigned int priority;

	if (!test_tsk_thread_flag(p, TIF_HOST_THREAD))
		return;
	/* Effective priority includes PI and deadline boosts.  1..101 encode
	 * RT/deadline, 200..239 encode nice -20..19, 240 means SCHED_IDLE.
	 */
	if (READ_ONCE(p->prio) < MAX_RT_PRIO)
		priority = MAX_RT_PRIO - READ_ONCE(p->prio);
	else if (READ_ONCE(p->policy) == SCHED_IDLE && !lkl_cpu_is_idle_host(p))
		priority = 240;
	else
		priority = 220 + task_nice(p);
	if (READ_ONCE(p->thread.host_priority.requested) == priority)
		return;
	smp_store_release(&p->thread.host_priority.requested, priority);
	/* The ordinary return-to-user path already tests NOTIFY_RESUME.  Only a
	 * changed priority reaches the host callback; unrelated syscalls do not.
	 */
	set_tsk_thread_flag(p, TIF_NOTIFY_RESUME);
	/* Only changed priorities queue work.  irq_work_queue is lockless and
	 * its CPU kick only publishes event bits while a guest rq lock is held.
	 * The extra task reference lives until the native priority update.
	 */
	get_task_struct(p);
	if (!irq_work_queue(&task_thread_info(p)->host_priority_work->work))
		put_task_struct(p);
}

void lkl_sched_host_priority_apply(struct task_struct *p)
{
	void *handle;
	u64 generation;
	unsigned int requested;

	if (!lkl_smp_ops.thread_set_priority ||
	    !test_tsk_thread_flag(p, TIF_HOST_THREAD))
		return;
	requested = smp_load_acquire(&p->thread.host_priority.requested);
	if (!requested || requested == READ_ONCE(p->thread.host_priority.applied))
		return;	/* unchanged wake/notify: no table lock or native call */
	handle = READ_ONCE(p->thread.host_priority_handle);
	generation = READ_ONCE(p->thread.host_priority_generation);
	if (!handle || !generation)
		return;	/* child not registered yet: its first user exit retries */
	/* The core resolves this identity under its endpoint lock.  The
	 * target additionally pins the native td (FreeBSD) or applies only
	 * on its own live native thread (PS5).  SIGKILL can leave a stale
	 * endpoint until reaping, so the endpoint lock alone is insufficient. */
	lkl_smp_ops.thread_set_priority(handle, generation,
					&p->thread.host_priority);
}

/*
 * Does @p, which goes to sleep now, wake ahead of the threads that compute?
 * A thread that loads files does if it sleeps for the disk, or for the answer
 * to a question it asked over a pipe right after a read, as Wine does after
 * each; and so does whoever gives such answers (fs/pipe.c).  They run for a
 * moment and the next read waits for them.  How much they may take together is
 * the host's to say (lkl_wake_first.h).
 */
static bool lkl_wakes_first(struct task_struct *p)
{
	const bool awaited = p->thread.awaited;

	p->thread.awaited = false;
	return awaited || p->in_iowait ||
	       (p->thread.answers_until && sched_clock() < p->thread.answers_until);
}

void lkl_thread_wait_blocked(struct task_struct *p, int pinned_cpu)
{
	struct lkl_sem *sem = task_thread_info(p)->sched_sem;
	int kind = lkl_cpu_acct_entry_kind();
	u16 key = p->thread.acct_key;

	lkl_cpu_put_blocked(lkl_wakes_first(p));
	lkl_ops->sem_down(sem);
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_sem(task_thread_info(p));
#endif
	if (lkl_cpu_resume_detached(p, pinned_cpu) < 0) {
		lkl_ops->thread_exit();
		unreachable();
	}
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_token(task_thread_info(p));
#endif
	lkl_cpu_acct_hint(kind);
	p->thread.acct_key = key;
}

/* True when the host can change the native priority of a thread other than the caller (FreeBSD: tdfind; PS5: the setter acts only on its own td and
 * returns 0 for any other, so a remote call would take the core's proc lock and walk every endpoint for nothing). */
static inline bool lkl_host_priority_remote(void)
{
	const unsigned int *remote = READ_ONCE(lkl_smp_ops.thread_priority_remote);

	return remote && READ_ONCE(*remote);
}

void lkl_thread_wake_blocked(struct task_struct *p)
{
	/* ttwu has dropped pi_lock and rq->lock here.  FreeBSD resolves and
	 * boosts the native endpoint before posting.  A host that cannot touch
	 * another native thread (PS5) is not asked: the pending boost
	 * (host_priority.requested, TIF_NOTIFY_RESUME set by
	 * lkl_sched_host_priority_changed) is applied by the target itself on
	 * its next user return or bind. */
	if (lkl_host_priority_remote())
		lkl_sched_host_priority_apply(p);
	lkl_ops->sem_up(task_thread_info(p)->sched_sem);
}

bool lkl_thread_schedule_allowed(struct task_struct *prev, unsigned long site)
{
	unsigned int cpu = task_cpu(prev), head;

	if (likely(!switch_state[cpu].borrowed) ||
	    test_tsk_thread_flag(prev, TIF_SCHED_JB))
		return true;

	/* A borrowed carrier cannot wait on prev's semaphore. Remember the
	 * caller of schedule(), not the __schedule() gate: a refused sleep can
	 * otherwise retry forever without ever publishing a stack sample.
	 */
	__atomic_fetch_add(&borrowed_schedule_refusals, 1, __ATOMIC_RELAXED);
	head = borrowed_site_head[cpu];
	if (unlikely(READ_ONCE(borrowed_sites[cpu][head].site) != site)) {
		if (READ_ONCE(borrowed_sites[cpu][head].site))
			head = (head + 1) % LKL_BORROWED_SITES;
		WRITE_ONCE(borrowed_sites[cpu][head].count, 0);
		WRITE_ONCE(borrowed_sites[cpu][head].pid, prev->pid);
		WRITE_ONCE(borrowed_sites[cpu][head].state, READ_ONCE(prev->__state));
		WRITE_ONCE(borrowed_sites[cpu][head].site, site);
		WRITE_ONCE(borrowed_site_head[cpu], head);
	}
	WRITE_ONCE(borrowed_sites[cpu][head].count,
		   READ_ONCE(borrowed_sites[cpu][head].count) + 1);
	/* No task may sleep on a borrowed carrier: its native thread has no
	 * scheduler continuation. Expose the broken caller, but let a runnable
	 * borrower finish and release its token. */
	WARN_ON_ONCE(1);
	BUG_ON(!task_is_running(prev) || !task_is_running(current));
	clear_tsk_need_resched(prev);
	if (current != prev)
		clear_tsk_need_resched(current);
	clear_preempt_need_resched();
	/* The core arms the lease invariant checks only in test blobs. Trap
	 * before acquiring the rq lock, without printing or taking a lock.
	 */
	if (READ_ONCE(lkl_irq_slow) & LKL_IRQ_SLOW_LEASE_CHECK)
		__builtin_trap();
	return false;
}

u64 lkl_thread_borrowed_schedule_refusals(void)
{
	return READ_ONCE(borrowed_schedule_refusals);
}

int lkl_thread_borrowed_schedule_site(unsigned int cpu, unsigned int recent,
				     unsigned long *site, u64 *count,
				     int *pid, unsigned long *state)
{
	unsigned int head, slot;

	if (cpu >= nr_cpu_ids || recent >= LKL_BORROWED_SITES ||
	    !site || !count || !pid || !state)
		return 0;
	head = READ_ONCE(borrowed_site_head[cpu]);
	slot = (head + LKL_BORROWED_SITES - recent) % LKL_BORROWED_SITES;
	*site = READ_ONCE(borrowed_sites[cpu][slot].site);
	*count = READ_ONCE(borrowed_sites[cpu][slot].count);
	*pid = READ_ONCE(borrowed_sites[cpu][slot].pid);
	*state = READ_ONCE(borrowed_sites[cpu][slot].state);
	return *site != 0;
}

static void lkl_thread_schedule_out(void)
{
	struct thread_info *ti = current_thread_info();

	preempt_disable();
	set_ti_thread_flag(ti, TIF_SCHED_JB);
	/*
	 * Only a native bind can resume the synthetic jump wait. Keep it
	 * non-interruptible without charging it as a blocked Linux task.
	 * Parked endpoints remain runnable in native userspace instead.
	 */
	if (!test_ti_thread_flag(ti, TIF_LKL_PARK_PENDING) &&
	    !READ_ONCE(ti->task->thread.ext_user_parked))
		set_current_state(TASK_IDLE);
	preempt_enable_no_resched();
	schedule();
}

void lkl_thread_sched_jb(void)
{
	struct thread_info *ti = current_thread_info();

	lkl_ops->jmp_buf_set(&ti->sched_jb, lkl_thread_schedule_out);
	kasan_unpoison_stack();
}

struct task_struct *lkl_thread_switch_resume(struct thread_info *ti)
{
	/* sem_down pairs with __switch_to's publication before sem_up. */
	if (!ti->sched_handoff)
		return NULL;
	ti->sched_handoff = false;
	return switch_state[ti->cpu].prev;
}

void lkl_thread_switch_finish(void)
{
	struct lkl_switch_state *state = &switch_state[raw_smp_processor_id()];
	u64 start = state->window_start;

	if (start) {
		u64 now = lkl_cpu_acct_tsc();

		state->window_start = 0;
		if (now >= start)
			lkl_cpu_acct_switch_window(now - start);
	}
	/*
	 * A borrower had to block the idle carrier so pick_next_task could
	 * not return the same task. Make it runnable again before this CPU
	 * can end up in the real swapper with no host task to lend the token.
	 */
	if (state->wake_idle) {
		state->wake_idle = false;
		wake_up_process(state->prev);
	}
}

/* The optional global diagnostic histograms have writers on all CPUs. */
static DEFINE_RAW_SPINLOCK(switch_profile_lock);
#define switch_profile_lock_irqsave(flags) \
	raw_spin_lock_irqsave(&switch_profile_lock, flags)
#define switch_profile_unlock_irqrestore(flags) \
	raw_spin_unlock_irqrestore(&switch_profile_lock, flags)
#else
#line 244
static struct task_struct *abs_prev = &init_task;

/* __switch_to's entry / pre-jump stamps of the switch in flight (lease held). */
static u64 acct_sw_enter, acct_sw_exit;
/* A syscall/fault entry is binding its task: its switch slice is bind time. */
static bool acct_bind;
/* The task a bind in flight is binding (lease held); __switch_to classifies the switches to any other task while it is set (bind profiling only). */
static struct task_struct *bind_target;
#endif

extern bool lkl_bindprof_on;
static bool lkl_swtrace_on;
static void lkl_bind_mid_note(struct task_struct *next);
#ifdef CONFIG_LKL_SMP
static void lkl_swtrace_note(const struct lkl_switch_state *state,
			     struct task_struct *prev, struct task_struct *next,
			     bool jump);
#else
static void lkl_swtrace_note(struct task_struct *prev, struct task_struct *next, bool jump);
#endif
static void lkl_bind_wake_note(unsigned int state);
static void lkl_bind_who_note(struct task_struct *task);

#ifdef CONFIG_ARCH_STACKWALK
static __always_inline void lkl_snapshot_sleep(struct task_struct *p, bool jump,
					     unsigned long frame)
{
	if (likely(!READ_ONCE(lkl_sleep_stack_on) || jump ||
		   !(READ_ONCE(p->__state) & (TASK_NORMAL | __TASK_STOPPED |
					    __TASK_TRACED | TASK_PARKED | TASK_FROZEN)) ||
		   READ_ONCE(p->thread.ext_user_parked)))
		return;

	lkl_capture_sleep_stack(p, frame);
}
#endif

#ifdef CONFIG_LKL_SMP
struct task_struct *__switch_to(struct task_struct *prev,
				struct task_struct *next)
{
	struct thread_info *_prev = task_thread_info(prev);
	struct thread_info *_next = task_thread_info(next);
	int cpu = task_cpu(prev);
	struct lkl_switch_state *state = &switch_state[cpu];
	unsigned long _prev_flags = READ_ONCE(_prev->flags);
	struct lkl_jmp_buf _prev_jb;
	bool clear_current = false;
	struct lkl_sem *prev_sem;
	bool host_thread = test_ti_thread_flag(_prev, TIF_HOST_THREAD);
	bool idle_carrier = host_thread && lkl_cpu_is_idle_host(prev);
	bool next_carrier = lkl_cpu_is_idle_host(next);
	/* Exit cleanup may sleep or reschedule. Preserve continuations until
	 * do_task_dead has completed cleanup and makes its terminal switch. */
	bool ext_user_exit = test_bit(TIF_EXT_USER_EXIT_JB, &_prev_flags) &&
		READ_ONCE(prev->__state) == TASK_DEAD;
	bool jump = test_bit(TIF_SCHED_JB, &_prev_flags) ||
		(test_bit(TIF_EXIT_JB, &_prev_flags) &&
		 READ_ONCE(prev->__state) == TASK_DEAD) || ext_user_exit;
	if (ext_user_exit)
		lkl_kobs_syscall_nonreturn(prev);

#ifdef CONFIG_ARCH_STACKWALK
	lkl_snapshot_sleep(prev, jump, (unsigned long)__builtin_frame_address(0));
#endif

	if (unlikely(READ_ONCE(lkl_swtrace_on)))
		lkl_swtrace_note(state, prev, next, jump);

	state->sw_enter = lkl_cpu_acct_tsc();
	state->sw_exit = 0;
	if (unlikely(state->bind && state->bind_target &&
		     next != state->bind_target && READ_ONCE(lkl_bindprof_on)))
		lkl_bind_mid_note(next);
	/* Charge the outgoing task's lease slice; track off-CPU time. */
	lkl_cpu_acct_seg_switch(prev, state->sw_enter,
				state->bind ? LKL_CPU_ACCT_KEY_BIND : -1);
	prev->thread.acct_off_start = state->sw_enter;
	if (next->thread.acct_off_start) {
		next->thread.acct_off_total +=
			state->sw_enter - next->thread.acct_off_start;
		next->thread.acct_off_start = 0;
	}
	_next->sched_handoff = true;
	state->prev = prev;

	if (jump) {
		/* Keep a live, bound task as the next token-acquire hint. A
		 * borrowed carrier or dead task must not outlive this jump.
		 */
		clear_current = READ_ONCE(prev->__state) == TASK_DEAD ||
			state->borrowed;
		state->wake_idle = lkl_cpu_is_idle_host(prev);
		/* Atomic. Must be done before waking or entering next. */
		clear_ti_thread_flag(_prev, TIF_SCHED_JB);
		clear_ti_thread_flag(_prev, TIF_EXIT_JB);
		clear_ti_thread_flag(_prev, TIF_EXT_USER_EXIT_JB);
		_prev_jb = ext_user_exit ? _prev->ext_user_exit_jb :
			_prev->sched_jb;
	}

	BUG_ON(!_next->tid);
	lkl_cpu_switch_owner(_next->tid, next_carrier);
	if (jump) {
		lkl_sched_profile_event(LKL_SCHED_PROFILE_JUMP_SWITCH);
		if (lkl_ops->sched_profile_event &&
		    !lkl_ops->thread_equal(_next->tid, lkl_ops->thread_self()))
			lkl_sched_profile_event(
				LKL_SCHED_PROFILE_REMOTE_JUMP_SWITCH);
	} else {
		lkl_sched_profile_event(LKL_SCHED_PROFILE_NON_JUMP_SWITCH);
	}

	/* After this point, prev must not be dereferenced until its own host
	 * thread resumes: clearing on_cpu lets an early wake migrate it.
	 */
	prev_sem = _prev->sched_sem;
#if defined(LKL_PF) && LKL_PF
	lkl_pf_handoff(next, prev->pid);
#endif
	lkl_sched_handoff_release(prev, next);
	/* The next owner can run before sem_up returns. Do not write its
	 * switch state after publishing the wakeup.
	 */
	state->borrowed = false;
	state->sw_exit = state->window_start = lkl_cpu_acct_tsc();
	if (next_carrier)
		lkl_cpu_carrier_ready(cpu, _next->sched_sem);
	else
		lkl_ops->sem_up(_next->sched_sem);
	if (jump) {
		if (clear_current)
			lkl_thread_set_current(NULL);
		lkl_ops->jmp_buf_longjmp(&_prev_jb, 1);
	}
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(2);	/* after the hand-off: off the next owner's critical path; we wake at the priority we have now */
	if (idle_carrier) {
		lkl_cpu_carrier_switch_wait(cpu, prev_sem);
#if defined(LKL_PF) && LKL_PF
		lkl_pf_wait_sem(_prev);
#endif
		goto resume;
	}
	lkl_ops->sem_down(prev_sem);
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_sem(_prev);
#endif
	/*
	 * A counted notification can precede this hand-off, so a live task
	 * resumes its Linux switch frame only after it owns a CPU token.
	 * arch_free_thread_stack() instead sets dead and posts prev_sem before
	 * joining this native thread. A dead task has no Linux continuation:
	 * exit without the token so an RCU callback joining us while holding
	 * that token cannot deadlock. The join pins prev_sem until thread_exit.
	 */
	for (;;) {
		if (unlikely(READ_ONCE(_prev->dead))) {
			kasan_unpoison_stack();
			lkl_ops->thread_exit();
			unreachable();
		}
		if (lkl_cpu_held_by_self())
			break;
		/*
		 * Shutdown closes CPU admission. A native kernel thread can no
		 * longer finish this switch; let its cleanup join it instead of
		 * waiting forever on the (now unreachable) token.
		 */
		if (unlikely(!host_thread && lkl_cpu_stopping())) {
			kasan_unpoison_stack();
			lkl_ops->thread_exit();
			unreachable();
		}
		lkl_ops->sem_down(prev_sem);
#if defined(LKL_PF) && LKL_PF
		lkl_pf_wait_sem(_prev);
#endif
	}

resume:
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_token(_prev);
#endif
	lkl_cpu_acct_slice_resume();
	return lkl_thread_switch_resume(_prev);
}
#else
struct task_struct *__switch_to(struct task_struct *prev,
				struct task_struct *next)
{
	struct thread_info *_prev = task_thread_info(prev);
	struct thread_info *_next = task_thread_info(next);
	unsigned long _prev_flags = _prev->flags;
	struct lkl_jmp_buf _prev_jb;
	/* Exit cleanup may sleep or reschedule. Preserve continuations until
	 * do_task_dead has completed cleanup and makes its terminal switch. */
	bool ext_user_exit = test_bit(TIF_EXT_USER_EXIT_JB, &_prev_flags) &&
		READ_ONCE(prev->__state) == TASK_DEAD;
	bool jump = test_bit(TIF_SCHED_JB, &_prev_flags) ||
		(test_bit(TIF_EXIT_JB, &_prev_flags) &&
		 READ_ONCE(prev->__state) == TASK_DEAD) || ext_user_exit;
	if (ext_user_exit)
		lkl_kobs_syscall_nonreturn(prev);

#ifdef CONFIG_ARCH_STACKWALK
	lkl_snapshot_sleep(prev, jump, (unsigned long)__builtin_frame_address(0));
#endif

	if (unlikely(READ_ONCE(lkl_swtrace_on)))
		lkl_swtrace_note(prev, next, jump);

	acct_sw_enter = lkl_cpu_acct_tsc();
	acct_sw_exit = 0;
	if (unlikely(acct_bind && bind_target && next != bind_target && READ_ONCE(lkl_bindprof_on)))
		lkl_bind_mid_note(next);
	/* Charge the outgoing task's lease slice; track off-CPU time. */
	lkl_cpu_acct_seg_switch(prev, acct_sw_enter,
				acct_bind ? LKL_CPU_ACCT_KEY_BIND : -1);
	prev->thread.acct_off_start = acct_sw_enter;
	if (next->thread.acct_off_start) {
		next->thread.acct_off_total +=
			acct_sw_enter - next->thread.acct_off_start;
		next->thread.acct_off_start = 0;
	}
	_current_thread_info = _next;
	_next->prev_sched = prev;
	abs_prev = prev;

	if (jump) {
		/* Atomic. Must be done before waking or entering next. */
		clear_ti_thread_flag(_prev, TIF_SCHED_JB);
		clear_ti_thread_flag(_prev, TIF_EXIT_JB);
		clear_ti_thread_flag(_prev, TIF_EXT_USER_EXIT_JB);
		_prev_jb = ext_user_exit ? _prev->ext_user_exit_jb :
			_prev->sched_jb;
	}

	BUG_ON(!_next->tid);
	lkl_cpu_change_owner(_next->tid);
	if (jump) {
		lkl_sched_profile_event(LKL_SCHED_PROFILE_JUMP_SWITCH);
		if (lkl_ops->sched_profile_event &&
		    !lkl_ops->thread_equal(_next->tid, lkl_ops->thread_self()))
			lkl_sched_profile_event(
				LKL_SCHED_PROFILE_REMOTE_JUMP_SWITCH);
	} else {
		lkl_sched_profile_event(LKL_SCHED_PROFILE_NON_JUMP_SWITCH);
	}

#if defined(LKL_PF) && LKL_PF
	lkl_pf_handoff(next, prev->pid);
#endif
	lkl_ops->sem_up(_next->sched_sem);
	acct_sw_exit = lkl_cpu_acct_tsc();
	if (jump)
		lkl_ops->jmp_buf_longjmp(&_prev_jb, 1);
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(2);	/* after the hand-off: off the next owner's critical path; we wake at the priority we have now */
	lkl_ops->sem_down(_prev->sched_sem);
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_sem(_prev);
	lkl_pf_wait_token(_prev);
#endif
	lkl_cpu_acct_slice_resume();

	if (_prev->dead) {
		kasan_unpoison_stack();
		lkl_ops->thread_exit();
	}

	return abs_prev;
}
#endif

int host_task_stub(void *unused)
{
	return 0;
}

#ifdef CONFIG_LKL_SMP
static struct lkl_cpu_acct_switch acct_switch[NR_CPUS] = { { .version = 1 } };
#else
static struct lkl_cpu_acct_switch acct_switch = { .version = 1 };
#endif
static struct lkl_bind_why bind_why = { .version = 1 };
#ifdef CONFIG_LKL_SMP
extern u64 lkl_bindprof_t[NR_CPUS][2];
#else
extern u64 lkl_bindprof_t[2];
#endif

#ifndef CONFIG_LKL_SMP
extern bool lkl_rcu_nowake;			/* kernel/rcu/tiny.c */

void lkl_rcu_nowake_enable(int on)
{
	WRITE_ONCE(lkl_rcu_nowake, on != 0);
}
#endif

void lkl_bind_prof_enable(int on)
{
	WRITE_ONCE(lkl_bindprof_on, on != 0);
}

int lkl_bind_why_snapshot(struct lkl_bind_why *out)
{
	const u64 *src = (const u64 *)&bind_why;
	u64 *dst = (u64 *)out;
	size_t i;

	if (!out)
		return -EINVAL;
	for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
	return 0;
}

/* The __state the entering task had when its bind had to wake it (histogram of the first LKL_BIND_WAKE_STATES distinct values; bind profiling only; lease held). */
static void lkl_bind_wake_note(unsigned int state)
{
	unsigned int i;

	bind_why.wake_n++;
	for (i = 0; i < LKL_BIND_WAKE_STATES; i++) {
		if (bind_why.wake_state[i].n && bind_why.wake_state[i].state == state) {
			bind_why.wake_state[i].n++;
			return;
		}
		if (!bind_why.wake_state[i].n) {
			bind_why.wake_state[i].state = state;
			bind_why.wake_state[i].n = 1;
			return;
		}
	}
	bind_why.wake_state_other++;
}

/* Space-saving heavy hitters over the comm of the tasks that bound (switched) -- who produces the binds.  The lease is held: no concurrent writers. */
static void lkl_bind_who_note(struct task_struct *task)
{
	unsigned int i, min = 0;
	const char *c = task->comm;

	bind_why.who_class[!strncmp(c, "inneros-", 8) ? 0 : !strncmp(c, "kworker", 7) ? 1 : !strncmp(c, "ksoftirqd", 9) ? 2 :
			   !strncmp(c, "idle_host", 9) ? 3 : !strncmp(c, "rcu", 3) ? 4 : 5]++;
	for (i = 0; i < LKL_BIND_MID_COMM; i++) {
		if (!bind_why.who_comm[i].comm[0]) {
			memcpy(bind_why.who_comm[i].comm, task->comm, sizeof(bind_why.who_comm[i].comm));
			bind_why.who_comm[i].n = 1;
			return;
		}
		if (!strncmp(bind_why.who_comm[i].comm, task->comm, sizeof(bind_why.who_comm[i].comm))) {
			bind_why.who_comm[i].n++;
			return;
		}
		if (bind_why.who_comm[i].n < bind_why.who_comm[min].n)
			min = i;
	}
	memcpy(bind_why.who_comm[min].comm, task->comm, sizeof(bind_why.who_comm[min].comm));
	bind_why.who_comm[min].n++;
}

static struct lkl_swtrace_rec swtrace_ring[LKL_SWTRACE_RING];
static u64 swtrace_seq;

void lkl_swtrace_enable(int on)
{
	WRITE_ONCE(lkl_swtrace_on, on != 0);
}

#ifdef CONFIG_LKL_SMP
/* Only the switches that involve a task named "wakecount". */
static void lkl_swtrace_note(const struct lkl_switch_state *state,
			     struct task_struct *prev, struct task_struct *next,
			     bool jump)
{
	struct lkl_swtrace_rec *r;
	unsigned long flags;

	if (strncmp(prev->comm, "wakecount", 10) && strncmp(next->comm, "wakecount", 10))
		return;
	switch_profile_lock_irqsave(flags);
	r = &swtrace_ring[swtrace_seq % LKL_SWTRACE_RING];
	r->tsc = lkl_cpu_acct_tsc();
	memcpy(r->pc, prev->comm, sizeof(r->pc));
	memcpy(r->nc, next->comm, sizeof(r->nc));
	r->ppid = task_pid_nr(prev);
	r->npid = task_pid_nr(next);
	r->pstate = READ_ONCE(prev->__state);
	r->nstate = READ_ONCE(next->__state);
	r->flags = (state->bind ? 1u : 0u) |
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
		   (READ_ONCE(prev->thread.ext_user_parked) ? 2u : 0u) |
		   (READ_ONCE(prev->thread.ext_user_active) ? 32u : 0u) |
#endif
		   (jump ? 4u : 0u) | (READ_ONCE(prev->on_rq) ? 8u : 0u) |
		   (next == state->bind_target ? 16u : 0u);
	WRITE_ONCE(swtrace_seq, swtrace_seq + 1);
	switch_profile_unlock_irqrestore(flags);
}
#else
/* The lease is held: one writer.  Only the switches that involve a task named "wakecount" (its fork children keep the name until exec, and exec is a self-exec). */
static void lkl_swtrace_note(struct task_struct *prev, struct task_struct *next, bool jump)
{
	struct lkl_swtrace_rec *r;

	if (strncmp(prev->comm, "wakecount", 10) && strncmp(next->comm, "wakecount", 10))
		return;
	r = &swtrace_ring[swtrace_seq % LKL_SWTRACE_RING];
	r->tsc = lkl_cpu_acct_tsc();
	memcpy(r->pc, prev->comm, sizeof(r->pc));
	memcpy(r->nc, next->comm, sizeof(r->nc));
	r->ppid = task_pid_nr(prev);
	r->npid = task_pid_nr(next);
	r->pstate = READ_ONCE(prev->__state);
	r->nstate = READ_ONCE(next->__state);
	r->flags = (acct_bind ? 1u : 0u) |
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
		   (READ_ONCE(prev->thread.ext_user_parked) ? 2u : 0u) |
		   (READ_ONCE(prev->thread.ext_user_active) ? 32u : 0u) |
#endif
		   (jump ? 4u : 0u) | (READ_ONCE(prev->on_rq) ? 8u : 0u) | (next == bind_target ? 16u : 0u);
	WRITE_ONCE(swtrace_seq, swtrace_seq + 1);
}
#endif

int lkl_swtrace_snapshot(struct lkl_swtrace *out)
{
	u64 seq = READ_ONCE(swtrace_seq), first, i;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->version = 1;
	out->seq = seq;
	out->n = min_t(u64, seq, LKL_SWTRACE_KEEP);
	first = seq - out->n;
	for (i = 0; i < out->n; i++)
		out->rec[i] = swtrace_ring[(first + i) % LKL_SWTRACE_RING];
	return 0;
}

#ifdef CONFIG_LKL_SMP
static void lkl_bind_mid_note(struct task_struct *next)
{
	unsigned long flags;
	unsigned int i, min = 0;

	switch_profile_lock_irqsave(flags);
	if (next->flags & PF_KTHREAD)
		bind_why.mid_kthread++;
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
	else if (READ_ONCE(next->thread.ext_user_parked))
		bind_why.mid_parked++;
#endif
	else if (is_idle_task(next) || (next->flags & PF_IDLE))
		bind_why.mid_idle++;
	else
		bind_why.mid_other++;
	/*
	 * Space-saving heavy hitters: an existing name counts up; a new
	 * name replaces the least frequent one and inherits its count + 1.
	 */
	for (i = 0; i < LKL_BIND_MID_COMM; i++) {
		if (!bind_why.mid_comm[i].comm[0]) {
			memcpy(bind_why.mid_comm[i].comm, next->comm,
			       sizeof(bind_why.mid_comm[i].comm));
			bind_why.mid_comm[i].n = 1;
			goto out;
		}
		if (!strncmp(bind_why.mid_comm[i].comm, next->comm,
			     sizeof(bind_why.mid_comm[i].comm))) {
			bind_why.mid_comm[i].n++;
			goto out;
		}
		if (bind_why.mid_comm[i].n < bind_why.mid_comm[min].n)
			min = i;
	}
	memcpy(bind_why.mid_comm[min].comm, next->comm,
	       sizeof(bind_why.mid_comm[min].comm));
	bind_why.mid_comm[min].n++;
out:
	switch_profile_unlock_irqrestore(flags);
}
#else
static void lkl_bind_mid_note(struct task_struct *next)
{
	unsigned int i;

	if (next->flags & PF_KTHREAD)
		bind_why.mid_kthread++;
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
	else if (READ_ONCE(next->thread.ext_user_parked))
		bind_why.mid_parked++;
#endif
	else if (is_idle_task(next) || (next->flags & PF_IDLE))
		bind_why.mid_idle++;
	else
		bind_why.mid_other++;
	/* Space-saving heavy hitters over the comm of the tasks that ran instead of the bound one (the lease is held: no concurrent writers): a name already in the table
	 * counts up; a new name replaces the entry with the smallest count and inherits it + 1, so a table that boot-time generators filled does not hide the steady state. */
	{
		unsigned int min = 0;

		for (i = 0; i < LKL_BIND_MID_COMM; i++) {
			if (!bind_why.mid_comm[i].comm[0]) {
				memcpy(bind_why.mid_comm[i].comm, next->comm, sizeof(bind_why.mid_comm[i].comm));
				bind_why.mid_comm[i].n = 1;
				return;
			}
			if (!strncmp(bind_why.mid_comm[i].comm, next->comm, sizeof(bind_why.mid_comm[i].comm))) {
				bind_why.mid_comm[i].n++;
				return;
			}
			if (bind_why.mid_comm[i].n < bind_why.mid_comm[min].n)
				min = i;
		}
		memcpy(bind_why.mid_comm[min].comm, next->comm, sizeof(bind_why.mid_comm[min].comm));
		bind_why.mid_comm[min].n++;
	}
}
#endif

int lkl_cpu_acct_switch_steps(struct lkl_cpu_acct_switch *out)
{
#ifdef CONFIG_LKL_SMP
	const u64 *src = (const u64 *)&acct_switch[0];
#else
	const u64 *src = (const u64 *)&acct_switch;
#endif
	u64 *dst = (u64 *)out;
	size_t i;

	BUILD_BUG_ON(sizeof(*out) != (1 + 4 * LKL_CPU_ACCT_SWITCH_PATHS + 4) *
		     sizeof(u64));
	if (!out)
		return -EINVAL;
#ifdef CONFIG_LKL_SMP
	dst[0] = 1;
	for (i = 1; i < sizeof(*out) / sizeof(u64); i++) {
		u64 sum = 0;
		int cpu;

		for (cpu = 0; cpu < NR_CPUS; cpu++) {
			src = (const u64 *)&acct_switch[cpu];
			sum += READ_ONCE(src[i]);
		}
		dst[i] = sum;
	}
#else
	/* Lock-free: a snapshot may span one bind being added. */
	for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
#endif
	return 0;
}

#ifdef CONFIG_LKL_SMP
/* Updated under the same token as acct_switch[].count[1]. */
static u64 acct_bind_kind[NR_CPUS][LKL_HOST_BIND_KINDS];

void lkl_cpu_acct_bind_snapshot(struct lkl_cpu_bind_acct *out)
{
	unsigned int cpu, kind;

	memset(out, 0, sizeof(*out));
	for_each_possible_cpu(cpu) {
		out->binds += READ_ONCE(acct_switch[cpu].count[1]);
		for (kind = 0; kind < LKL_HOST_BIND_KINDS; kind++)
			out->by_kind[kind] += READ_ONCE(acct_bind_kind[cpu][kind]);
	}
	out->native_time_flushes = lkl_native_time_flush_count();
}

static void lkl_bind_host_task(struct task_struct *task, enum lkl_host_bind_kind kind)
{
	struct thread_info *ti = task_thread_info(task);
	struct task_struct *prev;
	struct lkl_switch_state *state;
	struct lkl_cpu_acct_switch *acct;
	lkl_thread_t tid;
	u64 woke, scheduled, start, sw_enter, sw_exit;
	u64 prof_nsw = 0, stamp[2] = {};
	u64 *prof_stamp;
	unsigned long flags;
	int cpu;
	bool entry, fresh_child, profile;
	bool attach = kind != LKL_HOST_BIND_OTHER;

	if (WARN_ON(!test_ti_thread_flag(ti, TIF_HOST_THREAD)))
		return;
	tid = lkl_ops->thread_self();
	if (attach) {
		unsigned long irq_flags;

		/* exit_mm() leaves a lazy reference that context_switch()
		 * would overwrite when it lends the carrier's active_mm. Drop it
		 * with IRQs enabled: the final mmdrop can wait for remote CPUs.
		 */
		if (!task->mm && task->active_mm) {
			struct mm_struct *mm = task->active_mm;

			task->active_mm = NULL;
			mmdrop_lazy_tlb(mm);
		}
		cpu = raw_smp_processor_id();
		/*
		 * An IRQ drained during mmdrop may have attached this task on
		 * this very thread. Only that fully bound state can skip the
		 * attach; all other unexpected states still fail the scheduler
		 * predicate below.
		 */
		local_irq_save(irq_flags);
		if (unlikely(!READ_ONCE(task->thread.ext_user_parked) &&
			     current == task && READ_ONCE(ti->tid) == tid &&
			     READ_ONCE(task->on_cpu) &&
			     READ_ONCE(task->on_rq))) {
			local_irq_restore(irq_flags);
			return;
		}
		/*
		 * IRQ restore can drain a timer/IPI and re-enter detached
		 * scheduling. Finish the parked transition and install the
		 * carrier identity first so it cannot attach twice.
		 */
		rcu_note_context_switch(false);
		BUG_ON(!lkl_sched_attach_parked(task, tid));
		preempt_count_set(FORK_PREEMPT_COUNT);
		lkl_thread_token_enter(cpu);
		local_irq_restore(irq_flags);
	}

retry:
	cpu = raw_smp_processor_id();
	prev = current;
	state = &switch_state[cpu];
	if (prev != lkl_sched_token_current(cpu)) {
		/* A management bind may replace an endpoint on this host.
		 * The scheduler jump belongs to the runqueue's carrier.
		 */
		unsigned long irq_flags;

		local_irq_save(irq_flags);
		rcu_note_context_switch(false);
		local_irq_restore(irq_flags);
		smp_store_release(&prev->on_cpu, 0);
		lkl_thread_clear_detached(cpu);
		lkl_thread_token_enter(cpu);
		state->borrowed = true;
		prev = current;
	}
	/* Do not let the scheduler pick the target (same native thread)
	 * until the outgoing task has installed its jump continuation.
	 */
	preempt_disable();
	prof_stamp = lkl_bindprof_t[cpu];
	entry = lkl_cpu_acct_entry_kind() != 2;
	profile = unlikely(READ_ONCE(lkl_bindprof_on));
	if (profile) {
		switch_profile_lock_irqsave(flags);
		bind_why.calls++;
		if (entry)
			bind_why.entry_calls++;
		else
			bind_why.nonentry_calls++;
		if (prev == task)
			bind_why.same++;
		else if (is_idle_task(prev) || (prev->flags & PF_IDLE))
			bind_why.from_idle++;
		else if (prev->flags & PF_KTHREAD)
			bind_why.from_kthread++;
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
		else if (READ_ONCE(prev->thread.ext_user_parked))
			bind_why.from_parked++;
#endif
		else
			bind_why.from_other++;
		switch_profile_unlock_irqrestore(flags);
		prof_stamp[0] = prof_stamp[1] = 0;
	}

	if (prev == task) {
		WRITE_ONCE(ti->tid, tid);
		lkl_sched_unpark_bind(task);
		state->borrowed = false;
		acct_switch[cpu].count[0]++;
		if (entry)
			task->thread.acct_key = LKL_CPU_ACCT_KEY_BIND + 1;
		preempt_enable_no_resched();
		return;
	}

	state->bind = entry;
	state->bind_target = profile ? task : NULL;
	if (profile)
		prof_nsw = nr_context_switches_cpu(cpu);
	start = lkl_cpu_acct_tsc();
	fresh_child = READ_ONCE(task->__state) == TASK_NEW;
	if (profile) {
		switch_profile_lock_irqsave(flags);
		if (fresh_child)
			bind_why.fresh_child++;
		else {
			lkl_bind_wake_note(READ_ONCE(task->__state));
			lkl_bind_who_note(task);
		}
		switch_profile_unlock_irqrestore(flags);
	}
	/*
	 * The scheduler validates placement and installs the host tid before
	 * enqueueing, for both a fresh child and an existing task.
	 */
	if (!attach && !lkl_sched_wake_host(task, tid))
		goto retry_on_source;
	woke = lkl_cpu_acct_tsc();
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_begin(task, woke, _RET_IP_,
			  fresh_child ? TASK_NEW : TASK_RUNNING, 3, cpu);
#endif
	preempt_enable_no_resched();
	lkl_thread_sched_jb();
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(3);
	lkl_ops->sem_down(ti->sched_sem);
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_sem(ti);
#endif
	/*
	 * A counted notification may precede this bind's hand-off. Do not
	 * resume the switch or acquire its rq lock until this native thread
	 * actually owns the token, as in __switch_to's semaphore wait.
	 */
	while (!lkl_cpu_held_by_self()) {
		lkl_ops->sem_down(ti->sched_sem);
#if defined(LKL_PF) && LKL_PF
		lkl_pf_wait_sem(ti);
#endif
	}
	lkl_thread_set_current(ti);
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_token(ti);
	lkl_pf_wait_finish(task);
#endif
	prev = lkl_thread_switch_resume(ti);
	lkl_cpu_acct_slice_resume();
	scheduled = lkl_cpu_acct_tsc();
	if (fresh_child)
		lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_CHILD_BIND,
				    scheduled - start, 0);
	state->bind = false;
	state->bind_target = NULL;
	if (entry)
		task->thread.acct_key = LKL_CPU_ACCT_KEY_BIND + 1;

	/* schedule_tail may preempt or migrate: save this token's stamps. */
	sw_enter = state->sw_enter;
	sw_exit = state->sw_exit;
	if (profile) {
		prof_nsw = nr_context_switches_cpu(cpu) - prof_nsw;
		stamp[0] = prof_stamp[0];
		stamp[1] = prof_stamp[1];
	}
	if (fresh_child)
		schedule_tail(prev);
	else
		lkl_sched_finish_bind(prev, kind != LKL_HOST_BIND_EXIT);
	if (profile) {
		u64 nsw = prof_nsw;
		unsigned int b = nsw <= 1 ? 0 : nsw == 2 ? 1 :
				 nsw == 3 ? 2 : nsw < 8 ? 3 : 4;
		bool valid = stamp[0] >= woke && stamp[1] >= stamp[0] &&
			     sw_enter >= stamp[1] && sw_exit;

		switch_profile_lock_irqsave(flags);
		bind_why.nsw_n[b]++;
		bind_why.nsw_tot[b] += scheduled - woke;
		if (valid) {
			bind_why.sched_n++;
			bind_why.sched_jb_tsc += stamp[0] - woke;
			bind_why.sched_pick_tsc += stamp[1] - stamp[0];
			bind_why.sched_sw_tsc += sw_enter - stamp[1];
			bind_why.nsw_valid[b]++;
			bind_why.nsw_jb[b] += stamp[0] - woke;
			bind_why.nsw_pick[b] += stamp[1] - stamp[0];
			bind_why.nsw_sw[b] += sw_enter - stamp[1];
		}
		switch_profile_unlock_irqrestore(flags);
	}
	preempt_disable();
	cpu = raw_smp_processor_id();
	acct = &acct_switch[cpu];
	acct->count[1]++;
	acct_bind_kind[cpu][fresh_child ? LKL_HOST_BIND_FIRST : kind]++;
	acct->wake_tsc[1] += woke - start;
	acct->sched_tsc[1] += scheduled - woke;
	acct->tail_tsc[1] += lkl_cpu_acct_tsc() - scheduled;
	if (sw_exit && sw_enter >= woke && sw_exit >= sw_enter &&
	    scheduled >= sw_exit) {
		acct->jump_split_count++;
		acct->jump_pre_tsc += sw_enter - woke;
		acct->jump_glue_tsc += sw_exit - sw_enter;
		acct->jump_post_tsc += scheduled - sw_exit;
	}
	preempt_enable_no_resched();
	return;

retry_on_source:
	/* A pinned task, or one still on_cpu during its previous handoff,
	 * must be reached through its source token. Only an outer bind can
	 * get here; recursive entries are already on the bound task.
	 */
	if (prev != task) {
		state->bind = false;
		state->bind_target = NULL;
	}
	cpu = task_cpu(task);
	if (!cpumask_test_cpu(cpu, task->cpus_ptr))
		cpu = cpumask_any_and(task->cpus_ptr, cpu_online_mask);
	preempt_enable_no_resched();
	lkl_cpu_put_for_bind();
	/* This internal targeted wait is not subject to ctl budgets: a
	 * recoverable timeout/interruption must not look like a native exit.
	 */
	if (lkl_cpu_get_for(cpu) < 0) {
		/* The host has shut down admission while the bind was waiting. */
		lkl_ops->thread_exit();
		unreachable();
	}
	goto retry;
}

void switch_to_host_task(struct task_struct *task)
{
	/* lkl_cpu_get() already installed this detached endpoint's identity. */
	if (current == task && READ_ONCE(task->thread.ext_user_parked))
		return;
	lkl_bind_host_task(task, LKL_HOST_BIND_OTHER);
}

void lkl_thread_attach(enum lkl_host_bind_kind kind)
{
	lkl_bind_host_task(current, kind);
}
#else
#line 953
void switch_to_host_task(struct task_struct *task)
{
	u64 woke, scheduled, start;
	bool fresh_child;
	unsigned int path;
	bool entry;
	u64 prof_nsw;

	if (WARN_ON(!test_tsk_thread_flag(task, TIF_HOST_THREAD)))
		return;

	lkl_sched_unpark_bind(task);	/* the task is about to run Linux code: it is a kernel context again, whatever the path that binds it */
	task_thread_info(task)->tid = lkl_ops->thread_self();
	/* Syscall/fault entries: the time up to here is their bind stage. */
	entry = lkl_cpu_acct_entry_kind() != 2;

	if (unlikely(READ_ONCE(lkl_bindprof_on))) {
		bind_why.calls++;
		if (entry)
			bind_why.entry_calls++;
		else
			bind_why.nonentry_calls++;
		if (current == task)
			bind_why.same++;
		else if (is_idle_task(current) || (current->flags & PF_IDLE))
			bind_why.from_idle++;
		else if (current->flags & PF_KTHREAD)
			bind_why.from_kthread++;
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
		else if (READ_ONCE(current->thread.ext_user_parked))
			bind_why.from_parked++;
#endif
		else
			bind_why.from_other++;
		lkl_bindprof_t[0] = lkl_bindprof_t[1] = 0;
	}

	if (current == task) {
		acct_switch.count[0]++;
		if (entry)
			task->thread.acct_key = LKL_CPU_ACCT_KEY_BIND + 1;
		return;
	}

	acct_bind = entry;
	bind_target = unlikely(READ_ONCE(lkl_bindprof_on)) ? task : NULL;
	prof_nsw = unlikely(READ_ONCE(lkl_bindprof_on)) ? nr_context_switches_cpu(0) : 0;
	start = lkl_cpu_acct_tsc();
	fresh_child = READ_ONCE(task->__state) == TASK_NEW;
	if (fresh_child && unlikely(READ_ONCE(lkl_bindprof_on)))
		bind_why.fresh_child++;
	if (fresh_child)
		wake_up_new_task(task);
	else {
		if (unlikely(READ_ONCE(lkl_bindprof_on))) {
			lkl_bind_wake_note(READ_ONCE(task->__state));
			lkl_bind_who_note(task);
		}
		wake_up_process(task);
	}
	woke = lkl_cpu_acct_tsc();
	path = 1;
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_begin(task, woke, _RET_IP_,
			  fresh_child ? TASK_NEW : TASK_RUNNING, 3, 0);
#endif
	thread_sched_jb();
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(3);
	lkl_ops->sem_down(task_thread_info(task)->sched_sem);
#if defined(LKL_PF) && LKL_PF
	lkl_pf_wait_sem(task_thread_info(task));
	lkl_pf_wait_token(task_thread_info(task));
	lkl_pf_wait_finish(task);
#endif
	lkl_cpu_acct_slice_resume();
	scheduled = lkl_cpu_acct_tsc();
	/* First bind of a deferred fork/clone child: wake_up_new_task through
	 * its first schedule (patch 0334). */
	if (fresh_child)
		lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_CHILD_BIND,
				    scheduled - start, 0);
	acct_bind = false;
	bind_target = NULL;
	if (entry)
		task->thread.acct_key = LKL_CPU_ACCT_KEY_BIND + 1;
	schedule_tail(abs_prev);
	if (unlikely(READ_ONCE(lkl_bindprof_on))) {
		const u64 nsw = nr_context_switches_cpu(0) - prof_nsw;
		const unsigned int b = nsw <= 1 ? 0 : nsw == 2 ? 1 : nsw == 3 ? 2 : nsw < 8 ? 3 : 4;
		const bool valid = lkl_bindprof_t[0] >= woke && lkl_bindprof_t[1] >= lkl_bindprof_t[0] && acct_sw_enter >= lkl_bindprof_t[1] && acct_sw_exit;

		bind_why.nsw_n[b]++;
		bind_why.nsw_tot[b] += scheduled - woke;
		if (valid) {
			bind_why.sched_n++;
			bind_why.sched_jb_tsc += lkl_bindprof_t[0] - woke;
			bind_why.sched_pick_tsc += lkl_bindprof_t[1] - lkl_bindprof_t[0];
			bind_why.sched_sw_tsc += acct_sw_enter - lkl_bindprof_t[1];
			bind_why.nsw_valid[b]++;
			bind_why.nsw_jb[b] += lkl_bindprof_t[0] - woke;
			bind_why.nsw_pick[b] += lkl_bindprof_t[1] - lkl_bindprof_t[0];
			bind_why.nsw_sw[b] += acct_sw_enter - lkl_bindprof_t[1];
		}
	}
	acct_switch.count[path]++;
	acct_switch.wake_tsc[path] += woke - start;
	acct_switch.sched_tsc[path] += scheduled - woke;
	acct_switch.tail_tsc[path] += lkl_cpu_acct_tsc() - scheduled;
	if (path == 1 && acct_sw_exit && acct_sw_enter >= woke &&
	    acct_sw_exit >= acct_sw_enter && scheduled >= acct_sw_exit) {
		acct_switch.jump_split_count++;
		acct_switch.jump_pre_tsc += acct_sw_enter - woke;
		acct_switch.jump_glue_tsc += acct_sw_exit - acct_sw_enter;
		acct_switch.jump_post_tsc += scheduled - acct_sw_exit;
	}
}
#endif

struct thread_bootstrap_arg {
	struct thread_info *ti;
	int (*f)(void *);
	void *arg;
};

static void thread_bootstrap(void *_tba)
{
	struct thread_bootstrap_arg *tba = (struct thread_bootstrap_arg *)_tba;
	struct thread_info *ti = tba->ti;
	int (*f)(void *) = tba->f;
	void *arg = tba->arg;

#ifdef CONFIG_LKL_SMP
	struct task_struct *prev;

	lkl_thread_set_current(ti);
#endif
	lkl_ops->sem_down(ti->sched_sem);
#ifdef CONFIG_LKL_SMP
	if (ti->dead)
		lkl_ops->thread_exit();
#endif
	lkl_cpu_acct_slice_resume();
#ifndef CONFIG_LKL_SMP
	kfree(tba);
#endif
#ifdef CONFIG_LKL_SMP
	ti->bootstrap_arg = NULL;
	prev = lkl_thread_switch_resume(ti);
	if (prev)
		schedule_tail(prev);
	kfree(tba);
#else
	if (ti->prev_sched)
		schedule_tail(ti->prev_sched);
#endif

	f(arg);
	do_exit(0);
}

int copy_thread(struct task_struct *p, const struct kernel_clone_args *args)
{
	unsigned long esp = (unsigned long)args->fn;
	struct thread_info *ti = task_thread_info(p);
	struct thread_bootstrap_arg *tba;
	struct lkl_task_stack *stack;

	if (lkl_xstate_alloc(p))
		return -ENOMEM;
#ifdef CONFIG_ARCH_STACKWALK
	p->thread.sleep_trace_n = 0;
#endif
	p->thread.acct_key = 0;
	p->thread.acct_off_start = 0;
	p->thread.acct_off_total = 0;
#if defined(LKL_PF) && LKL_PF
	p->thread.pf_seen_window = 0;
#endif
	p->thread.pipe_wrote = p->thread.pipe_read = NULL;
	p->thread.read_file = p->thread.asks_reader = p->thread.awaited = false;
	p->thread.answers_until = 0;
	memset(p->thread.ext_user_window, 0, sizeof(p->thread.ext_user_window));
	p->thread.ext_user_window_next = 0;
#ifdef CONFIG_LKL_SMP
	p->thread.ext_user_parked = false;
	p->thread.detached_since_ns = 0;
	atomic64_set(&p->thread.pending_user_ns, 0);
	atomic64_set(&p->thread.pending_kernel_ns, 0);
	p->thread.ext_direct_blocked = false;
	/* The parent owns its cached page reference and mapping. */
	memset(&p->thread.ext_user_uaccess_cache, 0,
	       sizeof(p->thread.ext_user_uaccess_cache));
#endif
#line 1120
	/*
	 * Native continuations and host-thread ownership cannot cross clone.
	 * This includes io_uring workers with args->fn, not only external-user
	 * children. Each gets a fresh native stack .
	 */
	clear_ti_thread_flag(ti, TIF_HOST_THREAD);
	clear_ti_thread_flag(ti, TIF_SCHED_JB);
	clear_ti_thread_flag(ti, TIF_EXIT_JB);
	clear_ti_thread_flag(ti, TIF_EXT_USER_EXIT_JB);
#ifdef CONFIG_LKL_SMP
	clear_ti_thread_flag(ti, TIF_LKL_PARK_PENDING);
#endif
#ifdef CONFIG_LKL_OBSERVABILITY
	p->thread.kobs_syscall_start_ns = 0;
	p->thread.kobs_syscall_nr = 0;
	p->thread.kobs_syscall_row = -1;
	p->thread.kobs_syscall_active = false;
	p->thread.kobs_syscall_rejected = false;
#endif
	/* New tasks must not inherit a different native endpoint's FPU cookie. */
	memset(&p->thread.xstate_ops, 0, sizeof(p->thread.xstate_ops));
	p->thread.xstate_ctx = (struct lkl_native_thread){};
	p->thread.xstate_error = 0;
	p->thread.ext_user_active = false;
	p->thread.lkl_hostcall = false;
	p->thread.lkl_umh_exec = false;
	p->thread.ext_user_task = NULL;
	p->thread.ext_user_uaccess =
		args->io_thread && lkl_ext_user_mm_managed(p->mm);
	if (!args->fn && lkl_ext_user_active())
		return lkl_ext_user_copy_thread(p, args);

#ifdef CONFIG_LKL_SMP
	/* __cpu_up starts the native continuation for a secondary idle task. */
	if (args->idle)
		return 0;
#endif
	if ((int (*)(void *))esp == host_task_stub) {
		set_ti_thread_flag(ti, TIF_HOST_THREAD);
		return 0;
	}

	tba = kmalloc(sizeof(*tba), GFP_KERNEL);
	if (!tba)
		return -ENOMEM;
	if (lkl_task_stack_get(&stack)) {
		kfree(tba);
		return -ENOMEM;
	}

	tba->f = (int (*)(void *))esp;
	tba->arg = (void *)args->fn_arg;
	tba->ti = ti;
#ifdef CONFIG_LKL_SMP
	ti->bootstrap_arg = tba;
#endif



	ti->tid = stack ? lkl_ops->thread_create_on(thread_bootstrap, tba, stack) :
			  lkl_ops->thread_create(thread_bootstrap, tba);
	if (!ti->tid) {
#ifdef CONFIG_LKL_SMP
		ti->bootstrap_arg = NULL;
#endif
		kfree(tba);
		return -ENOMEM;
	}

	return 0;
}

/**
 * This is called before the kernel initializes, so no kernel calls (including
 * printk) can't be made yet.
 */
int threads_init(void (*fn)(void *), void *arg)
{
	int ret;
	struct thread_info *ti = &init_thread_union.thread_info;

	/*
	 * The in-kernel build uses native threads: the host thread
	 * lkl_start_kernel() created is the boot carrier and runs the kernel's
	 * own init on its own stack, as the original LKL did. fn() takes the CPU
	 * lease and enters start_kernel(); the thread ends up as the idle loop.
	 */
	ret = init_ti(ti);
	if (ret < 0) {
		lkl_printf("lkl: failed to allocate init schedule semaphore\n");
		return ret;
	}
	ti->tid = lkl_ops->thread_self();	/* swapper runs on the boot carrier */
#ifdef CONFIG_LKL_SMP
	lkl_thread_set_current(ti);
#endif
	fn(arg);
	return 0;

}

void threads_cleanup(void)
{
	struct task_struct *p, *t;

	for_each_process_thread(p, t) {
		struct thread_info *ti = task_thread_info(t);

		if (t->pid != 1 && !test_ti_thread_flag(ti, TIF_HOST_THREAD))
			WARN(!(t->flags & PF_KTHREAD),
			     "non kernel thread task %s\n", t->comm);
		WARN(READ_ONCE(t->__state) == TASK_RUNNING,
		     "thread %s still running while halting\n", t->comm);

		kill_thread(ti);
	}

	lkl_ops->sem_free(init_thread_union.thread_info.sched_sem);
}

#ifdef LKL_INLINE_ANATOMY
#undef clear_page
#undef copy_page
/* 8 us = 12,768 cycles at the PS5 TSC (1.596 GHz). Lease held by every caller (page allocator/fault paths run under the CPU lease). */
#define LKL_ANAT_SLOW_TSC 12768ULL

void lkl_anat_clear_page(void *page)
{
	u64 t0 = lkl_cpu_acct_tsc(), d;

	lkl_note_clear(page);
	memset(page, 0, PAGE_SIZE);
	d = lkl_cpu_acct_tsc() - t0;
	lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_CLEAR_PAGE, d, 0);
	if (d > LKL_ANAT_SLOW_TSC)
		lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_CLEAR_SLOW, d, 0);
}

void lkl_anat_copy_page(void *to, void *from)
{
	u64 t0 = lkl_cpu_acct_tsc(), d;

	memcpy(to, from, PAGE_SIZE);
	d = lkl_cpu_acct_tsc() - t0;
	lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_COPY_PAGE, d, 0);
	if (d > LKL_ANAT_SLOW_TSC)
		lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_COPY_SLOW, d, 0);
}
#endif
