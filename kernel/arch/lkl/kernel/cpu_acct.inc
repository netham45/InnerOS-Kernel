/*
 * cpu.c: lease accounting: stalls, slices, phases, irqs, holds.
 * Part of cpu.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

#if defined(LKL_PF) && LKL_PF
#include <asm/lkl_pf.h>
enum {
#define PF_KIND(name, value, desc) name = value,
#include <lkl_pf_kinds_sys.h>
#undef PF_KIND
};

static void pf_token_kthread_slice(struct task_struct *task, int cpu,
				   unsigned int key, u64 from, u64 to)
{
	u64 end = lkl_pf_tsc_ns(to), start, group;
	struct work_struct *work = NULL;

	if (!lkl_pf_on(end) || !lkl_pf_target_task(task))
		return;
	start = lkl_pf_tsc_ns(from);
	if (!start || start > end)
		return;
	group = key;
	if (task->flags & PF_WQ_WORKER) {
		group |= 1ULL << 32;
		if (task == current)
			work = current_work();
	}
	/* A callback may already have freed its work item. Use only its ID. */
	lkl_pf_rec(TOKEN_SLICE, task->pid, start, end, cpu, group,
		   (unsigned long)work);
}
#endif

/* waiters 0,1,2,3-4,5-8,9-16,17-32,33+ */
static unsigned int lkl_cpu_acct_wait_bucket(unsigned int waiters)
{
	if (waiters <= 2)
		return waiters;
	return min_t(unsigned int, fls(waiters - 1) + 1,
		     LKL_CPU_ACCT_WAIT_BUCKETS - 1);
}

#ifdef CONFIG_LKL_SMP
/* Only the current token holder writes this token's accounting. */
#define LKL_CPU_ACCT_SITE_SLOTS 128	/* power of two */
#define LKL_CPU_ACCT_SITE_PROBES 8
#define LKL_CPU_ACCT_SLICE_LOG 8192
struct lkl_cpu_acct_slice {
	u64 tsc;
	u32 key;
	char comm[16];
};

struct lkl_cpu_account {
	struct lkl_cpu_acct_snapshot holds;
	struct lkl_cpu_acct_mn mn;
	struct lkl_cpu_acct_runs runs;
	struct lkl_cpu_acct_keystat keystat;
	struct lkl_cpu_acct_holdhist hist;
	struct lkl_cpu_acct_phases phases;
	struct lkl_cpu_acct_idle idle;
	struct lkl_cpu_acct_longholds longholds;
	struct lkl_cpu_acct_slices slices;
	struct lkl_cpu_acct_stalls stalls;
	struct lkl_cpu_acct_irqs irqs;
	struct lkl_cpu_acct_preempt preempt;
	struct lkl_cpu_acct_steps steps;
	struct lkl_cpu_acct_slice *slice_log;	/* guest memory, from setup_arch: lkl_cpu_acct_alloc_logs() */
	struct lkl_cpu_acct_lh_ent folded[64];
	struct lkl_cpu_acct_site sites[LKL_CPU_ACCT_SITE_SLOTS];
	struct lkl_cpu_acct_site site_overflow;
	struct lkl_cpu_acct_site ext_runs_tab[LKL_CPU_ACCT_SITE_SLOTS];
	struct lkl_cpu_acct_site ext_runs_overflow;
	struct lkl_thread_rusage sl_ru0;
	lkl_thread_t hold_thread, sl_thread;
	u64 hold_cpu0, sl_cpu0, sl_run0;
	u64 seg_start, hold_switches, idle_since, hold_end_tsc;
	unsigned int slice_n, slice_dropped;
	/* Waited acquisitions by queue: 0 any-token, 1 targeted. Only the
	 * acquiring token's owner writes; snapshots read without cpu_lock. */
	u64 wait_kind_n[2], wait_kind_tsc[2];
	bool hold_sampled, sl_valid;
	struct {
		u64 dur, ip, a, b;
		unsigned int ph;
	} slice_host;
	struct {
		u64 start, ip, a, b;
		unsigned int ph, depth;
	} hostop;
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	struct lkl_cpu_lease_profile profile;
#endif
} ____cacheline_aligned_in_smp;

static struct lkl_cpu_account cpu_accounts[NR_CPUS];

static __always_inline struct lkl_cpu_account *lkl_cpu_stats(struct lkl_cpu *cpu)
{
	return &cpu_accounts[cpu->id];
}

static bool cpu_prof_k;
static bool cpu_acct_stall_on;
/* Host thread-cputime sampling is off unless enabled for diagnostics. */
static bool cpu_acct_cputime_off = true;
static u64 cpu_acct_stall_threshold_ns;

static unsigned int lkl_cpu_acct_task_key(struct task_struct *task)
{
	u16 key = task->thread.acct_key;

	if (key)
		return key - 1;
	if (is_idle_task(task))
		return LKL_CPU_ACCT_KEY_IDLE;
	if (task->flags & PF_KTHREAD)
		return LKL_CPU_ACCT_KEY_KTHREAD;
	return LKL_CPU_ACCT_KEY_EXTOTHER;
}

static void lkl_cpu_acct_ext_run_add(struct lkl_cpu *cpu, u64 cycles);


static unsigned int lkl_cpu_acct_slice_bucket(u64 ns)
{
	return min_t(unsigned int, fls64(ns / 1000), LKL_CPU_ACCT_SLICE_HIST - 1);
}

static bool lkl_cpu_acct_ru_sample(struct lkl_thread_rusage *ru)
{
	ru->valid = 0;
	return !lkl_ops->thread_rusage(ru) && ru->valid;
}

void lkl_cpu_acct_stall_enable(int on, unsigned long long threshold_ns)
{
	WRITE_ONCE(cpu_acct_stall_threshold_ns, threshold_ns ? threshold_ns : 10000000ULL);
	WRITE_ONCE(cpu_acct_stall_on, on && lkl_ops->thread_rusage != NULL);
}


/* A big slice ended: classify it from the rusage deltas. */
static void lkl_cpu_acct_stall_record(struct lkl_cpu_account *acct,
				     unsigned int key, u64 lost, u64 run_ns,
				     const struct lkl_thread_rusage *ru1)
{
	struct lkl_cpu_acct_stalls *st = &acct->stalls;
	const struct lkl_thread_rusage *ru0 = &acct->sl_ru0;
	u64 d_nv = ru1->nvcsw - ru0->nvcsw, d_niv = ru1->nivcsw - ru0->nivcsw;
	u64 d_min = ru1->minflt - ru0->minflt, d_maj = ru1->majflt - ru0->majflt;
	unsigned int cls, w, worst = 0;

	if (!ru0->valid)
		return;
	cls = d_niv ? 0 : d_nv ? 1 : (d_min + d_maj) ? 2 : 3;
	st->big[key]++;
	st->big_lost_ns[key] += lost;
	(&st->involuntary[0] + cls * LKL_CPU_ACCT_KEYS)[key]++;
	st->class_lost_ns[cls] += lost;
	if (ru0->cpu != ru1->cpu)
		st->migrated[key]++;
	/* keep the LKL_CPU_ACCT_STALL_WORST largest, replace-min */
	for (w = 1; w < LKL_CPU_ACCT_STALL_WORST; w++)
		if (st->worst[w].lost_ns < st->worst[worst].lost_ns)
			worst = w;
	if (lost > st->worst[worst].lost_ns) {
		struct lkl_cpu_acct_stall_worst *e = &st->worst[worst];

		e->lost_ns = lost;
		e->run_ns = run_ns;
		e->key = key;
		e->cpu0 = ru0->cpu;
		e->cpu1 = ru1->cpu;
		e->d_nvcsw = d_nv;
		e->d_nivcsw = d_niv;
		e->d_minflt = d_min;
		e->d_majflt = d_maj;
		e->d_blocks = ru1->blocks - ru0->blocks;
		if (st->worst_n < LKL_CPU_ACCT_STALL_WORST)
			st->worst_n++;
	}
}

void lkl_cpu_acct_slice_resume(void)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	if (!acct->hold_sampled)
		return;
	acct->sl_thread = lkl_ops->thread_self();
	acct->sl_cpu0 = lkl_ops->thread_cputime();
	if (READ_ONCE(cpu_acct_stall_on))
		lkl_cpu_acct_ru_sample(&acct->sl_ru0);
	acct->sl_run0 = lkl_cpu_acct_tsc();
	acct->sl_valid = true;
}

