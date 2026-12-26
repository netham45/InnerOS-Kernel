/*
 * cpu.c: host-op bracketing, lease peek, irq pump, courtesy, shutdown, init.
 * Part of cpu.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

#ifdef CONFIG_LKL_SMP
void lkl_cpu_hostop_arg(u64 a, u64 b)
{
	struct lkl_cpu *cpu = lkl_cpu_this();

	if (cpu) {
		WRITE_ONCE(lkl_cpu_stats(cpu)->hostop.a, a);
		WRITE_ONCE(lkl_cpu_stats(cpu)->hostop.b, b);
	}
}

void lkl_cpu_hostop_begin(unsigned int ph, unsigned long ip)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	struct lkl_cpu_account *acct;

	if (!cpu)
		return;
	acct = lkl_cpu_stats(cpu);
	if (acct->hostop.depth++)
		return;
	WRITE_ONCE(acct->hostop.ip, ip);
	WRITE_ONCE(acct->hostop.start, lkl_cpu_acct_tsc());
	WRITE_ONCE(acct->hostop.ph, ph);
}

void lkl_cpu_hostop_end(void)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	struct lkl_cpu_account *acct;

	if (!cpu)
		return;
	acct = lkl_cpu_stats(cpu);
	if (acct->hostop.depth && !--acct->hostop.depth) {
		u64 dur = READ_ONCE(cpu_prof_k) ?
			lkl_cpu_acct_tsc() - acct->hostop.start : 0;

		if (dur > acct->slice_host.dur) {
			acct->slice_host.dur = dur;
			acct->slice_host.ip = acct->hostop.ip;
			acct->slice_host.a = acct->hostop.a;
			acct->slice_host.b = acct->hostop.b;
			acct->slice_host.ph = acct->hostop.ph;
		}
		WRITE_ONCE(acct->hostop.ph, 0);
	}
}

static u32 lkl_cpu_peek_irq_flags(int nr)
{
	struct lkl_cpu *cpu = &lkl_cpus[nr];
	u32 softirqs;

	softirqs = cpu_online(nr) ?
		READ_ONCE(per_cpu(local_softirq_pending_ref, nr)) : 0;
	return !!READ_ONCE(cpu->events) | ((softirqs & 0xffffu) << 8);
}

/* The oldest IRQ queued to @nr and not yet run (lkl_cpu_kick stamps irq_pend_tsc on the first, lkl_cpu_events_take clears it). */
static void lkl_cpu_peek_irq_pend(int nr, struct lkl_cpu_lease_peek *out)
{
	struct lkl_cpu *cpu = &lkl_cpus[nr];
	unsigned long events = READ_ONCE(cpu->events);
	u64 stamp = READ_ONCE(cpu->irq_pend_tsc) & ~7ULL, now, ms;

	if (!(events & LKL_CPU_EV_IRQ) || !stamp)
		return;
	now = lkl_cpu_acct_tsc();
	ms = now > stamp ? lkl_tsc_cycles_to_ns(now - stamp) / 1000000 : 0;
	if (ms >= out->irq_pend_ms) {
		out->irq_pend_ms = ms;
		out->irq_events = events;
		out->irq_carrier = READ_ONCE(cpu->carrier_wake);
	}
}

int lkl_cpu_lease_peek_cpu(int nr, struct lkl_cpu_lease_peek *out)
{
	struct lkl_cpu *cpu;
	struct lkl_cpu_account *acct;
	int which = nr;
	unsigned int i;
	u64 start;

	if (!out || (nr != -1 && !lkl_cpu_valid(nr)))
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->version = 1;
	if (nr == -1) {
		which = 0;
		for (i = 0; i < lkl_ncpus(); i++) {
			out->count += READ_ONCE(lkl_cpus[i].count);
			out->handoffs += READ_ONCE(lkl_cpus[i].handoffs);
			out->sleepers += READ_ONCE(lkl_cpus[i].target_sleepers);
			out->handoffs += READ_ONCE(lkl_cpus[i].target_handoff);
			out->irq_flags |= lkl_cpu_peek_irq_flags(i);
			lkl_cpu_peek_irq_pend(i, out);
			if (!lkl_cpu_owner(which) && lkl_cpu_owner(i))
				which = i;
		}
	} else {
		out->count = READ_ONCE(lkl_cpus[which].count);
		out->handoffs = READ_ONCE(lkl_cpus[which].handoffs);
		out->irq_flags = lkl_cpu_peek_irq_flags(which);
		out->sleepers = READ_ONCE(lkl_cpus[which].target_sleepers);
		out->handoffs += READ_ONCE(lkl_cpus[which].target_handoff);
		lkl_cpu_peek_irq_pend(which, out);
	}
	cpu = &lkl_cpus[which];
	acct = lkl_cpu_stats(cpu);
	out->owner = lkl_cpu_owner_tid(cpu);
	if (nr <= 0)
		out->sleepers += lkl_cpu_any_sleepers() + READ_ONCE(cpu_advisory_notified);
	out->hold_hint = READ_ONCE(cpu->acct_hint);
	out->pc = READ_ONCE(cpu->acct_pc);
	out->caller_pc = READ_ONCE(cpu->acct_caller_pc);
	out->switches = READ_ONCE(acct->hold_switches);
	start = READ_ONCE(cpu->acct_start);
	if (out->owner && start) {
		u64 now = lkl_cpu_acct_tsc();

		out->held_ms = now > start ?
			lkl_tsc_cycles_to_ns(now - start) / 1000000 : 0;
	}
	out->hostop_ph = READ_ONCE(acct->hostop.ph);
	if (out->hostop_ph) {
		u64 hs = READ_ONCE(acct->hostop.start), now = lkl_cpu_acct_tsc();

		out->hostop_ip = READ_ONCE(acct->hostop.ip);
		out->hostop_a = READ_ONCE(acct->hostop.a);
		out->hostop_b = READ_ONCE(acct->hostop.b);
		out->hostop_ms = hs && now > hs ?
			lkl_tsc_cycles_to_ns(now - hs) / 1000000 : 0;
	}
	/* No remote task dereference: TLS bindings and tasks may disappear. */
	if (out->owner) {
		out->cur_pid = READ_ONCE(cpu->owner_pid);
		out->cur_state = READ_ONCE(cpu->owner_state);
		out->cur_key = READ_ONCE(cpu->owner_key);
		for (i = 0; i < sizeof(out->cur_comm) - 1; i++)
			out->cur_comm[i] = READ_ONCE(cpu->owner_comm[i]);
	}
	return 0;
}

int lkl_cpu_lease_peek(struct lkl_cpu_lease_peek *out)
{
	return lkl_cpu_lease_peek_cpu(-1, out);
}

/*
 * Non-blocking lease acquire (patch 0330): true with the lease held (release
 * with lkl_cpu_put()), false when it is busy or shut down.  Only the short
 * cpu.lock mutex is taken.
 */
bool lkl_cpu_try_get_nowait(void)
{
	return lkl_cpu_try_get() == 1;
}

/*
 * True once lkl_cpu_init() has created the lease's primitives (and not yet torn them down): the earliest point at which taking the lease, even without
 * waiting, is defined.  Core snapshots that run while the kernel is still booting (see lkl_external_guest_census_snapshot()) gate on it.
 */
bool lkl_cpu_ready(void)
{
	return READ_ONCE(cpu_lock) && READ_ONCE(cpu_sem) &&
		READ_ONCE(cpu_advisory_sem) && READ_ONCE(cpu_shutdown_sem);
}
#else

