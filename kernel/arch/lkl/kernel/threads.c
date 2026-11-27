#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/kernel_stat.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <asm/host_ops.h>
#include <asm/ext_user_mm.h>
#include <asm/ext_user.h>
#include <asm/cpu.h>
#include <asm/sched.h>
#include <asm/switch_to.h>

#include "observability_internal.h"

static int init_ti(struct thread_info *ti)
{
	ti->sched_sem = lkl_ops->sem_alloc(0);
	if (!ti->sched_sem)
		return -ENOMEM;

	ti->dead = false;
	ti->prev_sched = NULL;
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
	}
	lkl_ops->sem_free(ti->sched_sem);
}

void arch_free_thread_stack(struct task_struct *tsk)
{
	struct thread_info *ti = task_thread_info(tsk);

	kill_thread(ti);
	kfree(ti);
}

struct thread_info *_current_thread_info = &init_thread_union.thread_info;

/*
 * schedule() expects the return of this function to be the task that we
 * switched away from. Returning prev is not going to work because we are
 * actually going to return the previous taks that was scheduled before the
 * task we are going to wake up, and not the current task, e.g.:
 *
 * swapper -> init: saved prev on swapper stack is swapper
 * init -> ksoftirqd0: saved prev on init stack is init
 * ksoftirqd0 -> swapper: returned prev is swapper
 */
static struct task_struct *abs_prev = &init_task;

/* __switch_to's entry / pre-jump stamps of the switch in flight (lease held). */
static u64 acct_sw_enter, acct_sw_exit;
/* A syscall/fault entry is binding its task: its switch slice is bind time. */
static bool acct_bind;
/* The task a bind in flight is binding (lease held); __switch_to classifies the switches to any other task while it is set (bind profiling only). */
static struct task_struct *bind_target;

extern bool lkl_bindprof_on;
static bool lkl_swtrace_on;
static void lkl_bind_mid_note(struct task_struct *next);
static void lkl_swtrace_note(struct task_struct *prev, struct task_struct *next, bool jump);
static void lkl_bind_wake_note(unsigned int state);
static void lkl_bind_who_note(struct task_struct *task);

extern void lkl_capture_sleep_stack(struct task_struct *p, unsigned long frame);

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

	/* The context records its own stack when it goes to sleep uninterruptibly (/proc/pid/stack, sysrq-w, hung task: arch/lkl/kernel/stacktrace.c; default off). */
	/* Only a REAL kernel sleep: an external task that is running user code outside the lease (parked) is also in TASK_UNINTERRUPTIBLE, on every syscall/fault exit (g24 hwgl8f: 99.999 % of bind
	 * wakes find state 2): skipping them keeps the knob's cost to the genuine D sleeps. */
	if (unlikely(READ_ONCE(lkl_sleep_stack_on) && (READ_ONCE(prev->__state) & TASK_UNINTERRUPTIBLE) && !READ_ONCE(prev->thread.ext_user_parked)))
		lkl_capture_sleep_stack(prev, (unsigned long)__builtin_frame_address(0));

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

	lkl_ops->sem_up(_next->sched_sem);
	acct_sw_exit = lkl_cpu_acct_tsc();
	if (jump)
		lkl_ops->jmp_buf_longjmp(&_prev_jb, 1);
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(2);	/* after the hand-off: off the next owner's critical path; we wake at the priority we have now */
	lkl_ops->sem_down(_prev->sched_sem);
	lkl_cpu_acct_slice_resume();

	if (_prev->dead) {
		kasan_unpoison_stack();
		lkl_ops->thread_exit();
	}

	return abs_prev;
}

int host_task_stub(void *unused)
{
	return 0;
}

static struct lkl_cpu_acct_switch acct_switch = { .version = 1 };
static struct lkl_bind_why bind_why = { .version = 1 };
extern u64 lkl_bindprof_t[2];
extern bool lkl_bindprof_on;

extern bool lkl_rcu_nowake;			/* kernel/rcu/tiny.c */

void lkl_rcu_nowake_enable(int on)
{
	WRITE_ONCE(lkl_rcu_nowake, on != 0);
}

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

	bind_why.who_class[!strncmp(c, "lkl-", 4) ? 0 : !strncmp(c, "kworker", 7) ? 1 : !strncmp(c, "ksoftirqd", 9) ? 2 :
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

int lkl_cpu_acct_switch_steps(struct lkl_cpu_acct_switch *out)
{
	const u64 *src = (const u64 *)&acct_switch;
	u64 *dst = (u64 *)out;
	size_t i;

	BUILD_BUG_ON(sizeof(*out) != (1 + 4 * LKL_CPU_ACCT_SWITCH_PATHS + 4) *
		     sizeof(u64));
	if (!out)
		return -EINVAL;
	/* Lock-free: a snapshot may span one bind being added. */
	for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
	return 0;
}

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
	thread_sched_jb();
	if (lkl_ops->sleep_pri)
		lkl_ops->sleep_pri(3);
	lkl_ops->sem_down(task_thread_info(task)->sched_sem);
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

	lkl_ops->sem_down(ti->sched_sem);
	lkl_cpu_acct_slice_resume();
	kfree(tba);
	if (ti->prev_sched)
		schedule_tail(ti->prev_sched);

	f(arg);
	do_exit(0);
}

int copy_thread(struct task_struct *p, const struct kernel_clone_args *args)
{
	unsigned long esp = (unsigned long)args->fn;
	struct thread_info *ti = task_thread_info(p);
	struct thread_bootstrap_arg *tba;

	p->thread.acct_key = 0;
	p->thread.acct_off_start = 0;
	p->thread.acct_off_total = 0;
	/*
	 * Native continuations and host-thread ownership cannot cross clone.
	 * This includes io_uring workers with args->fn, not only external-user
	 * children. Each gets a fresh native stack .
	 */
	clear_ti_thread_flag(ti, TIF_HOST_THREAD);
	clear_ti_thread_flag(ti, TIF_SCHED_JB);
	clear_ti_thread_flag(ti, TIF_EXIT_JB);
	clear_ti_thread_flag(ti, TIF_EXT_USER_EXIT_JB);
#ifdef CONFIG_LKL_OBSERVABILITY
	p->thread.kobs_syscall_start_ns = 0;
	p->thread.kobs_syscall_nr = 0;
	p->thread.kobs_syscall_row = -1;
	p->thread.kobs_syscall_active = false;
	p->thread.kobs_syscall_rejected = false;
#endif
	/* New tasks must not inherit a different native endpoint's FPU cookie. */
	memset(&p->thread.xstate_ops, 0, sizeof(p->thread.xstate_ops));
	p->thread.xstate_ctx = NULL;
	p->thread.xstate_error = 0;
	p->thread.ext_user_active = false;
	p->thread.lkl_hostcall = false;
	p->thread.lkl_umh_exec = false;
	p->thread.ext_user_task = NULL;
	p->thread.ext_user_uaccess =
		args->io_thread && lkl_ext_user_mm_managed(p->mm);
	if (!args->fn && lkl_ext_user_active())
		return lkl_ext_user_copy_thread(p, args);

	if ((int (*)(void *))esp == host_task_stub) {
		set_ti_thread_flag(ti, TIF_HOST_THREAD);
		return 0;
	}

	tba = kmalloc(sizeof(*tba), GFP_KERNEL);
	if (!tba)
		return -ENOMEM;

	tba->f = (int (*)(void *))esp;
	tba->arg = (void *)args->fn_arg;
	tba->ti = ti;



	ti->tid = lkl_ops->thread_create(thread_bootstrap, tba);
	if (!ti->tid) {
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