static void lkl_cpu_acct_slice_close(struct lkl_cpu_account *acct,
				    unsigned int key, u64 now, u64 prev_close)
{
	struct lkl_cpu_acct_slices *sl = &acct->slices;
	struct lkl_thread_rusage ru1 = { 0 };
	u64 cpu1;

	if (!acct->hold_sampled)
		return;
	cpu1 = lkl_ops->thread_cputime();
	if (READ_ONCE(cpu_acct_stall_on))
		lkl_cpu_acct_ru_sample(&ru1);
	if (acct->sl_valid &&
	    lkl_ops->thread_equal(acct->sl_thread, lkl_ops->thread_self()) &&
	    acct->sl_run0 >= prev_close && now >= acct->sl_run0) {
		u64 run = now - acct->sl_run0;
		u64 gap = acct->sl_run0 - prev_close;
		u64 run_ns = lkl_tsc_cycles_to_ns(run);
		u64 cpu_ns = cpu1 > acct->sl_cpu0 ?
			cpu1 - acct->sl_cpu0 : 0;
		u64 lost = run_ns > cpu_ns ? run_ns - cpu_ns : 0;

		sl->slices[key]++;
		sl->gap_tsc[key] += gap;
		sl->run_tsc[key] += run;
		sl->cpu_ns[key] += cpu_ns;
		sl->lost_ns[key] += lost;
		if (lost > sl->max_lost_ns[key])
			sl->max_lost_ns[key] = lost;
		sl->gap_hist[lkl_cpu_acct_slice_bucket(
			lkl_tsc_cycles_to_ns(gap))]++;
		sl->lost_hist[lkl_cpu_acct_slice_bucket(lost)]++;
		if (READ_ONCE(cpu_acct_stall_on) && ru1.valid &&
		    lost > READ_ONCE(cpu_acct_stall_threshold_ns))
			lkl_cpu_acct_stall_record(acct, key, lost, run_ns, &ru1);
	} else {
		sl->unmeasured[key]++;
		sl->unmeasured_tsc[key] += now - prev_close;
	}
	/*
	 * Provisionally the next slice starts on this same thread; a cross-thread hand-off overwrites
	 * this in lkl_cpu_acct_slice_resume(), and a mismatch is counted as
	 * unmeasured at the next close.
	 */
	acct->sl_thread = lkl_ops->thread_self();
	acct->sl_cpu0 = cpu1;
	if (READ_ONCE(cpu_acct_stall_on))
		acct->sl_ru0 = ru1;
	acct->sl_run0 = now;
	acct->sl_valid = true;
}


static void lkl_cpu_acct_seg_close_key(struct lkl_cpu *cpu,
				      struct task_struct *task,
				      unsigned int key, u64 now)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);

	if (acct->seg_start && now > acct->seg_start) {
		u64 delta = now - acct->seg_start;

#if defined(LKL_PF) && LKL_PF
		if (task->flags & PF_KTHREAD)
			pf_token_kthread_slice(task, cpu->id, key, acct->seg_start, now);
#endif
		lkl_cpu_acct_slice_close(acct, key, now, acct->seg_start);

		acct->runs.run_tsc[key] += delta;
		acct->runs.segs[key]++;
		if (READ_ONCE(cpu_prof_k) && key < LKL_CPU_ACCT_KEYS && delta > acct->keystat.run_max[key])
			acct->keystat.run_max[key] = delta;
		if (READ_ONCE(cpu_prof_k) && key < LKL_CPU_ACCT_KEYS && delta >= LKL_CPU_ACCT_SLOW_TSC) {
			struct lkl_cpu_acct_slow *sw = &acct->keystat.ring[acct->keystat.ring_n % LKL_CPU_ACCT_SLOW_RING];

			acct->keystat.slow_n[key]++;
			sw->run = delta;
			sw->end_tsc = now;
			sw->host_dur = acct->slice_host.dur;
			sw->host_ip = acct->slice_host.ip;
			sw->host_a = acct->slice_host.a;
			sw->host_b = acct->slice_host.b;
			sw->host_ph = acct->slice_host.ph;
			sw->key = key;
			memcpy(sw->comm, task->comm, sizeof(sw->comm));
			acct->keystat.ring_n++;
		}
		if (READ_ONCE(cpu_prof_k))
			memset(&acct->slice_host, 0, sizeof(acct->slice_host));
		if (key == LKL_CPU_ACCT_KEY_EXTOTHER)
			lkl_cpu_acct_ext_run_add(cpu, delta);
		if (acct->slice_log && acct->slice_n < LKL_CPU_ACCT_SLICE_LOG) {
			struct lkl_cpu_acct_slice *slice =
				&acct->slice_log[acct->slice_n++];

			slice->tsc = delta;
			slice->key = key;
			memcpy(slice->comm, task->comm, sizeof(slice->comm));
		} else {
			acct->slice_dropped++;
		}
	}
	acct->seg_start = now;
}

static void lkl_cpu_acct_seg_close(struct lkl_cpu *cpu,
				   struct task_struct *task, u64 now)
{
	lkl_cpu_acct_seg_close_key(cpu, task, lkl_cpu_acct_task_key(task), now);
}

void lkl_cpu_acct_seg_switch(struct task_struct *prev, u64 now, int override)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);

	if (override >= 0)
		lkl_cpu_acct_seg_close_key(cpu, prev, override, now);
	else
		lkl_cpu_acct_seg_close(cpu, prev, now);
	acct->hold_switches++;
	acct->hist.switches++;
}

void lkl_cpu_acct_stage(struct task_struct *task, unsigned int key, u64 now)
{
	lkl_cpu_acct_seg_close(lkl_cpu_this(), task, now);
	task->thread.acct_key = key + 1;
}

int lkl_cpu_acct_entry_kind(void)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	unsigned int hint = cpu->acct_hint;

	if (hint == LKL_CPU_ACCT_HOLD_SYSCALL + 1)
		return 0;
	if (hint == LKL_CPU_ACCT_HOLD_FAULT + 1)
		return 1;
	return 2;
}

u64 lkl_cpu_acct_off_total(void)
{
	return current->thread.acct_off_total;
}

void lkl_cpu_acct_ph_add_aux(unsigned int ph, u64 wall, u64 off, u64 aux)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	if (ph >= LKL_CPU_ACCT_PH_SLOTS)
		return;
	acct->phases.count[ph]++;
	acct->phases.wall_tsc[ph] += wall;
	acct->phases.off_tsc[ph] += off;
	acct->phases.aux_sum[ph] += aux;
	if (wall > acct->phases.max_tsc[ph]) {
		acct->phases.max_tsc[ph] = wall;
		acct->phases.max_aux[ph] = aux;
	}
}

/* Direct reclaim and similar: file under the class of the running task. */
void lkl_cpu_acct_ph_add_caller(unsigned int ph_base, u64 wall)
{
	unsigned int key = lkl_cpu_acct_task_key(current);
	unsigned int cls = key < LKL_CPU_ACCT_KEY_FAULT ? 0 :
		key == LKL_CPU_ACCT_KEY_FAULT ? 1 :
		key == LKL_CPU_ACCT_KEY_KTHREAD ? 2 : 3;

	lkl_cpu_acct_ph_add_aux(ph_base + cls, wall, 0, key);
}

void lkl_cpu_acct_ph_get(unsigned int ph, u64 *count, u64 *wall)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	*count = ph < LKL_CPU_ACCT_PH_SLOTS ? acct->phases.count[ph] : 0;
	*wall = ph < LKL_CPU_ACCT_PH_SLOTS ? acct->phases.wall_tsc[ph] : 0;
}

void lkl_cpu_acct_ph_add(unsigned int ph, u64 wall, u64 off)
{
	lkl_cpu_acct_ph_add_aux(ph, wall, off, 0);
}

u64 lkl_cpu_acct_pte_total;

void lkl_cpu_acct_switch_window(u64 tsc)
{
	lkl_cpu_acct_ph_add_aux(LKL_CPU_ACCT_PH_RQ_SWITCH_WINDOW, tsc, 0, 0);
}

void lkl_cpu_acct_sirq_add(unsigned int vec, u64 cycles)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	if (vec >= LKL_CPU_ACCT_SIRQS)
		return;
	acct->irqs.sirq_count[vec]++;
	acct->irqs.sirq_tsc[vec] += cycles;
	if (cycles > acct->irqs.sirq_max[vec])
		acct->irqs.sirq_max[vec] = cycles;
}

void lkl_cpu_acct_irq_add(unsigned int irq, u64 cycles)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	if (irq >= LKL_CPU_ACCT_IRQS)
		irq = LKL_CPU_ACCT_IRQS - 1;
	acct->irqs.irq_count[irq]++;
	acct->irqs.irq_tsc[irq] += cycles;
	if (cycles > acct->irqs.irq_max[irq])
		acct->irqs.irq_max[irq] = cycles;
}

static void lkl_cpu_acct_irq_defer(struct lkl_cpu *cpu, unsigned int kind,
				   u64 cycles)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);

	acct->irqs.defer_count++;
	acct->irqs.defer_tsc += cycles;
	if (cycles > acct->irqs.defer_max)
		acct->irqs.defer_max = cycles;

	acct->mn.irq_count[kind]++;
	acct->mn.irq_tsc[kind] += cycles;
	if (cycles > acct->mn.irq_max[kind])
		acct->mn.irq_max[kind] = cycles;
}

/* UP's separate deferred IRQ latch keeps its original release-side timing. */
void lkl_cpu_acct_irq_defer_add(u64 cycles)
{
	struct lkl_cpu *cpu = lkl_cpu_this();

	lkl_cpu_acct_irq_defer(cpu, cpu->irq_pend_owner, cycles);
}

void lkl_cpu_acct_irq_exit_add(u64 cycles)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	acct->irqs.irq_exit_count++;
	acct->irqs.irq_exit_tsc += cycles;
	if (cycles > acct->irqs.irq_exit_max)
		acct->irqs.irq_exit_max = cycles;
}