void lkl_cpu_hostop_arg(u64 a, u64 b)
{
	WRITE_ONCE(cpu_hostop.a, a);
	WRITE_ONCE(cpu_hostop.b, b);
}

void lkl_cpu_hostop_begin(unsigned int ph, unsigned long ip)
{
	if (cpu_hostop.depth++)
		return;
	WRITE_ONCE(cpu_hostop.ip, ip);
	WRITE_ONCE(cpu_hostop.start, lkl_cpu_acct_tsc());
	WRITE_ONCE(cpu_hostop.ph, ph);
}

void lkl_cpu_hostop_end(void)
{
	if (cpu_hostop.depth && !--cpu_hostop.depth) {
		u64 dur = READ_ONCE(cpu_prof_k) ? lkl_cpu_acct_tsc() - cpu_hostop.start : 0;

		if (dur > cpu_acct_slice_host.dur) {	/* the longest host op of the slice in progress, for the slow-slice ring */
			cpu_acct_slice_host.dur = dur;
			cpu_acct_slice_host.ip = cpu_hostop.ip;
			cpu_acct_slice_host.a = cpu_hostop.a;
			cpu_acct_slice_host.b = cpu_hostop.b;
			cpu_acct_slice_host.ph = cpu_hostop.ph;
		}
		WRITE_ONCE(cpu_hostop.ph, 0);
	}
}

int lkl_cpu_lease_peek(struct lkl_cpu_lease_peek *out)
{
	unsigned int i;
	u64 start;
#if !(defined(LKL_PF) && LKL_PF)
	struct thread_info *ti;
	struct task_struct *task;
#endif

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->version = 1;
	out->owner = (u64)READ_ONCE(cpu.owner);
	out->count = READ_ONCE(cpu.count);
	out->sleepers = READ_ONCE(cpu.sleepers);
	out->handoffs = READ_ONCE(cpu.handoffs);
	out->irq_flags = (READ_ONCE(cpu.irqs_pending) ? 1u : 0u) |
		(((u32)raw_cpu_read(local_softirq_pending_ref) & 0xffffu) << 8);	/* lock-free plain load of the per-CPU mask, WITHOUT the this_cpu preempt / debug checks of local_softirq_pending(): this runs on the watchdog and sampler host threads without the lease (docs/KERNEL_LKL_KPI.md) */
	out->hold_hint = READ_ONCE(cpu.acct_hint);
	out->pc = READ_ONCE(cpu.acct_pc);
	out->caller_pc = READ_ONCE(cpu.acct_caller_pc);
	out->switches = READ_ONCE(cpu_acct_hold_switches);
	start = READ_ONCE(cpu.acct_start);
	if (out->owner && start) {
		u64 now = lkl_cpu_acct_tsc();

		out->held_ms = now > start ?
			lkl_tsc_cycles_to_ns(now - start) / 1000000 : 0;
	}
	out->hostop_ph = READ_ONCE(cpu_hostop.ph);
	if (out->hostop_ph) {
		u64 hs = READ_ONCE(cpu_hostop.start), now = lkl_cpu_acct_tsc();

		out->hostop_ip = READ_ONCE(cpu_hostop.ip);
		out->hostop_a = READ_ONCE(cpu_hostop.a);
		out->hostop_b = READ_ONCE(cpu_hostop.b);
		out->hostop_ms = hs && now > hs ?
			lkl_tsc_cycles_to_ns(now - hs) / 1000000 : 0;
	}
#if defined(LKL_PF) && LKL_PF
	/* A lock-free peek cannot pin a remote thread_info or task: the owner
	 * may drop the lease and exit before either pointer is dereferenced. */
	if (out->owner) {
		out->cur_pid = READ_ONCE(cpu.pf_owner_pid);
		out->cur_state = READ_ONCE(cpu.pf_owner_state);
		out->cur_key = READ_ONCE(cpu.pf_owner_key);
		for (i = 0; i < sizeof(out->cur_comm) - 1; i++)
			out->cur_comm[i] = READ_ONCE(cpu.pf_owner_comm[i]);
	}
#else
	ti = READ_ONCE(_current_thread_info);
	task = ti ? READ_ONCE(ti->task) : NULL;
	if (task) {
		out->cur_pid = READ_ONCE(task->pid);
		out->cur_state = READ_ONCE(task->__state);
		out->cur_key = READ_ONCE(task->thread.acct_key);
		for (i = 0; i < sizeof(out->cur_comm) - 1; i++)
			out->cur_comm[i] = READ_ONCE(task->comm[i]);
	}
#endif
	if (READ_ONCE(cpu.irqs_pending)) {
		u64 stamp = READ_ONCE(cpu.irq_pend_tsc), now = lkl_cpu_acct_tsc();

		out->irq_pend_ms = stamp && now > stamp ?
			lkl_tsc_cycles_to_ns(now - stamp) / 1000000 : 0;
	}
	return 0;
}

/* UP has just CPU 0; -1 is the aggregate and returns the same view. */
int lkl_cpu_lease_peek_cpu(int nr, struct lkl_cpu_lease_peek *out)
{
	if (nr != 0 && nr != -1)
		return -EINVAL;
	return lkl_cpu_lease_peek(out);
}

/*
 * Non-blocking lease acquire (patch 0330): true with the lease held (release
 * with lkl_cpu_put()), false when it is busy or shut down.  Only the short
 * cpu.lock mutex is taken.
 */
bool lkl_cpu_try_get_nowait(void)
{
	int ret = __cpu_try_get_lock(1, false);

	__cpu_try_get_unlock(ret, 1);
	return ret == 1;
}

/*
 * True once lkl_cpu_init() has created the lease's primitives (and not yet torn them down): the earliest point at which taking the lease, even without
 * waiting, is defined.  Core snapshots that run while the kernel is still booting (see lkl_external_guest_census_snapshot()) gate on it.
 */
bool lkl_cpu_ready(void)
{
	return READ_ONCE(cpu.lock) && READ_ONCE(cpu.sem) && READ_ONCE(cpu.shutdown_sem);
}

#endif

#if defined(LKL_PF) && LKL_PF
#include <asm/lkl_pf.h>
enum {
#define PF_KIND(name, value, desc) LKL_PF_CPU_##name = value,
#include <lkl_pf_kinds_cpu.h>
#undef PF_KIND
};

static unsigned long pf_poll_owner[NR_CPUS];

void lkl_pf_kpc_request(unsigned int nr, unsigned long owner);
void lkl_pf_kpc_request(unsigned int nr, unsigned long owner)
{
	if (nr < ARRAY_SIZE(pf_poll_owner))
		WRITE_ONCE(pf_poll_owner[nr], owner);
}

/* A cooperative sample: the poll caller is a real kernel text PC,
 * but this does not interrupt code that never reaches a poll. */
static void pf_poll_sample(unsigned int nr, unsigned long pc)
{
	unsigned long owner = READ_ONCE(pf_poll_owner[nr]);
	u64 now;

	/* A pending request may outlive a handoff or the exiting native
	 * owner. Do not read guest current unless this thread still owns nr. */
	if (likely(!owner) || owner != lkl_ops->thread_self() ||
	    lkl_cpu_owner(nr) != owner)
		return;
#ifndef CONFIG_LKL_SMP
	if (lkl_cpu_self() == 0)
		lkl_cpu_pf_task_snapshot();
#endif
	now = lkl_pf_now_ns();
	if (!lkl_pf_on(now) ||
	    cmpxchg_relaxed(&pf_poll_owner[nr], owner, 0) != owner)
		return;
	lkl_pf_rec(LKL_PF_CPU_KPC, lkl_pf_gtid(), now, now, pc, 1,
		   (unsigned long)&lkl_cpu_get);
}
#endif