void lkl_cpu_acct_mn_exec_wait(unsigned int siblings, u64 cycles)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	acct->mn.exec_wait_count++;
	acct->mn.exec_wait_tsc += cycles;
	if (cycles > acct->mn.exec_wait_max)
		acct->mn.exec_wait_max = cycles;
	acct->mn.exec_siblings_total += siblings;
	if (siblings > acct->mn.exec_siblings_max)
		acct->mn.exec_siblings_max = siblings;
}


void lkl_cpu_acct_cputime_enable(int on)
{
	WRITE_ONCE(cpu_acct_cputime_off, !on);
}


/*
 * Per host-call attribution of off-core time (patch 0320).  Only calls made
 * after the hold has run for LKL_CPU_ACCT_OP_SAMPLE_TSC cycles are sampled,
 * and only while the hold is still on its first host thread, so the cost (two
 * thread-CPU-time calls) is paid by the holds that are already slow.
 */
bool lkl_cpu_acct_op_sample_begin(u64 now, u64 *cputime_ns)
{
	struct lkl_cpu *cpu = lkl_cpu_this();
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
	if (!acct->hold_sampled || now - cpu->acct_start <
	    LKL_CPU_ACCT_OP_SAMPLE_TSC ||
	    !lkl_ops->thread_equal(acct->hold_thread, lkl_ops->thread_self()))
		return false;
	*cputime_ns = lkl_ops->thread_cputime();
	return true;
}

void lkl_cpu_acct_op_sample_end(unsigned int ph, u64 wall_cycles, u64 cpu0_ns)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	struct lkl_cpu_acct_preempt *pr = &acct->preempt;
	u64 cpu1 = lkl_ops->thread_cputime();
	u64 cpu_ns = cpu1 > cpu0_ns ? cpu1 - cpu0_ns : 0;
	u64 wall_ns = lkl_tsc_cycles_to_ns(wall_cycles);
	u64 lost = wall_ns > cpu_ns ? wall_ns - cpu_ns : 0;

	if (ph >= LKL_CPU_ACCT_PREEMPT_OPS)
		return;
	pr->op_calls[ph]++;
	pr->op_wall_ns[ph] += wall_ns;
	pr->op_lost_ns[ph] += lost;
	if (lost > pr->op_max_lost_ns[ph])
		pr->op_max_lost_ns[ph] = lost;
}

static void lkl_cpu_acct_hold_begin(struct lkl_cpu *cpu, unsigned int who)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
	acct->hold_sampled = lkl_ops->thread_cputime &&
		!READ_ONCE(cpu_acct_cputime_off);
	if (acct->hold_sampled) {
		acct->hold_thread = lkl_ops->thread_self();
		acct->hold_cpu0 = lkl_ops->thread_cputime();
	}
	cpu->acct_start = lkl_cpu_acct_tsc();
	/* The first slice of the hold runs on the acquiring thread. */
	acct->sl_thread = acct->hold_thread;
	acct->sl_cpu0 = acct->hold_cpu0;
	if (READ_ONCE(cpu_acct_stall_on) && acct->hold_sampled)
		lkl_cpu_acct_ru_sample(&acct->sl_ru0);
	acct->sl_run0 = cpu->acct_start;
	acct->sl_valid = acct->hold_sampled;
	if (acct->idle_since) {
		/* Unowned with waiters since the last release. */
		u64 idle = cpu->acct_start - acct->idle_since;
		unsigned int bucket = min_t(unsigned int, fls64(idle),
					    LKL_CPU_ACCT_IDLE_BUCKETS - 1);

		acct->idle.count[who]++;
		acct->idle.tsc[who] += idle;
		acct->idle.hist[who][bucket]++;
		acct->idle_since = 0;
	}
	acct->seg_start = cpu->acct_start;
	acct->hold_switches = 0;
	acct->slice_n = 0;
	acct->slice_dropped = 0;
	acct->holds.gets++;
	acct->holds.waiters_hist[lkl_cpu_acct_wait_bucket(
		lkl_cpu_waiters())]++;
}

/*
 * Where the EXT_OTHER holds come from.  The outermost lkl_cpu_get() of a hold
 * records its return address and its caller's (frame pointers are always
 * built in; level 1 turns a lkl_ext_user_begin()-style wrapper into its
 * user); when the hold ends classified EXT_OTHER its count and hold cycles
 * are added to the table slot of that (pc, caller) pair.  The table is
 * written only under cpu.lock by the releasing owner and read lock-free by
 * lkl_cpu_acct_ext_other_sites(); open addressing with a short probe, a
 * separate overflow site (pc == caller_pc == ~0) absorbs the rest.  pc == 0
 * holds began by lkl_cpu_try_get() / lkl_cpu_try_run_irq().  Resolve with
 * pc - &lkl_cpu_get (the base returned by lkl_cpu_acct_ext_other_sites())
 * against the symbol of lkl_cpu_get.
 */

static void lkl_cpu_acct_site_add(struct lkl_cpu *cpu, u64 cycles)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
	unsigned long pc = cpu->acct_pc, caller = cpu->acct_caller_pc;
	unsigned int hash = hash_64((u64)pc * 31 + caller, 7);
	struct lkl_cpu_acct_site *site;
	unsigned int i;

	for (i = 0; i < LKL_CPU_ACCT_SITE_PROBES; i++) {
		site = &acct->sites[(hash + i) & (LKL_CPU_ACCT_SITE_SLOTS - 1)];
		if (!site->holds) {
			site->pc = pc;
			site->caller_pc = caller;
			goto add;
		}
		if (site->pc == pc && site->caller_pc == caller)
			goto add;
	}
	site = &acct->site_overflow;
	site->pc = site->caller_pc = ~0UL;
add:
	site->holds++;
	site->held_tsc += cycles;
}

/* EXT_OTHER-keyed slices by the acquirer site of their hold. */

static void lkl_cpu_acct_ext_run_add(struct lkl_cpu *cpu, u64 cycles)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
	unsigned long pc = cpu->acct_pc, caller = cpu->acct_caller_pc;
	unsigned int hash = hash_64((u64)pc * 31 + caller, 7);
	struct lkl_cpu_acct_site *site;
	unsigned int i;

	for (i = 0; i < LKL_CPU_ACCT_SITE_PROBES; i++) {
		site = &acct->ext_runs_tab[(hash + i) &
					      (LKL_CPU_ACCT_SITE_SLOTS - 1)];
		if (!site->holds) {
			site->pc = pc;
			site->caller_pc = caller;
			goto add;
		}
		if (site->pc == pc && site->caller_pc == caller)
			goto add;
	}
	site = &acct->ext_runs_overflow;
	site->pc = site->caller_pc = ~0UL;
add:
	site->holds++;
	site->held_tsc += cycles;
}

static unsigned int lkl_cpu_acct_hold_kind(struct lkl_cpu *cpu)
{
	if (cpu->acct_hint)
		return cpu->acct_hint - 1;
	if (in_interrupt())
		return LKL_CPU_ACCT_HOLD_IRQ;
	if (is_idle_task(current))
		return LKL_CPU_ACCT_HOLD_IDLE;
	if (current->flags & PF_KTHREAD)
		return LKL_CPU_ACCT_HOLD_KTHREAD;
	return LKL_CPU_ACCT_HOLD_EXT_OTHER;
}

static bool lkl_cpu_acct_comm_equal(const char *a, const char *b)
{
	return !memcmp(a, b, 16);
}

/* Fold the slice log of a long hold by (key, comm) and record it. */
static void lkl_cpu_acct_long_record(struct lkl_cpu_account *acct,
				     u64 held, unsigned int kind, u64 now)
{
	struct lkl_cpu_acct_longhold hold = { .tsc = held, .kind = kind,
		.switches = acct->hold_switches,
		.nslices = acct->slice_n, .dropped = acct->slice_dropped,
		.end_tsc = now };
	/* Scratch space is private to the token. */
	struct lkl_cpu_acct_lh_ent *folded = acct->folded;
	unsigned int nfolded = 0, i, j, slot, victim;
	u64 covered = 0;

	for (i = 0; i < acct->slice_n; i++) {
		struct lkl_cpu_acct_slice *slice = &acct->slice_log[i];
		struct lkl_cpu_acct_longagg *agg;
		unsigned int h;
		u64 comm_head;

		covered += slice->tsc;
		for (j = 0; j < nfolded; j++)
			if (folded[j].key == slice->key &&
			    lkl_cpu_acct_comm_equal(folded[j].comm, slice->comm))
				break;
		if (j == nfolded && nfolded < ARRAY_SIZE(acct->folded)) {
			folded[j].tsc = 0;
			folded[j].slices = 0;
			folded[j].key = slice->key;
			memcpy(folded[j].comm, slice->comm, 16);
			nfolded++;
		}
		if (j < nfolded) {
			folded[j].tsc += slice->tsc;
			folded[j].slices++;
		}
		/* Global aggregate, open addressing, per (key, comm). */
		memcpy(&comm_head, slice->comm, sizeof(comm_head));
		h = hash_64(((u64)slice->key << 32) ^ comm_head, 7);
		for (slot = 0; slot < LKL_CPU_ACCT_SITE_PROBES; slot++) {
			agg = &acct->longholds.agg[(h + slot) &
						 (LKL_CPU_ACCT_LONGAGG - 1)];
			if (!agg->tsc || (agg->key == slice->key &&
			    lkl_cpu_acct_comm_equal(agg->comm, slice->comm)))
				break;
			agg = NULL;
		}
		if (agg) {
			if (!agg->tsc) {
				agg->key = slice->key;
				memcpy(agg->comm, slice->comm, 16);
			}
			agg->tsc += slice->tsc;
			agg->slices++;
		}
	}
	/* Largest entries first (selection of the top ENTS). */
	for (i = 0; i < LKL_CPU_ACCT_LONGHOLD_ENTS && nfolded; i++) {
		unsigned int best = 0;

		for (j = 1; j < nfolded; j++)
			if (folded[j].tsc > folded[best].tsc)
				best = j;
		if (i == LKL_CPU_ACCT_LONGHOLD_ENTS - 1 && nfolded > 1) {
			/* The last entry carries everything that is left. */
			u64 rest = 0;
			u32 rest_slices = 0;

			for (j = 0; j < nfolded; j++) {
				rest += folded[j].tsc;
				rest_slices += folded[j].slices;
			}
			hold.ent[i].tsc = rest;
			hold.ent[i].slices = rest_slices;
			hold.ent[i].key = 0xffff;
			memcpy(hold.ent[i].comm, "<other>", 8);
			nfolded = 0;
			break;
		}
		hold.ent[i] = folded[best];
		folded[best] = folded[--nfolded];
	}
	/* Keep the LONGHOLDS longest: replace the shortest if this is longer. */
	victim = 0;
	for (i = 0; i < LKL_CPU_ACCT_LONGHOLDS; i++) {
		if (!acct->longholds.hold[i].tsc) {
			victim = i;
			break;
		}
		if (acct->longholds.hold[i].tsc < acct->longholds.hold[victim].tsc)
			victim = i;
	}
	if (!acct->longholds.hold[victim].tsc ||
	    hold.tsc > acct->longholds.hold[victim].tsc)
		acct->longholds.hold[victim] = hold;
	(void)covered;
}

/* A sampled hold ended: wall (cycles) versus the host thread's CPU time. */
static void lkl_cpu_acct_preempt_hold(struct lkl_cpu_account *acct,
				      u64 held, unsigned int kind)
{
	struct lkl_cpu_acct_preempt *pr = &acct->preempt;
	u64 cpu1, cpu_ns, wall_ns;

	if (!lkl_ops->thread_equal(acct->hold_thread, lkl_ops->thread_self())) {
		pr->multi_thread_holds++;
		return;
	}
	cpu1 = lkl_ops->thread_cputime();
	cpu_ns = cpu1 > acct->hold_cpu0 ? cpu1 - acct->hold_cpu0 : 0;
	wall_ns = lkl_tsc_cycles_to_ns(held);
	pr->sampled_holds++;
	pr->sampled_wall_ns += wall_ns;
	pr->sampled_cpu_ns += cpu_ns;
	if (held >= LKL_CPU_ACCT_LONG_HOLD_TSC && wall_ns) {
		u64 lost = wall_ns > cpu_ns ? wall_ns - cpu_ns : 0;
		unsigned int bucket = min_t(unsigned int,
			fls64(lost / 1000), LKL_CPU_ACCT_PREEMPT_HIST - 1);
		unsigned int w, worst = 0;

		pr->long_holds++;
		pr->long_wall_ns += wall_ns;
		pr->long_cpu_ns += cpu_ns;
		pr->long_preempted_ns += lost;
		pr->hist[bucket]++;
		for (w = 1; w < LKL_CPU_ACCT_PREEMPT_WORST; w++)
			if (pr->worst[w].wall_ns - pr->worst[w].cpu_ns <
			    pr->worst[worst].wall_ns - pr->worst[worst].cpu_ns)
				worst = w;
		if (lost > pr->worst[worst].wall_ns - pr->worst[worst].cpu_ns ||
		    !pr->worst[worst].wall_ns) {
			pr->worst[worst].wall_ns = wall_ns;
			pr->worst[worst].cpu_ns = cpu_ns;
			pr->worst[worst].kind = kind;
			pr->worst[worst].key = lkl_cpu_acct_task_key(current);
			pr->worst[worst].switches = acct->hold_switches;
		}
	}
}

/* The token still names this owner; close it before ownership is cleared. */
static void lkl_cpu_acct_hold_end(struct lkl_cpu *cpu)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
	unsigned int kind = lkl_cpu_acct_hold_kind(cpu);
	u64 now = lkl_cpu_acct_tsc();
	u64 held = now - cpu->acct_start;
	unsigned int bucket = min_t(unsigned int, fls64(held),
				    LKL_CPU_ACCT_HIST_BUCKETS - 1);

	if (held > acct->hist.max_tsc) {
		acct->hist.max_tsc = held;
		acct->hist.max_kind = kind;
		acct->hist.max_key = lkl_cpu_acct_task_key(current);
		acct->hist.max_switches = acct->hold_switches;
	}
	acct->hist.count[kind][bucket]++;
	acct->hist.tsc[kind][bucket] += held;
	acct->hold_end_tsc = now;
	if (acct->hold_sampled) {
		lkl_cpu_acct_preempt_hold(acct, held, kind);
		acct->hold_sampled = false;
	}
	lkl_cpu_acct_seg_close(cpu, current, now);
	acct->longholds.all_count++;
	acct->longholds.all_tsc += held;
	if (held >= LKL_CPU_ACCT_LONG_HOLD_TSC) {
		acct->longholds.long_count++;
		acct->longholds.long_tsc += held;
		lkl_cpu_acct_long_record(acct, held, kind, now);
	}
	current->thread.acct_key = 0;
	acct->holds.holds[kind]++;
	acct->holds.held_tsc[kind] += held;
	if (kind == LKL_CPU_ACCT_HOLD_EXT_OTHER)
		lkl_cpu_acct_site_add(cpu, held);
	cpu->acct_pc = 0;
	cpu->acct_caller_pc = 0;
	cpu->acct_hint = 0;
}

#if defined(PS5_HOTPATH) && PS5_HOTPATH

static unsigned int lkl_cpu_profile_slot(struct lkl_cpu *cpu)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(cpu);
	struct thread_info *ti = current_thread_info();
	const char *comm = ti && ti->task ? ti->task->comm : "host";
	unsigned int i;

	for (i = 0; i < LKL_CPU_LEASE_PROFILE_SLOTS - 1; i++) {
		struct lkl_cpu_lease_comm_stat *slot = &acct->profile.slots[i];

		if (!slot->comm[0]) {
			strscpy(slot->comm, comm, sizeof(slot->comm));
			return i;
		}
		if (!strncmp(slot->comm, comm, sizeof(slot->comm)))
			return i;
	}
	strscpy(acct->profile.slots[i].comm, "<other>",
		sizeof(acct->profile.slots[i].comm));
	return i;
}

int lkl_cpu_lease_profile_snapshot(struct lkl_cpu_lease_profile *profile)
{
	if (!profile)
		return -EINVAL;
	{
		unsigned int nr, i;
		const unsigned int last = LKL_CPU_LEASE_PROFILE_SLOTS - 1;

		memset(profile, 0, sizeof(*profile));
		for (nr = 0; nr < lkl_ncpus(); nr++)
			for (i = 0; i <= last; i++) {
				const struct lkl_cpu_lease_comm_stat *src =
					&cpu_accounts[nr].profile.slots[i];
				struct lkl_cpu_lease_comm_stat *dst;
				char comm[sizeof(src->comm)];
				unsigned int j = last;

				memcpy(comm, src->comm, sizeof(comm));
				if (!comm[0])
					continue;
				if (i != last)
					for (j = 0; j < last; j++)
						if (!profile->slots[j].comm[0] ||
						    !strncmp(profile->slots[j].comm, comm, sizeof(comm)))
							break;
				dst = &profile->slots[j];
				if (!dst->comm[0]) {
					if (j == last)
						strscpy(dst->comm, "<other>", sizeof(dst->comm));
					else
						memcpy(dst->comm, comm, sizeof(dst->comm));
				}
				dst->acquisitions += READ_ONCE(src->acquisitions);
				dst->wait_ns += READ_ONCE(src->wait_ns);
				dst->hold_ns += READ_ONCE(src->hold_ns);
			}
	}
	return 0;
}

#else
int lkl_cpu_lease_profile_snapshot(struct lkl_cpu_lease_profile *profile)
{
	return -EOPNOTSUPP;
}
#endif
#else

/*
 * True occupancy of the lease by the task that ran, see cpu_acct.h.  seg_start
 * is the start of the current slice (set at hold begin and at every task
 * switch), written under the lease like everything below.
 */
#define LKL_CPU_ACCT_SITE_SLOTS 128	/* power of two */
#define LKL_CPU_ACCT_SITE_PROBES 8
static struct lkl_cpu_acct_runs cpu_acct_runs = { .version = 1 };
static struct lkl_cpu_acct_keystat cpu_acct_keystat = { .version = 1 };
static bool cpu_prof_k;	/* profiling group KERNEL (lkl_cpu_prof_configure): the per-key maxima, the slow-slice ring and the bracketed host-op duration; off = one load per slice close */
/* The longest bracketed host op of the slice in progress (written by lkl_cpu_hostop_end under the lease, consumed and reset at the slice close). */
static struct {
	u64 dur, ip, a, b;
	unsigned int ph;
} cpu_acct_slice_host;
static struct lkl_cpu_acct_holdhist cpu_acct_hist = { .version = 1 };
static struct lkl_cpu_acct_phases cpu_acct_phases = { .version = 1 };
static u64 cpu_acct_seg_start;
static u64 cpu_acct_hold_switches;
/*
 * Idle-with-waiters accounting: at a release that leaves a sleeper or a
 * reservation, idle_since = release TSC; the next acquisition adds the
 * interval to idle[who], who = 0 a woken (reserved) sleeper, 1 anyone else.
 */