/* ---- holder stack samples (see struct lkl_cpu_samples) ---- */
#if defined(CONFIG_LKL_SMP) && defined(LKL_PS5_TOKEN_SAMPLER)
/* A token's sampler and poller share this slot, never another token's.
 * States 0=idle, 1=requested, 2=exclusive ring writer/reader. */
static unsigned long cpu_sample_lo, cpu_sample_hi;
static struct {
	u32 req;
	unsigned long owner;
	struct lkl_cpu_samples samples;
} cpu_sample_slots[NR_CPUS] ____cacheline_aligned_in_smp;
#else
static struct lkl_cpu_samples cpu_samples = { .version = 1 };
static unsigned long cpu_sample_lo, cpu_sample_hi;
static u32 cpu_sample_req;
#endif

/* Profiling groups of the kernel (core lkl_target.h LKL_TARGET_PROF_KERNEL): bit 0 = keystat / slow ring / host-op duration. */
void lkl_cpu_prof_configure(unsigned int flags)
{
	WRITE_ONCE(cpu_prof_k, !!(flags & 1));
	lkl_futex_acct_enable(!!(flags & 2));
	lkl_wq_acct_enable(!!(flags & 4));
	lkl_sclat_enable(!!(flags & 8));
	lkl_bind_prof_enable(!!(flags & 8));
	lkl_swtrace_enable(!!(flags & 64));	/* LKL_TARGET_SWTRACE (default off): the last context switches of the guest test `wakecount` (kernel/arch/lkl/kernel/threads.c) */
#ifndef CONFIG_LKL_SMP
	lkl_rcu_nowake_enable(!!(flags & 32));	/* LKL_TARGET_RCU_NOWAKE (default off): rcu_qs() sets RCU_SOFTIRQ pending without waking ksoftirqd (kernel/rcu/tiny.c) */
#endif
}

void lkl_cpu_sample_configure(unsigned long text_lo, unsigned long text_hi)
{
	WRITE_ONCE(cpu_sample_lo, text_lo);
	WRITE_ONCE(cpu_sample_hi, text_hi);
}

#if defined(CONFIG_LKL_SMP) && defined(LKL_PS5_TOKEN_SAMPLER)
bool lkl_cpu_sample_request_cpu(unsigned int nr, unsigned long owner)
{
	if (!READ_ONCE(cpu_sample_hi) || nr >= lkl_ncpus() || !owner ||
	    lkl_cpu_owner_tid(&lkl_cpus[nr]) != owner ||
	    READ_ONCE(cpu_sample_slots[nr].req))
		return false;
	/* One requester (the profiler). Publish its identity before the flag. */
	WRITE_ONCE(cpu_sample_slots[nr].owner, owner);
	if (cmpxchg_release(&cpu_sample_slots[nr].req, 0, 1))
		return false;
	WRITE_ONCE(cpu_sample_slots[nr].samples.requested,
		   READ_ONCE(cpu_sample_slots[nr].samples.requested) + 1);
	return true;
}

void lkl_cpu_sample_missed_cpu(unsigned int nr)
{
	if (nr < lkl_ncpus() && cmpxchg(&cpu_sample_slots[nr].req, 1, 0) == 1)
		WRITE_ONCE(cpu_sample_slots[nr].samples.missed,
			   READ_ONCE(cpu_sample_slots[nr].samples.missed) + 1);
}

int lkl_cpu_samples_snapshot_cpu(unsigned int nr, u64 seen, struct lkl_cpu_samples *out)
{
	struct lkl_cpu_samples *samples;
	u64 i, wr;

	if (!out || nr >= lkl_ncpus())
		return -EINVAL;
	if (cmpxchg_acquire(&cpu_sample_slots[nr].req, 0, 2))
		return -EAGAIN;
	samples = &cpu_sample_slots[nr].samples;
	wr = samples->wr;
	out->wr = wr;
	out->requested = samples->requested;
	out->taken = samples->taken;
	out->missed = samples->missed;
	i = wr - min_t(u64, wr, LKL_CPU_SAMPLE_RING);
	for (i = max(i, seen); i < wr; i++)
		out->ring[i % LKL_CPU_SAMPLE_RING] = samples->ring[i % LKL_CPU_SAMPLE_RING];
	smp_store_release(&cpu_sample_slots[nr].req, 0);
	out->version = 1;
	return 0;
}
#else
bool lkl_cpu_sample_request(void)
{
#ifdef CONFIG_LKL_SMP
	if (!READ_ONCE(cpu_sample_hi) || !lkl_cpu_any_owned())
#else
	if (!READ_ONCE(cpu_sample_hi) || !READ_ONCE(cpu.owner))
#endif
		return false;
	if (__sync_val_compare_and_swap(&cpu_sample_req, 0, 1) != 0)
		return false;
#ifdef CONFIG_LKL_SMP
	__atomic_add_fetch(&cpu_samples.requested, 1, __ATOMIC_RELAXED);
#else
	WRITE_ONCE(cpu_samples.requested, READ_ONCE(cpu_samples.requested) + 1);
#endif
	return true;
}

/* The core's sampler withdraws a request the holder did not reach a poll point for (counted). */
void lkl_cpu_sample_missed(void)
{
	if (__sync_val_compare_and_swap(&cpu_sample_req, 1, 0) == 1)
#ifdef CONFIG_LKL_SMP
		__atomic_add_fetch(&cpu_samples.missed, 1, __ATOMIC_RELAXED);
#else
		WRITE_ONCE(cpu_samples.missed, READ_ONCE(cpu_samples.missed) + 1);
#endif
}

int lkl_cpu_samples_snapshot(struct lkl_cpu_samples *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_samples, out, sizeof(*out));
}
#endif

/* Called by the lease holder only (poll points); noinline: its own frame is the innermost one the scan sees. */
#if defined(CONFIG_LKL_SMP) && defined(LKL_PS5_TOKEN_SAMPLER)
static noinline void lkl_cpu_sample_take(struct lkl_cpu *cpu)
#else
static noinline void lkl_cpu_sample_take(void)
#endif
{
	unsigned long sp = (unsigned long)__builtin_frame_address(0);
	unsigned long end = (sp | 0xfffUL) + 1;	/* the end of the 4 KiB page that holds the poll frame: mapped, never beyond the stack */
	unsigned long lo = READ_ONCE(cpu_sample_lo), hi = READ_ONCE(cpu_sample_hi);
	struct lkl_cpu_sample *s;
	struct task_struct *task;
	unsigned long *w;
	unsigned int n = 0, i;
	u64 idx;

#if defined(CONFIG_LKL_SMP) && defined(LKL_PS5_TOKEN_SAMPLER)
	unsigned int nr = cpu->id;
	struct lkl_cpu_samples *samples = &cpu_sample_slots[nr].samples;

	if (!hi || cmpxchg_acquire(&cpu_sample_slots[nr].req, 1, 2) != 1)
		return;
	if (READ_ONCE(cpu_sample_slots[nr].owner) != lkl_cpu_owner_tid(cpu)) {
		WRITE_ONCE(samples->missed, READ_ONCE(samples->missed) + 1);
		smp_store_release(&cpu_sample_slots[nr].req, 0);
		return;
	}
#else
	struct lkl_cpu_samples *samples = &cpu_samples;

#ifdef CONFIG_LKL_SMP
	if (!hi || !lkl_cpu_held_by_self())
		return;
	/* The claimed state keeps competing holders out of the shared ring. */
	if (__sync_val_compare_and_swap(&cpu_sample_req, 1, 2) != 1)
		return;
#else
	if (!hi || !lkl_ops->thread_equal(READ_ONCE(cpu.owner), lkl_ops->thread_self()))
		return;
	if (__sync_val_compare_and_swap(&cpu_sample_req, 1, 0) != 1)
		return;
#endif
#endif
	idx = samples->wr;
	s = &samples->ring[idx % LKL_CPU_SAMPLE_RING];
	memset(s, 0, sizeof(*s));
	s->tsc = lkl_cpu_acct_tsc();
	for (w = (unsigned long *)ALIGN(sp, sizeof(long)); (unsigned long)(w + 1) <= end && n < LKL_CPU_SAMPLE_DEPTH; w++) {
		unsigned long v = READ_ONCE(*w);

		if (v >= lo && v < hi && (!n || s->pc[n - 1] != v))
			s->pc[n++] = v;
	}
	s->n = n;
	task = current;
	if (task) {
		s->key = task->thread.acct_key;
		for (i = 0; i < sizeof(s->comm) - 1; i++)
			s->comm[i] = READ_ONCE(task->comm[i]);
	}
	smp_wmb();
	WRITE_ONCE(samples->wr, idx + 1);
	WRITE_ONCE(samples->taken, READ_ONCE(samples->taken) + 1);
#ifdef CONFIG_LKL_SMP
#if defined(LKL_PS5_TOKEN_SAMPLER)
	smp_store_release(&cpu_sample_slots[nr].req, 0);
#else
	smp_store_release(&cpu_sample_req, 0);
#endif
#endif
}