static struct lkl_cpu_acct_idle cpu_acct_idle = { .version = 1 };
static u64 cpu_acct_idle_since, cpu_acct_hold_end_tsc;

static unsigned int lkl_cpu_acct_task_key(struct task_struct *task)
{
	u16 key = task->thread.acct_key;

	if (key)
		return key - 1;
	if (is_idle_task(task))
		return LKL_CPU_ACCT_KEY_IDLE;
	if (task->flags & PF_KTHREAD)
		return LKL_CPU_ACCT_KEY_KTHREAD;
	return LKL_CPU_ACCT_KEY_EXTOTHER;
}

static void lkl_cpu_acct_ext_run_add(u64 cycles);

/*
 * Slice log of the hold in progress (patch 0312): every closed slice is
 * appended (key, cycles, comm of the running task) so that a hold that turns
 * out to be long can be broken down when it ends.  Capped; the overflow is
 * counted.  Written under the lease, reset at hold begin.
 */
#define LKL_CPU_ACCT_SLICE_LOG 8192
struct lkl_cpu_acct_slice {
	u64 tsc;
	u32 key;
	char comm[16];
};
static struct lkl_cpu_acct_slice cpu_acct_slice_log[LKL_CPU_ACCT_SLICE_LOG];
static unsigned int cpu_acct_slice_n, cpu_acct_slice_dropped;
static struct lkl_cpu_acct_longholds cpu_acct_long = { .version = 1 };

/*
 * Per-slice CPU time (patch 0325): the host thread that is running the
 * current slice, its CPU time and the TSC when it resumed.  Written under the
 * lease.  See struct lkl_cpu_acct_slices.
 */
static bool cpu_acct_hold_sampled;	/* defined with the preempt accounting */
static bool cpu_acct_cputime_off;
static int lkl_cpu_acct_copy(const void *src_, void *dst_, size_t size);
static struct lkl_cpu_acct_slices cpu_acct_slices = { .version = 1 };
static lkl_thread_t cpu_acct_sl_thread;
static u64 cpu_acct_sl_cpu0, cpu_acct_sl_run0;
static bool cpu_acct_sl_valid;

static unsigned int lkl_cpu_acct_slice_bucket(u64 ns)
{
	return min_t(unsigned int, fls64(ns / 1000), LKL_CPU_ACCT_SLICE_HIST - 1);
}

/* A host thread resumed after a hand-off and now runs the lease. */
/*
 * Stall classifier state (patch 0341): rusage at the start of the slice in
 * progress; sampled only while cpu_acct_stall_on.
 */
static struct lkl_cpu_acct_stalls cpu_acct_stalls = { .version = 1 };
static bool cpu_acct_stall_on;
static struct lkl_thread_rusage cpu_acct_sl_ru0;

static bool lkl_cpu_acct_ru_sample(struct lkl_thread_rusage *ru)
{
	ru->valid = 0;
	return !lkl_ops->thread_rusage(ru) && ru->valid;
}

void lkl_cpu_acct_stall_enable(int on, unsigned long long threshold_ns)
{
	cpu_acct_stalls.threshold_ns = threshold_ns ? threshold_ns : 10000000ULL;
	cpu_acct_stall_on = on && lkl_ops->thread_rusage != NULL;
}

int lkl_cpu_acct_stalls_snapshot(struct lkl_cpu_acct_stalls *out)
{
	if (!out)
		return -EINVAL;
	cpu_acct_stalls.enabled = cpu_acct_stall_on && lkl_ops->thread_cputime &&
		!cpu_acct_cputime_off;
	return lkl_cpu_acct_copy(&cpu_acct_stalls, out, sizeof(*out));
}

/* A big slice ended: classify it from the rusage deltas. */
static void lkl_cpu_acct_stall_record(unsigned int key, u64 lost, u64 run_ns,
				      const struct lkl_thread_rusage *ru1)
{
	struct lkl_cpu_acct_stalls *st = &cpu_acct_stalls;
	const struct lkl_thread_rusage *ru0 = &cpu_acct_sl_ru0;
	u64 d_nv = ru1->nvcsw - ru0->nvcsw, d_niv = ru1->nivcsw - ru0->nivcsw;
	u64 d_min = ru1->minflt - ru0->minflt, d_maj = ru1->majflt - ru0->majflt;
	unsigned int cls, w, worst = 0;

	if (!ru0->valid)
		return;
	cls = d_niv ? 0 : d_nv ? 1 : (d_min + d_maj) ? 2 : 3;
	st->big[key]++;
	st->big_lost_ns[key] += lost;
	(&st->involuntary[0] + cls * LKL_CPU_ACCT_KEYS)[key]++;
	st->class_lost_ns[cls] += lost;
	if (ru0->cpu != ru1->cpu)
		st->migrated[key]++;
	/* keep the LKL_CPU_ACCT_STALL_WORST largest, replace-min */
	for (w = 1; w < LKL_CPU_ACCT_STALL_WORST; w++)
		if (st->worst[w].lost_ns < st->worst[worst].lost_ns)
			worst = w;
	if (lost > st->worst[worst].lost_ns) {
		struct lkl_cpu_acct_stall_worst *e = &st->worst[worst];

		e->lost_ns = lost;
		e->run_ns = run_ns;
		e->key = key;
		e->cpu0 = ru0->cpu;
		e->cpu1 = ru1->cpu;
		e->d_nvcsw = d_nv;
		e->d_nivcsw = d_niv;
		e->d_minflt = d_min;
		e->d_majflt = d_maj;
		e->d_blocks = ru1->blocks - ru0->blocks;
		if (st->worst_n < LKL_CPU_ACCT_STALL_WORST)
			st->worst_n++;
	}
}

void lkl_cpu_acct_slice_resume(void)
{
	if (!cpu_acct_hold_sampled)
		return;
	cpu_acct_sl_thread = lkl_ops->thread_self();
	cpu_acct_sl_cpu0 = lkl_ops->thread_cputime();
	if (cpu_acct_stall_on)
		lkl_cpu_acct_ru_sample(&cpu_acct_sl_ru0);
	cpu_acct_sl_run0 = lkl_cpu_acct_tsc();
	cpu_acct_sl_valid = true;
}

static void lkl_cpu_acct_slice_close(unsigned int key, u64 now,
				     u64 prev_close)
{
	struct lkl_cpu_acct_slices *sl = &cpu_acct_slices;
	struct lkl_thread_rusage ru1 = { 0 };
	u64 cpu1;

	if (!cpu_acct_hold_sampled)
		return;
	cpu1 = lkl_ops->thread_cputime();
	if (cpu_acct_stall_on)
		lkl_cpu_acct_ru_sample(&ru1);
	if (cpu_acct_sl_valid &&
	    lkl_ops->thread_equal(cpu_acct_sl_thread, lkl_ops->thread_self()) &&
	    cpu_acct_sl_run0 >= prev_close && now >= cpu_acct_sl_run0) {
		u64 run = now - cpu_acct_sl_run0;
		u64 gap = cpu_acct_sl_run0 - prev_close;
		u64 run_ns = lkl_tsc_cycles_to_ns(run);
		u64 cpu_ns = cpu1 > cpu_acct_sl_cpu0 ?
			cpu1 - cpu_acct_sl_cpu0 : 0;
		u64 lost = run_ns > cpu_ns ? run_ns - cpu_ns : 0;

		sl->slices[key]++;
		sl->gap_tsc[key] += gap;
		sl->run_tsc[key] += run;
		sl->cpu_ns[key] += cpu_ns;
		sl->lost_ns[key] += lost;
		if (lost > sl->max_lost_ns[key])
			sl->max_lost_ns[key] = lost;
		sl->gap_hist[lkl_cpu_acct_slice_bucket(
			lkl_tsc_cycles_to_ns(gap))]++;
		sl->lost_hist[lkl_cpu_acct_slice_bucket(lost)]++;
		if (cpu_acct_stall_on && ru1.valid &&
		    lost > cpu_acct_stalls.threshold_ns)
			lkl_cpu_acct_stall_record(key, lost, run_ns, &ru1);
	} else {
		sl->unmeasured[key]++;
		sl->unmeasured_tsc[key] += now - prev_close;
	}
	/*
	 * Provisionally the next slice starts on this same thread; a cross-thread hand-off overwrites
	 * this in lkl_cpu_acct_slice_resume(), and a mismatch is counted as
	 * unmeasured at the next close.
	 */
	cpu_acct_sl_thread = lkl_ops->thread_self();
	cpu_acct_sl_cpu0 = cpu1;
	if (cpu_acct_stall_on)
		cpu_acct_sl_ru0 = ru1;
	cpu_acct_sl_run0 = now;
	cpu_acct_sl_valid = true;
}