#ifdef CONFIG_LKL_SMP
void lkl_cpu_poll_irqs(void)
{
	struct lkl_cpu *cpu;

	lkl_cpu_dead_check();
	cpu = lkl_cpu_this();
	if (!cpu)
		return;
#if defined(LKL_PF) && LKL_PF
	pf_poll_sample(cpu->id, (unsigned long)__builtin_return_address(0));
#endif
#if defined(LKL_PS5_TOKEN_SAMPLER)
	if (unlikely(READ_ONCE(cpu_sample_slots[cpu->id].req) == 1) && !in_interrupt())
		lkl_cpu_sample_take(cpu);
#else
	if (unlikely(READ_ONCE(cpu_sample_req) == 1) && !in_interrupt())
		lkl_cpu_sample_take();
#endif
	lkl_cpu_drain(cpu);
}
#else
void lkl_cpu_poll_irqs(void)
{
	lkl_cpu_dead_check();
#if defined(LKL_PF) && LKL_PF
	pf_poll_sample(0, (unsigned long)__builtin_return_address(0));
#endif
	if (unlikely(READ_ONCE(cpu_sample_req)) && !in_interrupt())
		lkl_cpu_sample_take();
	if (likely(!READ_ONCE(cpu.irqs_pending)) || irqs_disabled() ||
	    in_interrupt())
		return;
	lkl_ops->mutex_lock(cpu.lock);
	if (!cpu.irqs_pending) {
		lkl_ops->mutex_unlock(cpu.lock);
		return;
	}
	cpu.irqs_pending = false;
	lkl_cpu_acct_irq_defer_add(lkl_cpu_acct_tsc() - cpu.irq_pend_tsc);
	lkl_ops->mutex_unlock(cpu.lock);
	run_irqs();
}
#endif

#ifndef CONFIG_LKL_SMP
/*
 * Lease courtesy (patch 0322, extended to every task in process context in v16.2).  The CPU lease is work-conserving: while
 * any Linux task is runnable the lease is never released, so a guest syscall thread blocked in lkl_cpu_get() waits for every
 * running task (background kernel threads: kcompactd, kswapd, ksoftirqd, jbd2, kworkers; and a syscall task in a long
 * in-kernel loop) to go idle first.  F190 held the lease for 48 s in >0.66 ms holds, a third of that by kernel threads.
 *
 * At a cond_resched() (the sleepable-context contract: never in atomic, spinlock or RCU-read context; this UP, PREEMPT_NONE,
 * TINY_RCU kernel has no preempt_count for spinlocks/RCU, so the call SITE carries the guarantee and no other site may call
 * this) a task that has kept the lease for LKL_CPU_COURTESY_TSC cycles while host threads are blocked on it sleeps briefly
 * instead: with no runnable task the scheduler idles, the lease is released and the oldest waiter enters.  A syscall (host)
 * task parks exactly like a blocking read(): its endpoint thread waits on sched_sem; the lease hold is measured from the
 * outermost acquisition, so a syscall that merely entered is never parked early.  The sleep is bounded and only paid while a
 * waiter exists.
 */
#define LKL_CPU_COURTESY_TSC 500000ULL		/* ~300 us of lease hold */

bool lkl_cpu_courtesy_due(void)
{
	unsigned int waiters;

	if (unlikely(READ_ONCE(cpu_sample_req)))
		lkl_cpu_sample_take();
	if (!task_is_running(current) || preempt_count() || irqs_disabled() || is_idle_task(current) ||
	    (current->flags & (PF_EXITING | PF_IDLE)))
		return false;
	waiters = READ_ONCE(cpu.sleepers) + READ_ONCE(cpu.handoffs);
	if (!waiters || READ_ONCE(cpu.count) != 1 || !READ_ONCE(cpu.owner))
		return false;
	return lkl_cpu_acct_tsc() - READ_ONCE(cpu.acct_start) >=
		LKL_CPU_COURTESY_TSC;
}

void lkl_cpu_courtesy_sleep(void)
{
	DEFINE_WAIT(wait);
	ktime_t safety = ms_to_ktime(2);

	if (!lkl_courtesy_lease) {
		usleep_range(100, 150);
		return;
	}
	/*
	 * Each parked kthread owns a stack wait entry: a single task pointer
	 * would lose earlier sleepers when several kthreads drain the runqueue.
	 * Publish TASK_IDLE before schedule can release the lease.  The next
	 * outermost get wakes all entries; autoremove keeps stale entries out
	 * of later acquisitions, and finish_wait handles timeout/spurious wake.
	 */
	prepare_to_wait(&lkl_courtesy_wait, &wait, TASK_IDLE);
	schedule_hrtimeout(&safety, HRTIMER_MODE_REL);
	finish_wait(&lkl_courtesy_wait, &wait);
}

#else
/*
 * Lease courtesy with several CPUs.  A thread that comes from its program into Linux, or that a wakeup only posted, is on no runqueue: it stands in line for any CPU,
 * whatever its priority, and gets one that has nothing else to run.  Loads of a game (its threads reclaim, kswapd and the workers write out) had something to run on every
 * CPU for tens of ms, with up to 24 threads in line, the sound's among them.  At a cond_resched() (see above for what that guarantees) a task that has had its CPU for
 * LKL_CPU_COURTESY_NS therefore steps aside while threads are in line for which no other CPU is being cleared; what else is queued on its CPU does the same in its turn.
 * They are all queued again as soon as one from the line has the CPU, and next when it is done.
 */
#define LKL_CPU_COURTESY_NS NSEC_PER_MSEC