int lkl_cpu_acct_slices_snapshot(struct lkl_cpu_acct_slices *out)
{
	if (!out)
		return -EINVAL;
	cpu_acct_slices.enabled = lkl_ops->thread_cputime &&
		!cpu_acct_cputime_off;
	return lkl_cpu_acct_copy(&cpu_acct_slices, out, sizeof(*out));
}

static void lkl_cpu_acct_seg_close_key(struct task_struct *task,
				       unsigned int key, u64 now)
{
	if (cpu_acct_seg_start && now > cpu_acct_seg_start) {
		u64 delta = now - cpu_acct_seg_start;

#if defined(LKL_PF) && LKL_PF
		if (task->flags & PF_KTHREAD)
			pf_token_kthread_slice(task, 0, key, cpu_acct_seg_start, now);
#endif
		lkl_cpu_acct_slice_close(key, now, cpu_acct_seg_start);

		cpu_acct_runs.run_tsc[key] += delta;
		cpu_acct_runs.segs[key]++;
		if (READ_ONCE(cpu_prof_k) && key < LKL_CPU_ACCT_KEYS && delta > cpu_acct_keystat.run_max[key])
			cpu_acct_keystat.run_max[key] = delta;
		if (READ_ONCE(cpu_prof_k) && key < LKL_CPU_ACCT_KEYS && delta >= LKL_CPU_ACCT_SLOW_TSC) {
			struct lkl_cpu_acct_slow *sw = &cpu_acct_keystat.ring[cpu_acct_keystat.ring_n % LKL_CPU_ACCT_SLOW_RING];

			cpu_acct_keystat.slow_n[key]++;
			sw->run = delta;
			sw->end_tsc = now;
			sw->host_dur = cpu_acct_slice_host.dur;
			sw->host_ip = cpu_acct_slice_host.ip;
			sw->host_a = cpu_acct_slice_host.a;
			sw->host_b = cpu_acct_slice_host.b;
			sw->host_ph = cpu_acct_slice_host.ph;
			sw->key = key;
			memcpy(sw->comm, task->comm, sizeof(sw->comm));
			cpu_acct_keystat.ring_n++;
		}
		if (READ_ONCE(cpu_prof_k))
			memset(&cpu_acct_slice_host, 0, sizeof(cpu_acct_slice_host));
		if (key == LKL_CPU_ACCT_KEY_EXTOTHER)
			lkl_cpu_acct_ext_run_add(delta);
		if (cpu_acct_slice_n < LKL_CPU_ACCT_SLICE_LOG) {
			struct lkl_cpu_acct_slice *slice =
				&cpu_acct_slice_log[cpu_acct_slice_n++];

			slice->tsc = delta;
			slice->key = key;
			memcpy(slice->comm, task->comm, sizeof(slice->comm));
		} else {
			cpu_acct_slice_dropped++;
		}
	}
	cpu_acct_seg_start = now;
}

static void lkl_cpu_acct_seg_close(struct task_struct *task, u64 now)
{
	lkl_cpu_acct_seg_close_key(task, lkl_cpu_acct_task_key(task), now);
}

void lkl_cpu_acct_seg_switch(struct task_struct *prev, u64 now, int override)
{
	if (override >= 0)
		lkl_cpu_acct_seg_close_key(prev, override, now);
	else
		lkl_cpu_acct_seg_close(prev, now);
	cpu_acct_hold_switches++;
	cpu_acct_hist.switches++;
}

void lkl_cpu_acct_stage(struct task_struct *task, unsigned int key, u64 now)
{
	lkl_cpu_acct_seg_close(task, now);
	task->thread.acct_key = key + 1;
}

int lkl_cpu_acct_entry_kind(void)
{
	unsigned int hint = cpu.acct_hint;

	if (hint == LKL_CPU_ACCT_HOLD_SYSCALL + 1)
		return 0;
	if (hint == LKL_CPU_ACCT_HOLD_FAULT + 1)
		return 1;
	return 2;
}

u64 lkl_cpu_acct_off_total(void)
{
	return current->thread.acct_off_total;
}

void lkl_cpu_acct_ph_add_aux(unsigned int ph, u64 wall, u64 off, u64 aux)
{
	if (ph >= LKL_CPU_ACCT_PH_SLOTS)
		return;
	cpu_acct_phases.count[ph]++;
	cpu_acct_phases.wall_tsc[ph] += wall;
	cpu_acct_phases.off_tsc[ph] += off;
	cpu_acct_phases.aux_sum[ph] += aux;
	if (wall > cpu_acct_phases.max_tsc[ph]) {
		cpu_acct_phases.max_tsc[ph] = wall;
		cpu_acct_phases.max_aux[ph] = aux;
	}
}

/* Direct reclaim and similar: file under the class of the running task. */
void lkl_cpu_acct_ph_add_caller(unsigned int ph_base, u64 wall)
{
	unsigned int key = lkl_cpu_acct_task_key(current);
	unsigned int cls = key < LKL_CPU_ACCT_KEY_FAULT ? 0 :
		key == LKL_CPU_ACCT_KEY_FAULT ? 1 :
		key == LKL_CPU_ACCT_KEY_KTHREAD ? 2 : 3;

	lkl_cpu_acct_ph_add_aux(ph_base + cls, wall, 0, key);
}

void lkl_cpu_acct_ph_get(unsigned int ph, u64 *count, u64 *wall)
{
	*count = ph < LKL_CPU_ACCT_PH_SLOTS ? cpu_acct_phases.count[ph] : 0;
	*wall = ph < LKL_CPU_ACCT_PH_SLOTS ? cpu_acct_phases.wall_tsc[ph] : 0;
}

void lkl_cpu_acct_ph_add(unsigned int ph, u64 wall, u64 off)
{
	lkl_cpu_acct_ph_add_aux(ph, wall, off, 0);
}

static struct lkl_cpu_acct_irqs cpu_acct_irqs = { .version = 1 };
u64 lkl_cpu_acct_pte_total;

void lkl_cpu_acct_sirq_add(unsigned int vec, u64 cycles)
{
	if (vec >= LKL_CPU_ACCT_SIRQS)
		return;
	cpu_acct_irqs.sirq_count[vec]++;
	cpu_acct_irqs.sirq_tsc[vec] += cycles;
	if (cycles > cpu_acct_irqs.sirq_max[vec])
		cpu_acct_irqs.sirq_max[vec] = cycles;
}

void lkl_cpu_acct_irq_add(unsigned int irq, u64 cycles)
{
	if (irq >= LKL_CPU_ACCT_IRQS)
		irq = LKL_CPU_ACCT_IRQS - 1;
	cpu_acct_irqs.irq_count[irq]++;
	cpu_acct_irqs.irq_tsc[irq] += cycles;
	if (cycles > cpu_acct_irqs.irq_max[irq])
		cpu_acct_irqs.irq_max[irq] = cycles;
}

/* Deferred IRQs: posted while the lease was busy/reserved, delivered at the
 * next put: how long they waited. */
void lkl_cpu_acct_irq_defer_add(u64 cycles)
{
	cpu_acct_irqs.defer_count++;
	cpu_acct_irqs.defer_tsc += cycles;
	if (cycles > cpu_acct_irqs.defer_max)
		cpu_acct_irqs.defer_max = cycles;
	unsigned int kind = cpu.irq_pend_owner;

	cpu_acct_mn.irq_count[kind]++;
	cpu_acct_mn.irq_tsc[kind] += cycles;
	if (cycles > cpu_acct_mn.irq_max[kind])
		cpu_acct_mn.irq_max[kind] = cycles;
}

void lkl_cpu_acct_irq_exit_add(u64 cycles)
{
	cpu_acct_irqs.irq_exit_count++;
	cpu_acct_irqs.irq_exit_tsc += cycles;
	if (cycles > cpu_acct_irqs.irq_exit_max)
		cpu_acct_irqs.irq_exit_max = cycles;
}

int lkl_cpu_acct_irqs_snapshot(struct lkl_cpu_acct_irqs *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_acct_irqs, out, sizeof(*out));
}

int lkl_cpu_acct_mn_snapshot(struct lkl_cpu_acct_mn *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_acct_mn, out, sizeof(*out));
}

void lkl_cpu_acct_mn_exec_wait(unsigned int siblings, u64 cycles)
{
	cpu_acct_mn.exec_wait_count++;
	cpu_acct_mn.exec_wait_tsc += cycles;
	if (cycles > cpu_acct_mn.exec_wait_max)
		cpu_acct_mn.exec_wait_max = cycles;
	cpu_acct_mn.exec_siblings_total += siblings;
	if (siblings > cpu_acct_mn.exec_siblings_max)
		cpu_acct_mn.exec_siblings_max = siblings;
}

/* cpu.lock held, cpu.owner still none: the outermost acquire. */
/*
 * Host-thread CPU time sampling of holds (patch 0317), see cpu_acct.h.
 * Defaults on whenever the host provides thread_cputime; the two samples per
 * hold cost two clock_gettime(CLOCK_THREAD_CPUTIME_ID) system calls under the
 * lease, so the host can switch it off with lkl_cpu_acct_cputime_enable(0).
 */
static struct lkl_cpu_acct_preempt cpu_acct_preempt = { .version = 1 };
/*
 * Thread-CPU-time sampling costs a system call (~2.3 us on the PS5) per sample:
 * two per lease hold (0317) plus two per lease slice (0325).  F192 showed it
 * inflating every fixed syscall stage, so it is OFF unless the host enables it
 * with lkl_cpu_acct_cputime_enable(1) (diagnostic runs only).
 */
static bool cpu_acct_cputime_off = true;
static u64 cpu_acct_hold_cpu0;
static lkl_thread_t cpu_acct_hold_thread;
static bool cpu_acct_hold_sampled;

void lkl_cpu_acct_cputime_enable(int on)
{
	cpu_acct_cputime_off = !on;
}

int lkl_cpu_acct_preempt_snapshot(struct lkl_cpu_acct_preempt *out)
{
	if (!out)
		return -EINVAL;
	cpu_acct_preempt.enabled = lkl_ops->thread_cputime &&
		!cpu_acct_cputime_off;
	return lkl_cpu_acct_copy(&cpu_acct_preempt, out, sizeof(*out));
}

/*
 * Per host-call attribution of off-core time (patch 0320).  Only calls made
 * after the hold has run for LKL_CPU_ACCT_OP_SAMPLE_TSC cycles are sampled,
 * and only while the hold is still on its first host thread, so the cost (two
 * thread-CPU-time calls) is paid by the holds that are already slow.
 */
bool lkl_cpu_acct_op_sample_begin(u64 now, u64 *cputime_ns)
{
	if (!cpu_acct_hold_sampled || now - cpu.acct_start <
	    LKL_CPU_ACCT_OP_SAMPLE_TSC ||
	    !lkl_ops->thread_equal(cpu_acct_hold_thread, lkl_ops->thread_self()))
		return false;
	*cputime_ns = lkl_ops->thread_cputime();
	return true;
}

void lkl_cpu_acct_op_sample_end(unsigned int ph, u64 wall_cycles, u64 cpu0_ns)
{
	struct lkl_cpu_acct_preempt *pr = &cpu_acct_preempt;
	u64 cpu1 = lkl_ops->thread_cputime();
	u64 cpu_ns = cpu1 > cpu0_ns ? cpu1 - cpu0_ns : 0;
	u64 wall_ns = lkl_tsc_cycles_to_ns(wall_cycles);
	u64 lost = wall_ns > cpu_ns ? wall_ns - cpu_ns : 0;

	if (ph >= LKL_CPU_ACCT_PREEMPT_OPS)
		return;
	pr->op_calls[ph]++;
	pr->op_wall_ns[ph] += wall_ns;
	pr->op_lost_ns[ph] += lost;
	if (lost > pr->op_max_lost_ns[ph])
		pr->op_max_lost_ns[ph] = lost;
}

static void lkl_cpu_acct_hold_begin(unsigned int who)
{
	cpu_acct_hold_sampled = lkl_ops->thread_cputime &&
		!cpu_acct_cputime_off;
	if (cpu_acct_hold_sampled) {
		cpu_acct_hold_thread = lkl_ops->thread_self();
		cpu_acct_hold_cpu0 = lkl_ops->thread_cputime();
	}
	cpu.acct_start = lkl_cpu_acct_tsc();
	/* The first slice of the hold runs on the acquiring thread. */
	cpu_acct_sl_thread = cpu_acct_hold_thread;
	cpu_acct_sl_cpu0 = cpu_acct_hold_cpu0;
	if (cpu_acct_stall_on && cpu_acct_hold_sampled)
		lkl_cpu_acct_ru_sample(&cpu_acct_sl_ru0);
	cpu_acct_sl_run0 = cpu.acct_start;
	cpu_acct_sl_valid = cpu_acct_hold_sampled;
	if (cpu_acct_idle_since) {
		/* Unowned with waiters since the last release. */
		u64 idle = cpu.acct_start - cpu_acct_idle_since;
		unsigned int bucket = min_t(unsigned int, fls64(idle),
					    LKL_CPU_ACCT_IDLE_BUCKETS - 1);

		cpu_acct_idle.count[who]++;
		cpu_acct_idle.tsc[who] += idle;
		cpu_acct_idle.hist[who][bucket]++;
		cpu_acct_idle_since = 0;
	}
	cpu_acct_seg_start = cpu.acct_start;
	cpu_acct_hold_switches = 0;
	cpu_acct_slice_n = 0;
	cpu_acct_slice_dropped = 0;
	cpu_acct.gets++;
	cpu_acct.waiters_hist[lkl_cpu_acct_wait_bucket(
		cpu.sleepers + cpu.handoffs)]++;
}

/*
 * Where the EXT_OTHER holds come from.  The outermost lkl_cpu_get() of a hold
 * records its return address and its caller's (frame pointers are always
 * built in; level 1 turns a lkl_ext_user_begin()-style wrapper into its
 * user); when the hold ends classified EXT_OTHER its count and hold cycles
 * are added to the table slot of that (pc, caller) pair.  The table is
 * written only under cpu.lock by the releasing owner and read lock-free by
 * lkl_cpu_acct_ext_other_sites(); open addressing with a short probe, a
 * separate overflow site (pc == caller_pc == ~0) absorbs the rest.  pc == 0
 * holds began by lkl_cpu_try_get() / lkl_cpu_try_run_irq().  Resolve with
 * pc - &lkl_cpu_get (the base returned by lkl_cpu_acct_ext_other_sites())
 * against the symbol of lkl_cpu_get.
 */
static struct lkl_cpu_acct_site cpu_acct_sites[LKL_CPU_ACCT_SITE_SLOTS];
static struct lkl_cpu_acct_site cpu_acct_site_overflow;

static void lkl_cpu_acct_site_add(u64 cycles)
{
	unsigned long pc = cpu.acct_pc, caller = cpu.acct_caller_pc;
	unsigned int hash = hash_64((u64)pc * 31 + caller, 7);
	struct lkl_cpu_acct_site *site;
	unsigned int i;

	for (i = 0; i < LKL_CPU_ACCT_SITE_PROBES; i++) {
		site = &cpu_acct_sites[(hash + i) & (LKL_CPU_ACCT_SITE_SLOTS - 1)];
		if (!site->holds) {
			site->pc = pc;
			site->caller_pc = caller;
			goto add;
		}
		if (site->pc == pc && site->caller_pc == caller)
			goto add;
	}
	site = &cpu_acct_site_overflow;
	site->pc = site->caller_pc = ~0UL;
add:
	site->holds++;
	site->held_tsc += cycles;
}

/* EXT_OTHER-keyed slices by the acquirer site of their hold. */
static struct lkl_cpu_acct_site cpu_acct_ext_runs_tab[LKL_CPU_ACCT_SITE_SLOTS];
static struct lkl_cpu_acct_site cpu_acct_ext_runs_overflow;

static void lkl_cpu_acct_ext_run_add(u64 cycles)
{
	unsigned long pc = cpu.acct_pc, caller = cpu.acct_caller_pc;
	unsigned int hash = hash_64((u64)pc * 31 + caller, 7);
	struct lkl_cpu_acct_site *site;
	unsigned int i;

	for (i = 0; i < LKL_CPU_ACCT_SITE_PROBES; i++) {
		site = &cpu_acct_ext_runs_tab[(hash + i) &
					      (LKL_CPU_ACCT_SITE_SLOTS - 1)];
		if (!site->holds) {
			site->pc = pc;
			site->caller_pc = caller;
			goto add;
		}
		if (site->pc == pc && site->caller_pc == caller)
			goto add;
	}
	site = &cpu_acct_ext_runs_overflow;
	site->pc = site->caller_pc = ~0UL;
add:
	site->holds++;
	site->held_tsc += cycles;
}

static unsigned int lkl_cpu_acct_hold_kind(void)
{
	if (cpu.acct_hint)
		return cpu.acct_hint - 1;
	if (in_interrupt())
		return LKL_CPU_ACCT_HOLD_IRQ;
	if (is_idle_task(current))
		return LKL_CPU_ACCT_HOLD_IDLE;
	if (current->flags & PF_KTHREAD)
		return LKL_CPU_ACCT_HOLD_KTHREAD;
	return LKL_CPU_ACCT_HOLD_EXT_OTHER;
}

static bool lkl_cpu_acct_comm_equal(const char *a, const char *b)
{
	return !memcmp(a, b, 16);
}