bool lkl_cpu_courtesy_due(void)
{
	struct lkl_cpu *cpu;
	int nr;

	if (likely(!lkl_cpu_waiters()))
		return false;
	if (!task_is_running(current) || preempt_count() || irqs_disabled() || is_idle_task(current) || rt_or_dl_task(current) ||
	    (current->flags & (PF_EXITING | PF_IDLE)) || lkl_cpu_is_idle_host(current))
		return false;
	/* on no runqueue, and something is queued here: it is put on the queue first (__cond_resched) */
	if (READ_ONCE(current->thread.ext_user_parked) && lkl_sched_needs_pass())
		return false;
	nr = lkl_cpu_self();
	if (nr < 0)
		return false;
	cpu = &lkl_cpus[nr];
	return cpu->count == 1 && lkl_tsc_cycles_to_ns(lkl_cpu_acct_tsc() - cpu->acct_start) >= LKL_CPU_COURTESY_NS &&
		lkl_cpu_any_sleepers() + READ_ONCE(cpu->target_sleepers) > hweight_long(READ_ONCE(cpu_courtesy) & ~BIT(nr));
}

void lkl_cpu_courtesy_sleep(void)
{
	ktime_t nobody_came = 200 * NSEC_PER_USEC;
	int nr = lkl_cpu_self();
	DEFINE_WAIT(wait);

	/* on no runqueue itself: it goes to the end of the line at once */
	if (READ_ONCE(current->thread.ext_user_parked)) {
		lkl_cpu_yield_detached(current);
		return;
	}
	/* This CPU goes to nobody before the task sleeps. */
	prepare_to_wait(&lkl_cpus[nr].courtesy_wait, &wait, TASK_UNINTERRUPTIBLE);
	__atomic_fetch_or(&cpu_courtesy, BIT(nr), __ATOMIC_RELAXED);
	schedule_hrtimeout(&nobody_came, HRTIMER_MODE_REL);
	finish_wait(&lkl_cpus[nr].courtesy_wait, &wait);
	/* No thread with a task of its own came (a timer's or a device's did): left there, the mark would keep the other CPUs from stepping aside. */
	if (READ_ONCE(cpu_courtesy) & BIT(nr))
		__atomic_fetch_and(&cpu_courtesy, ~BIT(nr), __ATOMIC_RELAXED);
}
#endif

void lkl_cpu_courtesy_done(u64 slept_tsc, unsigned int waiters)
{
	lkl_cpu_acct_ph_add_aux(LKL_CPU_ACCT_PH_KTHREAD_COURTESY, slept_tsc, 0,
				waiters);
}

#ifdef CONFIG_LKL_SMP
static unsigned int lkl_cpu_irq_owner_kind(struct lkl_cpu *cpu)
{
	unsigned int kind = READ_ONCE(cpu->acct_hint);

	return READ_ONCE(cpu->count) && kind && kind <= LKL_CPU_ACCT_HOLD_KINDS ?
		kind - 1 : LKL_CPU_ACCT_HOLD_KINDS;
}

bool lkl_cpu_events_pending(int nr)
{
	return READ_ONCE(lkl_cpus[nr].events) != 0;
}

static void lkl_cpu_wake_idle_mask(unsigned long targets)
{
	if (__sync_fetch_and_add(&cpu_shutdown_gate, 1) < MAX_THREADS &&
	    !READ_ONCE(cpu_quiesced)) {
		while (targets) {
			int nr = __ffs(targets);

			targets &= targets - 1;
			lkl_cpu_maybe_wake_idle(&lkl_cpus[nr]);
		}
	}
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
}

/* At IRQ-enable/rq unlock, put, or a poll with IRQs enabled only. */
void lkl_cpu_flush_idle_wakes(int sender)
{
	struct lkl_cpu *cpu = &lkl_cpus[sender];
	unsigned long targets;

	if (!READ_ONCE(cpu->deferred_idle_wakes) ||
	    lkl_cpu_self() != sender || in_interrupt())
		return;
	targets = xchg(&cpu->deferred_idle_wakes, 0UL);
	if (targets)
		lkl_cpu_wake_idle_mask(targets);
}

void lkl_cpu_kick(int nr, unsigned long events)
{
	struct lkl_cpu *cpu;
	int sender;

	if (!lkl_cpu_valid(nr))
		return;
	cpu = &lkl_cpus[nr];
	/* Approximate age of a deferred IRQ batch; delivery doesn't use it. */
	if ((events & LKL_CPU_EV_IRQ) && !READ_ONCE(cpu->irq_pend_tsc)) {
		u64 stamp = lkl_cpu_acct_tsc() & ~7ULL;

		if (stamp)
			cmpxchg(&cpu->irq_pend_tsc, 0,
				stamp | lkl_cpu_irq_owner_kind(cpu));
	}
	__atomic_fetch_or(&cpu->events, events, __ATOMIC_SEQ_CST);
	/* The releasing holder also rechecks the bits after clearing owner. */
	if (lkl_cpu_owner_tid(cpu) ||
	    (READ_ONCE(cpu->carrier_wake) &
	     (LKL_IDLE_WAITING | LKL_IDLE_CREDIT | LKL_IDLE_CANCELLED)) !=
	    LKL_IDLE_WAITING)
		return;
	sender = lkl_cpu_self();
	if (sender >= 0) {
		/*
		 * Guest code may hold a runqueue lock. Only publish here;
		 * the logical sender (or its scheduler successor) posts the
		 * host semaphore after unlocking. Do not claim the idle latch
		 * until then; the target can still be released and borrowable.
		 */
		__atomic_fetch_or(&lkl_cpus[sender].deferred_idle_wakes,
				  BIT(nr), __ATOMIC_RELAXED);
	} else {
		lkl_cpu_wake_idle_mask(BIT(nr));
	}
}

unsigned long lkl_cpu_events_take(int nr)
{
	struct lkl_cpu *cpu = &lkl_cpus[nr];
	unsigned long events = lkl_cpu_events_pending(nr) ?
		xchg(&cpu->events, 0UL) : 0;

	if (events & LKL_CPU_EV_IRQ) {
		u64 stamp = xchg(&cpu->irq_pend_tsc, 0);
		u64 now = lkl_cpu_acct_tsc();

		if (stamp && now >= (stamp & ~7ULL)) {
			lkl_cpu_acct_irq_defer(cpu, stamp & 7, now - (stamp & ~7ULL));
#if defined(LKL_PF) && LKL_PF
			if (lkl_pf_active() && lkl_pf_target()) {
				u64 start = lkl_pf_tsc_ns(stamp & ~7ULL);
				u64 end = lkl_pf_tsc_ns(now);

				if (lkl_pf_on(start))
					lkl_pf_rec(0x708, lkl_pf_gtid(), start, end,
						   nr, end - start,
						   (u32)cpu->acct_hint | ((stamp & 7ULL) << 32));
			}
#endif
		}
	}
	return events;
}

int lkl_cpu_try_run_irq(int irq)
{
	unsigned long targets = lkl_irq_target_mask(irq);
	struct lkl_cpu *cpu = NULL;
	unsigned int count = lkl_ncpus();
	int preferred = irq % count, queued = -1, ret = 0;
	int pass, offset;

	/* Prefer idle carriers, then any available token. A held token only
	 * receives a deferred IRQ if every eligible free token was tried. */
	PF_TOKEN_STAMP(pf_request);
	for (pass = 0; pass < 2; pass++) {
		for (offset = 0; offset < count; offset++) {
			int nr = (preferred + offset) % count;

			if (!(targets & BIT(nr)) || !cpu_online(nr))
				continue;
			if (queued < 0)
				queued = nr;
			if (!pass &&
			    (READ_ONCE(lkl_cpus[nr].carrier_wake) &
			     (LKL_IDLE_WAITING | LKL_IDLE_CREDIT |
			      LKL_IDLE_CANCELLED)) != LKL_IDLE_WAITING)
				continue;
			ret = __cpu_try_get_lock(1, LKL_CPU_PROBE, nr, true,
						 0, &cpu);
			if (ret > 0) {
				if (cpu->count == 1)
					cpu->acct_hint = LKL_CPU_ACCT_HOLD_IRQ + 1;
				pf_token_acquired(nr, cpu->count, PF_TOKEN_TRY, 0,
						  NULL, pf_request, cpu->acct_start);
				__cpu_try_get_unlock(ret, 1);
				if (cpu->count == 1)
					lkl_cpu_enter(cpu);
				return ret;
			}
			__cpu_try_get_unlock(ret, 1);
			if (ret == -2 || ret == -1)
				return ret;
			if (ret == -EAGAIN) {
				/* We observed this eligible CPU idle before the
				 * global lease-lock probe lost contention.  Queue
				 * there, not on the busy preferred CPU. */
				if (!pass)
					queued = nr;
				goto defer;
			}
		}
	}
defer:
	if (queued >= 0)
		lkl_irq_queue(queued, irq);
	return queued >= 0 ? 0 : -EINVAL;
}