/* Fold the slice log of a long hold by (key, comm) and record it. */
static void lkl_cpu_acct_long_record(u64 held, unsigned int kind, u64 now)
{
	struct lkl_cpu_acct_longhold hold = { .tsc = held, .kind = kind,
		.switches = cpu_acct_hold_switches,
		.nslices = cpu_acct_slice_n, .dropped = cpu_acct_slice_dropped,
		.end_tsc = now };
	/* Static: too big for the stack; only used under the lease. */
	static struct lkl_cpu_acct_lh_ent folded[64];
	unsigned int nfolded = 0, i, j, slot, victim;
	u64 covered = 0;

	for (i = 0; i < cpu_acct_slice_n; i++) {
		struct lkl_cpu_acct_slice *slice = &cpu_acct_slice_log[i];
		struct lkl_cpu_acct_longagg *agg;
		unsigned int h;
		u64 comm_head;

		covered += slice->tsc;
		for (j = 0; j < nfolded; j++)
			if (folded[j].key == slice->key &&
			    lkl_cpu_acct_comm_equal(folded[j].comm, slice->comm))
				break;
		if (j == nfolded && nfolded < ARRAY_SIZE(folded)) {
			folded[j].tsc = 0;
			folded[j].slices = 0;
			folded[j].key = slice->key;
			memcpy(folded[j].comm, slice->comm, 16);
			nfolded++;
		}
		if (j < nfolded) {
			folded[j].tsc += slice->tsc;
			folded[j].slices++;
		}
		/* Global aggregate, open addressing, per (key, comm). */
		memcpy(&comm_head, slice->comm, sizeof(comm_head));
		h = hash_64(((u64)slice->key << 32) ^ comm_head, 7);
		for (slot = 0; slot < LKL_CPU_ACCT_SITE_PROBES; slot++) {
			agg = &cpu_acct_long.agg[(h + slot) &
						 (LKL_CPU_ACCT_LONGAGG - 1)];
			if (!agg->tsc || (agg->key == slice->key &&
			    lkl_cpu_acct_comm_equal(agg->comm, slice->comm)))
				break;
			agg = NULL;
		}
		if (agg) {
			if (!agg->tsc) {
				agg->key = slice->key;
				memcpy(agg->comm, slice->comm, 16);
			}
			agg->tsc += slice->tsc;
			agg->slices++;
		}
	}
	/* Largest entries first (selection of the top ENTS). */
	for (i = 0; i < LKL_CPU_ACCT_LONGHOLD_ENTS && nfolded; i++) {
		unsigned int best = 0;

		for (j = 1; j < nfolded; j++)
			if (folded[j].tsc > folded[best].tsc)
				best = j;
		if (i == LKL_CPU_ACCT_LONGHOLD_ENTS - 1 && nfolded > 1) {
			/* The last entry carries everything that is left. */
			u64 rest = 0;
			u32 rest_slices = 0;

			for (j = 0; j < nfolded; j++) {
				rest += folded[j].tsc;
				rest_slices += folded[j].slices;
			}
			hold.ent[i].tsc = rest;
			hold.ent[i].slices = rest_slices;
			hold.ent[i].key = 0xffff;
			memcpy(hold.ent[i].comm, "<other>", 8);
			nfolded = 0;
			break;
		}
		hold.ent[i] = folded[best];
		folded[best] = folded[--nfolded];
	}
	/* Keep the LONGHOLDS longest: replace the shortest if this is longer. */
	victim = 0;
	for (i = 0; i < LKL_CPU_ACCT_LONGHOLDS; i++) {
		if (!cpu_acct_long.hold[i].tsc) {
			victim = i;
			break;
		}
		if (cpu_acct_long.hold[i].tsc < cpu_acct_long.hold[victim].tsc)
			victim = i;
	}
	if (!cpu_acct_long.hold[victim].tsc ||
	    hold.tsc > cpu_acct_long.hold[victim].tsc)
		cpu_acct_long.hold[victim] = hold;
	(void)covered;
}

/* A sampled hold ended: wall (cycles) versus the host thread's CPU time. */
static void lkl_cpu_acct_preempt_hold(u64 held, unsigned int kind)
{
	struct lkl_cpu_acct_preempt *pr = &cpu_acct_preempt;
	u64 cpu1, cpu_ns, wall_ns;

	if (!lkl_ops->thread_equal(cpu_acct_hold_thread, lkl_ops->thread_self())) {
		pr->multi_thread_holds++;
		return;
	}
	cpu1 = lkl_ops->thread_cputime();
	cpu_ns = cpu1 > cpu_acct_hold_cpu0 ? cpu1 - cpu_acct_hold_cpu0 : 0;
	wall_ns = lkl_tsc_cycles_to_ns(held);
	pr->sampled_holds++;
	pr->sampled_wall_ns += wall_ns;
	pr->sampled_cpu_ns += cpu_ns;
	if (held >= LKL_CPU_ACCT_LONG_HOLD_TSC && wall_ns) {
		u64 lost = wall_ns > cpu_ns ? wall_ns - cpu_ns : 0;
		unsigned int bucket = min_t(unsigned int,
			fls64(lost / 1000), LKL_CPU_ACCT_PREEMPT_HIST - 1);
		unsigned int w, worst = 0;

		pr->long_holds++;
		pr->long_wall_ns += wall_ns;
		pr->long_cpu_ns += cpu_ns;
		pr->long_preempted_ns += lost;
		pr->hist[bucket]++;
		for (w = 1; w < LKL_CPU_ACCT_PREEMPT_WORST; w++)
			if (pr->worst[w].wall_ns - pr->worst[w].cpu_ns <
			    pr->worst[worst].wall_ns - pr->worst[worst].cpu_ns)
				worst = w;
		if (lost > pr->worst[worst].wall_ns - pr->worst[worst].cpu_ns ||
		    !pr->worst[worst].wall_ns) {
			pr->worst[worst].wall_ns = wall_ns;
			pr->worst[worst].cpu_ns = cpu_ns;
			pr->worst[worst].kind = kind;
			pr->worst[worst].key = lkl_cpu_acct_task_key(current);
			pr->worst[worst].switches = cpu_acct_hold_switches;
		}
	}
}

/* cpu.lock held, cpu.count already zero: the outermost release. */
static void lkl_cpu_acct_hold_end(void)
{
	unsigned int kind = lkl_cpu_acct_hold_kind();
	u64 now = lkl_cpu_acct_tsc();
	u64 held = now - cpu.acct_start;
	unsigned int bucket = min_t(unsigned int, fls64(held),
				    LKL_CPU_ACCT_HIST_BUCKETS - 1);

	if (held > cpu_acct_hist.max_tsc) {
		cpu_acct_hist.max_tsc = held;
		cpu_acct_hist.max_kind = kind;
		cpu_acct_hist.max_key = lkl_cpu_acct_task_key(current);
		cpu_acct_hist.max_switches = cpu_acct_hold_switches;
	}
	cpu_acct_hist.count[kind][bucket]++;
	cpu_acct_hist.tsc[kind][bucket] += held;
	cpu_acct_hold_end_tsc = now;
	if (cpu_acct_hold_sampled) {
		lkl_cpu_acct_preempt_hold(held, kind);
		cpu_acct_hold_sampled = false;
	}
	lkl_cpu_acct_seg_close(current, now);
	cpu_acct_long.all_count++;
	cpu_acct_long.all_tsc += held;
	if (held >= LKL_CPU_ACCT_LONG_HOLD_TSC) {
		cpu_acct_long.long_count++;
		cpu_acct_long.long_tsc += held;
		lkl_cpu_acct_long_record(held, kind, now);
	}
	current->thread.acct_key = 0;
	cpu_acct.holds[kind]++;
	cpu_acct.held_tsc[kind] += held;
	if (kind == LKL_CPU_ACCT_HOLD_EXT_OTHER)
		lkl_cpu_acct_site_add(held);
	cpu.acct_pc = 0;
	cpu.acct_caller_pc = 0;
	cpu.acct_hint = 0;
}

#if defined(PS5_HOTPATH) && PS5_HOTPATH
static struct lkl_cpu_lease_profile lease_profile;

static unsigned int lkl_cpu_profile_slot(void)
{
	struct thread_info *ti = current_thread_info();
	const char *comm = ti && ti->task ? ti->task->comm : "host";
	unsigned int i;

	for (i = 0; i < LKL_CPU_LEASE_PROFILE_SLOTS - 1; i++) {
		struct lkl_cpu_lease_comm_stat *slot = &lease_profile.slots[i];

		if (!slot->comm[0]) {
			strscpy(slot->comm, comm, sizeof(slot->comm));
			return i;
		}
		if (!strncmp(slot->comm, comm, sizeof(slot->comm)))
			return i;
	}
	strscpy(lease_profile.slots[i].comm, "<other>",
		sizeof(lease_profile.slots[i].comm));
	return i;
}

int lkl_cpu_lease_profile_snapshot(struct lkl_cpu_lease_profile *profile)
{
	int ret;

	if (!profile)
		return -EINVAL;
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	*profile = lease_profile;
	lkl_cpu_put();
	return 0;
}
#else
int lkl_cpu_lease_profile_snapshot(struct lkl_cpu_lease_profile *profile)
{
	return -EOPNOTSUPP;
}
#endif

#endif

/*
 * A release that wakes a sleeper reserves the unowned CPU for it (handoffs):
 * arrivals that find the CPU unowned but reserved queue behind it.  The woken
 * thread may need ~100 us to be scheduled, during which the CPU would idle
 * with runnable work, so an arrival may take a reservation that is older than
 * LKL_CPU_HANDOFF_EXPIRE_TSC cycles (a few us) -- a "barge".
 *
 * Invariant (anti-starvation, preserved from patch 0174): after a release that
 * woke sleeper S, at most LKL_CPU_HANDOFF_MAX_BARGES arrivals can take the CPU
 * before S does.  handoff_barges counts barges since a woken thread last took
 * the CPU; at the limit the reservation is absolute again.  A sleeper that
 * loses its reservation to a barge goes back to sleep (its token is consumed,
 * sleepers is incremented again) and is woken, with a fresh reservation, by
 * the barger's own release, so every sleeper is served after at most
 * MAX_BARGES holds per wake-up.  Where the TSC is unavailable the age is
 * always zero and nothing ever expires (original behaviour).
 */
#define LKL_CPU_HANDOFF_EXPIRE_TSC 20000ULL
#define LKL_CPU_HANDOFF_MAX_BARGES 4U