void lkl_cpu_shutdown(void)
{
	struct lkl_cpu_cancelled cancelled;
	bool shutdown;

	lkl_ops->mutex_lock(cpu_lock);
	/* Keep primitives alive through the notifications below. */
	__sync_fetch_and_add(&cpu_shutdown_gate, MAX_THREADS + 1);
	lkl_cpu_mark_slow_locked(-1);
	lkl_cpu_cancel_waiters(&cancelled);
	shutdown = lkl_cpu_finish_shutdown();
	lkl_ops->mutex_unlock(cpu_lock);
	lkl_cpu_post_cancelled(&cancelled);
	if (shutdown)
		lkl_ops->sem_up(cpu_shutdown_sem);
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
}

/*
 * Core HALT with live processes: Linux is not halted (threads_cleanup() would free sched_sems under blocked threads) but it must STOP before the
 * host threads that carry its tasks are unwound.  A task asleep in schedule() keeps its hrtimer_sleeper / wait entries on its host thread's stack
 * and they stay linked into Linux structures; if that stack is freed while another thread still runs Linux (a kworker arming a timer) the next
 * walk reads freed memory (k7rc1 HALT panic: timerqueue_add on a freed kstack node).
 *
 * This is NOT lkl_cpu_shutdown(): the shutdown gate also drives LKL's real shutdown (arch_cpu_idle frees the cpu objects and exits the idle thread
 * while it still holds the lease; woken sleepers leave), which must not happen under live tasks.  Quiescing sets a separate flag that only makes
 * lease acquisition fail (as after a shutdown: lkl_cpu_get() returns 0, irq entries are refused) and reports whether Linux has stopped.
 *
 * lkl_cpu_quiesce_try(): closes admission lock-free and reports observed owners.
 * lkl_cpu_quiesce_confirm(): serializes with the admission flag check and owner
 * publication. SMP uses a non-unwinding trylock; -EBUSY also means an overlapping
 * transition, so a DEAD waiter retries without blocking in the lock.
 */
void lkl_cpu_quiesce_arm(void (*notify)(void))
{
	WRITE_ONCE(cpu_quiesce_notify, notify);
}

int lkl_cpu_quiesce_try(void)
{
	if (!READ_ONCE(cpu_lock))
		return 0;	/* lkl_cpu_init() never ran (the host selftest raises DEAD before any BOOT): no Linux ran, and Linux must stay startable for the BOOT that follows */
	WRITE_ONCE(cpu_quiesced, true);
	__sync_synchronize();
	return lkl_cpu_any_owned() ? -EBUSY : 0;
}

static unsigned int cpu_confirming;

int lkl_cpu_quiesce_confirm(void)
{
	struct lkl_cpu_cancelled cancelled;
	struct lkl_mutex *lock;
	unsigned int gate;
	int ret = -EBUSY;

	/* Competing confirmers must not count each other's transient pins. */
	if (cmpxchg(&cpu_confirming, 0U, 1U))
		return ret;
	lkl_cpu_quiesce_try();
	if (!READ_ONCE(cpu_lock) && READ_ONCE(cpu_shutdown_gate) < MAX_THREADS) {
		ret = 0;
		goto unguard;
	}
	gate = __sync_fetch_and_add(&cpu_shutdown_gate, 1);
	if (gate >= MAX_THREADS) {
		if (gate == MAX_THREADS && smp_load_acquire(&cpu_shutdown_signalled))
			ret = 0;
		goto unpin;
	}
	lock = READ_ONCE(cpu_lock);
	if (!lock || !lkl_smp_ops.mutex_trylock(lock))
		goto unpin;
	if (!lkl_cpu_any_owned())
		ret = 0;
	lkl_cpu_cancel_waiters(&cancelled);
	lkl_ops->mutex_unlock(lock);
	lkl_cpu_post_cancelled(&cancelled);
	/* Includes releases after owner clear, admission and cancelled sleepers. */
	if (__sync_fetch_and_add(&cpu_shutdown_gate, 0) != 1 ||
	    lkl_cpu_any_active())
		ret = -EBUSY;
unpin:
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
unguard:
	smp_store_release(&cpu_confirming, 0);
	return ret;
}

void lkl_cpu_dead_release(void)
{
	int nr = lkl_cpu_self_host();
	struct lkl_cpu *cpu = nr < 0 ? NULL : &lkl_cpus[nr];
	struct lkl_cpu_cancelled cancelled;

	if (!cpu)
		goto control;
	/*
	 * This lock cannot unwind on contention. Other holders only update
	 * bounded token metadata; they never wait for a task or call Linux
	 * scheduling under it, and cancellation wakes run after unlocking.
	 */
	lkl_ops->mutex_lock(cpu_lock);
	WRITE_ONCE(cpu_quiesced, true);
	__sync_fetch_and_add(&cpu_shutdown_gate, 1);
	cpu->count = 0;
	lkl_cpu_cancel_waiters(&cancelled);
	lkl_cpu_release_locked(cpu);
	lkl_cpu_post_cancelled(&cancelled);
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
control:
	if (lkl_host_control_owned())
		lkl_cpu_release_control();
}

void __noreturn lkl_cpu_stop_local(void)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	unsigned int count;

	if (cpu) {
		lkl_ops->mutex_lock(cpu_lock);
		cpu->count = 0;
		__sync_fetch_and_add(&cpu_shutdown_gate, 1);
		count = lkl_cpu_cancel_target_waiters(cpu);
		lkl_cpu_release_locked(cpu);
		for (; count; count--)
			lkl_ops->sem_up(cpu->target_sem);
		__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
	}
	lkl_ops->thread_exit();
	unreachable();
}

static void lkl_cpu_cleanup(bool shutdown)
{
	unsigned int nr;

	while (__sync_fetch_and_add(&cpu_shutdown_gate, 0) > MAX_THREADS ||
	       lkl_cpu_any_active())
		cpu_relax();

	if (shutdown)
		lkl_ops->sem_up(cpu_shutdown_sem);
	else if (cpu_shutdown_sem)
		lkl_ops->sem_free(cpu_shutdown_sem);
	if (cpu_sem)
		lkl_ops->sem_free(cpu_sem);
	if (cpu_advisory_sem)
		lkl_ops->sem_free(cpu_advisory_sem);
	for (nr = 0; nr < NR_CPUS; nr++) {
		if (lkl_cpus[nr].target_sem)
			lkl_ops->sem_free(lkl_cpus[nr].target_sem);
		lkl_cpus[nr].target_sem = NULL;
	}
	if (cpu_lock)
		lkl_ops->mutex_free(cpu_lock);
	WRITE_ONCE(cpu_sem, NULL);
	WRITE_ONCE(cpu_advisory_sem, NULL);
	WRITE_ONCE(cpu_shutdown_sem, NULL);
	WRITE_ONCE(cpu_lock, NULL);
}

void lkl_cpu_wait_shutdown(void)
{
	lkl_ops->sem_down(cpu_shutdown_sem);
	lkl_cpu_cleanup(false);
}

/* Boot failed before any Linux continuation could acquire the CPU. */
void lkl_cpu_abort_init(void)
{

	lkl_cpu_cleanup(false);
}



void wakeup_idle_host_task(void);

void lkl_cpu_register_idle_host(int nr, struct task_struct *task)
{
	struct lkl_cpu *cpu = &lkl_cpus[nr];

	if (task)
		WRITE_ONCE(cpu->carrier_wake, 0);
	smp_store_release(&cpu->idle_host, task);
}

bool lkl_cpu_is_idle_host(const struct task_struct *task)
{
	int nr = task_cpu(task);

	return lkl_cpu_valid(nr) && task == READ_ONCE(lkl_cpus[nr].idle_host);
}

void lkl_cpu_carrier_ready(int nr, struct lkl_sem *sem)
{
	lkl_cpu_carrier_post(&lkl_cpus[nr], sem, LKL_IDLE_READY);
}

void lkl_cpu_carrier_retire(int nr, struct lkl_sem *sem)
{
	lkl_cpu_carrier_post(&lkl_cpus[nr], sem, LKL_IDLE_RETIRE);
}

/* No sleeping with the gate pinned or the transition lock held. With the
 * shutdown sentinel set, no new locked owner can enter, and the static
 * owner and wake words suffice even after the lock has been destroyed.
 */
static bool lkl_cpu_carrier_cancel(struct lkl_cpu *cpu)
{
	unsigned int gate = __sync_fetch_and_add(&cpu_shutdown_gate, 1);
	struct lkl_mutex *lock = NULL;
	unsigned int old;
	bool cancelled = false;

	if (gate < MAX_THREADS) {
		lock = READ_ONCE(cpu_lock);
		if (!lock || !lkl_smp_ops.mutex_trylock(lock))
			goto out;
	}
	old = READ_ONCE(cpu->carrier_wake);
	while (!lkl_cpu_owner_tid(cpu) && !(old & LKL_IDLE_NOMINATED)) {
		if (try_cmpxchg(&cpu->carrier_wake, &old,
				old | LKL_IDLE_CANCELLED)) {
			cancelled = true;
			break;
		}
	}
	if (lock)
		lkl_ops->mutex_unlock(lock);
out:
	__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
	return cancelled;
}

/* A kick grant can predate READY, even after owner publication. Only the
 * READY acknowledgement consumes the nomination or resumes a switch.
 */
static unsigned int lkl_cpu_carrier_wait(struct lkl_cpu *cpu,
					struct lkl_sem *sem)
{
	bool dead = false;

	for (;;) {
		unsigned int old = READ_ONCE(cpu->carrier_wake);
		unsigned int clear = LKL_IDLE_CREDIT | LKL_IDLE_READY | LKL_IDLE_RETIRE;
		enum lkl_carrier_wait mode = LKL_CARRIER_REPORT_DEAD;

		if (old & LKL_IDLE_NOMINATED)
			mode = LKL_CARRIER_GRANT;
		else if (dead)
			mode = LKL_CARRIER_SLICE;

		if (!lkl_smp_ops.sem_down_carrier(sem, mode)) {
			/* Real shutdown already closed admission. */
			if (!dead && READ_ONCE(cpu_shutdown_gate) < MAX_THREADS)
				lkl_cpu_quiesce_try();
			dead = true;
			if (lkl_cpu_carrier_cancel(cpu)) {
				lkl_smp_ops.dead_unwind();
				unreachable();
			}
			continue;
		}

		old = READ_ONCE(cpu->carrier_wake);
		do {
			if (old & LKL_IDLE_READY)
				clear |= LKL_IDLE_NOMINATED | LKL_IDLE_WAITING;
		} while (!try_cmpxchg(&cpu->carrier_wake, &old, old & ~clear));
		if (old & LKL_IDLE_RETIRE) {
			kasan_unpoison_stack();
			lkl_ops->thread_exit();
			unreachable();
		}
		if (!(old & LKL_IDLE_NOMINATED) || (old & LKL_IDLE_READY))
			return old;
	}
}

void lkl_cpu_carrier_switch_wait(int nr, struct lkl_sem *sem)
{
	struct lkl_cpu *cpu = &lkl_cpus[nr];

	while (!(lkl_cpu_carrier_wait(cpu, sem) & LKL_IDLE_READY))
		;
}

void lkl_cpu_idle_release(int nr)
{
	struct lkl_cpu *cpu = &lkl_cpus[nr];
	struct task_struct *idle = READ_ONCE(cpu->idle_host);
	struct lkl_sem *sem;
	lkl_thread_t self = lkl_ops->thread_self();

	if (!idle || READ_ONCE(cpu->count) != 1 ||
	    !lkl_cpu_thread_equal(lkl_cpu_owner_tid(cpu), self))
		LKL_CPU_PROTOCOL_BUG("%s: idle without outermost token\n", __func__);
	sem = task_thread_info(idle)->sched_sem;

	if (!lkl_cpu_stopping()) {
		lkl_cpu_drain(cpu);
		if (!irqs_disabled() && !in_interrupt())
			lkl_cpu_flush_idle_wakes(nr);
		if (need_resched() || lkl_sched_needs_pass())
			return;
		lkl_sched_carrier_sleep();
	}
	lkl_cpu_acct_hold_end(cpu);
	lkl_thread_token_leave(false);
	lkl_ops->mutex_lock(cpu_lock);
	cpu->count = 0;
	__atomic_fetch_or(&cpu->carrier_wake, LKL_IDLE_WAITING, __ATOMIC_RELEASE);
	lkl_cpu_release_locked(cpu);

	for (;;) {
		unsigned int wake, gate;

		PF_TOKEN_STAMP(pf_request);
		wake = lkl_cpu_carrier_wait(cpu, sem);

		/* Inherited ownership keeps the CPU live even after close. */
		if (wake & LKL_IDLE_READY)
			return;
		gate = __sync_fetch_and_add(&cpu_shutdown_gate, 1);
		if (gate >= MAX_THREADS) {
			__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
			continue;
		}
		lkl_ops->mutex_lock(cpu_lock);
		lkl_cpu_mark_slow_locked(nr);
		if (lkl_cpu_stopping() || !cpu_online(nr) || cpu->handoffs ||
		    cpu->target_handoff || !lkl_cpu_claim_locked(cpu, self)) {
			__atomic_fetch_or(&cpu->carrier_wake, LKL_IDLE_WAITING,
					  __ATOMIC_RELEASE);
			lkl_cpu_clear_slow_locked(cpu);
			lkl_ops->mutex_unlock(cpu_lock);
			__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
			continue;
		}
		__atomic_fetch_and(&cpu->carrier_wake, ~LKL_IDLE_WAITING,
				   __ATOMIC_RELEASE);
		lkl_cpu_commit_hold(cpu, self, false);
		pf_token_acquired(nr, cpu->count, PF_TOKEN_IDLE, PF_TOKEN_CARRIER, sem,
				  pf_request, cpu->acct_start);
		lkl_cpu_clear_slow_locked(cpu);
		lkl_ops->mutex_unlock(cpu_lock);
		__sync_fetch_and_sub(&cpu_shutdown_gate, 1);
		lkl_cpu_enter(cpu);
		lkl_sched_carrier_wake();
		return;
	}
}

/* SMP releases from the parked idle host outside the swapper's RCU EQS. */
void arch_cpu_idle(void)
{
	lkl_sched_profile_event(LKL_SCHED_PROFILE_IDLE_ENTRY);
	if (lkl_cpu_stopping())
		lkl_cpu_stop_local();
	local_irq_enable();
}

int lkl_cpu_init(void)
{
	unsigned int nr;

	/* The native TD representation must leave the flag bit available. */
	if (lkl_ops->thread_self() & LKL_OWNER_SLOW)
		return -EINVAL;
	for (nr = 0; nr < NR_CPUS; nr++) {
		lkl_cpus[nr].id = nr;
		init_waitqueue_head(&lkl_cpus[nr].courtesy_wait);
	}
	cpu_lock = lkl_ops->mutex_alloc(LKL_MUTEX_NOUNWIND);
	cpu_sem = lkl_ops->sem_alloc(0);
	cpu_advisory_sem = lkl_ops->sem_alloc(0);
	pf_token_tag_sem(cpu_sem);
	pf_token_tag_sem(cpu_advisory_sem);
	cpu_shutdown_sem = lkl_ops->sem_alloc(0);

	if (!cpu_lock || !cpu_sem || !cpu_advisory_sem || !cpu_shutdown_sem) {
		lkl_cpu_cleanup(false);
		return -ENOMEM;
	}


	return 0;
}
#else

int lkl_cpu_try_run_irq(int irq)
{
	int ret;

	PF_TOKEN_STAMP(pf_request);
	ret = __cpu_try_get_lock(1, false);
	if (ret > 0)
		pf_token_acquired(0, cpu.count, PF_TOKEN_TRY, 0, NULL,
				  pf_request, lkl_cpu_acct_acquired_tsc());
	if (ret == 1 && cpu.count == 1)
		cpu.acct_hint = LKL_CPU_ACCT_HOLD_IRQ + 1;
	if (!ret) {
		set_irq_pending(irq);
		if (!cpu.irqs_pending) {
			cpu.irq_pend_tsc = lkl_cpu_acct_tsc();
			lkl_cpu_mn_irq_pending();
		}
		cpu.irqs_pending = true;
	}
	__cpu_try_get_unlock(ret, 1);

	return ret;
}

void lkl_cpu_shutdown(void)
{
	__sync_fetch_and_add(&cpu.shutdown_gate, MAX_THREADS);
}

/*
 * Core HALT with live processes: Linux is not halted (threads_cleanup() would free sched_sems under blocked threads) but it must STOP before the
 * host threads that carry its tasks are unwound.  A task asleep in schedule() keeps its hrtimer_sleeper / wait entries on its host thread's stack
 * and they stay linked into Linux structures; if that stack is freed while another thread still runs Linux (a kworker arming a timer) the next
 * walk reads freed memory (k7rc1 HALT panic: timerqueue_add on a freed kstack node).
 *
 * This is NOT lkl_cpu_shutdown(): the shutdown gate also drives LKL's real shutdown (arch_cpu_idle frees the cpu objects and exits the idle thread
 * while it still holds the lease; woken sleepers leave), which must not happen under live tasks.  Quiescing sets a separate flag that only makes
 * lease acquisition fail (as after a shutdown: lkl_cpu_get() returns 0, irq entries are refused) and reports whether Linux has stopped.
 *
 * lkl_cpu_quiesce_try(): lock-free, no entry frame needed; 0 when no thread owns the lease, -EBUSY while one does.  Permanent until RESET.
 * lkl_cpu_quiesce_confirm(): needs an entry frame (takes cpu.lock); also waits out an acquirer that passed the flag check just before it was set,
 * so a 0 means no Linux code runs and none can start.
 */
void lkl_cpu_quiesce_arm(void (*notify)(void))
{
	WRITE_ONCE(cpu_quiesce_notify, notify);
}

int lkl_cpu_quiesce_try(void)
{
	if (!READ_ONCE(cpu.lock))
		return 0;	/* lkl_cpu_init() never ran (the host selftest raises DEAD before any BOOT): no Linux ran, and Linux must stay startable for the BOOT that follows */
	WRITE_ONCE(cpu_quiesced, true);
	__sync_synchronize();
	return READ_ONCE(cpu.owner) ? -EBUSY : 0;
}

int lkl_cpu_quiesce_confirm(void)
{
	int ret = lkl_cpu_quiesce_try();

	if (ret || !READ_ONCE(cpu.lock))
		return ret;
	lkl_ops->mutex_lock(cpu.lock);	/* every acquirer that checked the flag before it was set is done with its critical section now */
	ret = READ_ONCE(cpu.owner) ? -EBUSY : 0;
	lkl_ops->mutex_unlock(cpu.lock);
	return ret;
}

void lkl_cpu_wait_shutdown(void)
{
	lkl_ops->sem_down(cpu.shutdown_sem);

	lkl_ops->sem_free(cpu.shutdown_sem);
}

static void lkl_cpu_cleanup(bool shutdown)
{
	while (__sync_fetch_and_add(&cpu.shutdown_gate, 0) > MAX_THREADS)
		;

	if (shutdown)
		lkl_ops->sem_up(cpu.shutdown_sem);
	else if (cpu.shutdown_sem)
		lkl_ops->sem_free(cpu.shutdown_sem);
	if (cpu.sem)
		lkl_ops->sem_free(cpu.sem);
	if (cpu.lock)
		lkl_ops->mutex_free(cpu.lock);
}

/* Boot failed before any Linux continuation could acquire the CPU. */
void lkl_cpu_abort_init(void)
{

	lkl_cpu_cleanup(false);
}

void wakeup_idle_host_task(void);

/* Hand the lease to idle_host_task (syscalls.c). */
void arch_cpu_idle(void)
{
	lkl_sched_profile_event(LKL_SCHED_PROFILE_IDLE_ENTRY);
	if (cpu.shutdown_gate >= MAX_THREADS) {
		lkl_ops->mutex_lock(cpu.lock);
		while (cpu.sleepers--)
			lkl_ops->sem_up(cpu.sem);
		lkl_ops->mutex_unlock(cpu.lock);

		lkl_cpu_cleanup(true);

		lkl_ops->thread_exit();
	}

	/*
	 * Softirqs raised outside interrupt context (RCU_SOFTIRQ from call_rcu/rcu_core, ...) are left pending until the next
	 * irq_exit, which in LKL may be a whole tick away: the idle loop then spins and tick_nohz_idle_stop_tick warns "local
	 * softirq work is pending".  Re-raise one pending bit with irqs still off: raise_softirq_irqoff() wakes ksoftirqd (when
	 * it exists) from process context, which makes the idle loop reschedule and run them.  Running them here would be wrong:
	 * RCU already considers this CPU idle.
	 */
	if (local_softirq_pending())
		raise_softirq_irqoff(__ffs(local_softirq_pending()));

	/* enable irqs now to allow direct irqs to run */
	local_irq_enable();

	/* switch to idle_host_task */
	wakeup_idle_host_task();
}

int lkl_cpu_init(void)
{
	cpu.lock = lkl_ops->mutex_alloc(0);
	cpu.sem = lkl_ops->sem_alloc(0);
	pf_token_tag_sem(cpu.sem);
	cpu.shutdown_sem = lkl_ops->sem_alloc(0);

	if (!cpu.lock || !cpu.sem || !cpu.shutdown_sem) {
		lkl_cpu_cleanup(false);
		return -ENOMEM;
	}

	return 0;
}

#endif
