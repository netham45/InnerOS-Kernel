/*
 * cpu.c: accounting snapshots and per-syscall step accounting.
 * Part of cpu.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

#ifdef CONFIG_LKL_SMP
void lkl_cpu_lease_snapshot(struct lkl_cpu_lease_state *state)
{
	struct lkl_cpu *cpu = &lkl_cpus[0];
	unsigned int nr, i;

	if (!state)
		return;
	/* No CPU or mutex acquisition: the watchdog must never join the stall. */
	state->count = 0;
	state->handoffs = 0;
	state->sleepers = lkl_cpu_any_sleepers() + READ_ONCE(cpu_advisory_notified);
	for (nr = 0; nr < lkl_ncpus(); nr++) {
		state->count += READ_ONCE(lkl_cpus[nr].count);
		state->handoffs += READ_ONCE(lkl_cpus[nr].handoffs);
		state->sleepers += READ_ONCE(lkl_cpus[nr].target_sleepers);
		state->handoffs += READ_ONCE(lkl_cpus[nr].target_handoff);
		if (!lkl_cpu_owner_tid(cpu) && lkl_cpu_owner(nr))
			cpu = &lkl_cpus[nr];
	}
	state->owner = lkl_cpu_owner_tid(cpu);
	state->owner_pid = READ_ONCE(cpu->owner_pid);
	for (i = 0; i < sizeof(state->owner_comm); i++)
		state->owner_comm[i] = READ_ONCE(cpu->owner_comm[i]);
	state->owner_work_func = READ_ONCE(cpu->owner_work_func);
	state->owner_comm[sizeof(state->owner_comm) - 1] = 0;
}

/* Lock-free observation; counters sampled from different tokens can span a hold. */
static int lkl_cpu_acct_copy(const void *src_, void *dst_, size_t size)
{
	const u64 *src = src_;
	u64 *dst = dst_;
	size_t i;

	for (i = 0; i < size / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
	return 0;
}

static void lkl_cpu_acct_sum(u64 *dst, const u64 *src, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		dst[i] += READ_ONCE(src[i]);
}

/* Sum contiguous u64 counters; fields that represent maxima are separate. */
#define ACCT_ADD(first, last) lkl_cpu_acct_sum((u64 *)&out->first, \
	(const u64 *)&src->first, \
	((char *)(&out->last + 1) - (char *)&out->first) / sizeof(u64))
#define ACCT_MAX(field) (out->field = max(out->field, READ_ONCE(src->field)))

#define ACCT_HEADER(member) \
	unsigned int nr; \
	if (!out) \
		return -EINVAL; \
	if (lkl_ncpus() == 1) { \
		lkl_cpu_acct_copy(&cpu_accounts[0].member, out, sizeof(*out)); \
		out->version = 1; \
	} else { \
		memset(out, 0, sizeof(*out)); \
		out->version = 1; \
	}
#define ACCT_EACH(member) \
	for (nr = 0; lkl_ncpus() > 1 && nr < lkl_ncpus(); nr++)

/* Merge the largest records into the existing fixed-size snapshot ABI. */
#define ACCT_TOP(dst, records, metric) do { \
	unsigned int _i, _j, _min; \
	for (_i = 0; _i < ARRAY_SIZE(records); _i++) { \
		const typeof((records)[0]) *_rec = &(records)[_i]; \
		_min = 0; \
		for (_j = 1; _j < ARRAY_SIZE(dst); _j++) \
			if (metric(&(dst)[_j]) < metric(&(dst)[_min])) \
				_min = _j; \
		if (metric(_rec) > metric(&(dst)[_min])) \
			(dst)[_min] = *_rec; \
	} \
} while (0)

static u64 lkl_cpu_acct_preempt_lost(const struct lkl_cpu_acct_preempt_ev *ev)
{
	u64 wall = READ_ONCE(ev->wall_ns), cpu = READ_ONCE(ev->cpu_ns);

	return wall > cpu ? wall - cpu : 0;
}

#define ACCT_LOST(ev) lkl_cpu_acct_preempt_lost(ev)
#define ACCT_STALL(ev) READ_ONCE((ev)->lost_ns)
#define ACCT_LONG(ev) READ_ONCE((ev)->tsc)

int lkl_ext_user_cpu_acct_snapshot(struct lkl_cpu_acct_snapshot *out)
{
	ACCT_HEADER(holds);

	ACCT_EACH(holds) {
		const struct lkl_cpu_acct_snapshot *src = &cpu_accounts[nr].holds;
		ACCT_ADD(gets, wait_tsc);
		ACCT_ADD(holds, mm_teardown_tsc);
	}
	out->max_waiters = READ_ONCE(cpu_max_waiters);
	return 0;
}

int lkl_cpu_token_acct_snapshot(unsigned int cpu, struct lkl_cpu_token_acct *out)
{
	const struct lkl_cpu_account *acct;
	const unsigned int phase = LKL_CPU_ACCT_PH_RQ_SWITCH_WINDOW;
	unsigned int kind;

	if (!out || cpu >= lkl_ncpus())
		return -EINVAL;
	acct = &cpu_accounts[cpu];
	out->gets = READ_ONCE(acct->holds.gets);
	out->waits = READ_ONCE(acct->holds.waits);
	out->wait_tsc = READ_ONCE(acct->holds.wait_tsc);
	out->holds = 0;
	out->held_tsc = 0;
	for (kind = 0; kind < LKL_CPU_ACCT_HOLD_KINDS; kind++) {
		out->holds += READ_ONCE(acct->holds.holds[kind]);
		out->held_tsc += READ_ONCE(acct->holds.held_tsc[kind]);
	}
	out->rq_switch_count = READ_ONCE(acct->phases.count[phase]);
	out->rq_switch_tsc = READ_ONCE(acct->phases.wall_tsc[phase]);
	out->rq_switch_max_tsc = READ_ONCE(acct->phases.max_tsc[phase]);
	return 0;
}

int lkl_cpu_acct_runs_snapshot(struct lkl_cpu_acct_runs *out)
{
	ACCT_HEADER(runs);

	ACCT_EACH(runs) {
		const struct lkl_cpu_acct_runs *src = &cpu_accounts[nr].runs;
		ACCT_ADD(run_tsc, segs);
	}
	return 0;
}

int lkl_cpu_acct_holdhist_snapshot(struct lkl_cpu_acct_holdhist *out)
{
	ACCT_HEADER(hist);

	ACCT_EACH(hist) {
		const struct lkl_cpu_acct_holdhist *src = &cpu_accounts[nr].hist;
		ACCT_ADD(count, tsc);
		ACCT_ADD(switches, switches);
		if (READ_ONCE(src->max_tsc) > out->max_tsc) {
			out->max_tsc = READ_ONCE(src->max_tsc);
			out->max_kind = READ_ONCE(src->max_kind);
			out->max_key = READ_ONCE(src->max_key);
			out->max_switches = READ_ONCE(src->max_switches);
		}
	}
	return 0;
}

int lkl_cpu_acct_idle_snapshot(struct lkl_cpu_acct_idle *out)
{
	ACCT_HEADER(idle);

	ACCT_EACH(idle) {
		const struct lkl_cpu_acct_idle *src = &cpu_accounts[nr].idle;
		ACCT_ADD(count, barges);
	}
	return 0;
}

int lkl_cpu_acct_phases_snapshot(struct lkl_cpu_acct_phases *out)
{
	ACCT_HEADER(phases);

	ACCT_EACH(phases) {
		const struct lkl_cpu_acct_phases *src = &cpu_accounts[nr].phases;
		unsigned int i;

		ACCT_ADD(count, off_tsc);
		ACCT_ADD(aux_sum, aux_sum);
		for (i = 0; i < LKL_CPU_ACCT_PH_SLOTS; i++) {
			u64 wall = READ_ONCE(src->max_tsc[i]);

			if (wall > out->max_tsc[i]) {
				out->max_tsc[i] = wall;
				out->max_aux[i] = READ_ONCE(src->max_aux[i]);
			}
		}
	}
	return 0;
}

int lkl_cpu_acct_irqs_snapshot(struct lkl_cpu_acct_irqs *out)
{
	ACCT_HEADER(irqs);

	ACCT_EACH(irqs) {
		const struct lkl_cpu_acct_irqs *src = &cpu_accounts[nr].irqs;
		unsigned int i;

		ACCT_ADD(sirq_count, sirq_tsc);
		ACCT_ADD(irq_count, irq_tsc);
		ACCT_ADD(irq_exit_count, irq_exit_tsc);
		ACCT_ADD(defer_count, defer_tsc);
		for (i = 0; i < LKL_CPU_ACCT_SIRQS; i++)
			ACCT_MAX(sirq_max[i]);
		for (i = 0; i < LKL_CPU_ACCT_IRQS; i++)
			ACCT_MAX(irq_max[i]);
		ACCT_MAX(irq_exit_max);
		ACCT_MAX(defer_max);
	}
	return 0;
}

int lkl_cpu_acct_mn_snapshot(struct lkl_cpu_acct_mn *out)
{
	ACCT_HEADER(mn);

	ACCT_EACH(mn) {
		const struct lkl_cpu_acct_mn *src = &cpu_accounts[nr].mn;
		unsigned int i;

		ACCT_ADD(exec_wait_count, exec_wait_tsc);
		ACCT_ADD(exec_siblings_total, exec_siblings_total);
		ACCT_ADD(irq_count, irq_tsc);
		ACCT_MAX(exec_wait_max);
		ACCT_MAX(exec_siblings_max);
		for (i = 0; i < LKL_CPU_ACCT_MN_IRQ_OWNERS; i++)
			ACCT_MAX(irq_max[i]);
	}
	return 0;
}

int lkl_cpu_acct_slices_snapshot(struct lkl_cpu_acct_slices *out)
{
	ACCT_HEADER(slices);

	ACCT_EACH(slices) {
		const struct lkl_cpu_acct_slices *src = &cpu_accounts[nr].slices;
		unsigned int i;

		ACCT_ADD(slices, lost_ns);
		ACCT_ADD(unmeasured, lost_hist);
		for (i = 0; i < LKL_CPU_ACCT_KEYS; i++)
			ACCT_MAX(max_lost_ns[i]);
	}
	out->enabled = lkl_ops->thread_cputime && !READ_ONCE(cpu_acct_cputime_off);
	return 0;
}

int lkl_cpu_acct_stalls_snapshot(struct lkl_cpu_acct_stalls *out)
{
	ACCT_HEADER(stalls);

	ACCT_EACH(stalls) {
		const struct lkl_cpu_acct_stalls *src = &cpu_accounts[nr].stalls;
		ACCT_ADD(big, class_lost_ns);
		ACCT_TOP(out->worst, src->worst, ACCT_STALL);
		out->worst_n = min_t(u64, LKL_CPU_ACCT_STALL_WORST,
			out->worst_n + READ_ONCE(src->worst_n));
	}
	out->enabled = READ_ONCE(cpu_acct_stall_on) && lkl_ops->thread_cputime &&
		!READ_ONCE(cpu_acct_cputime_off);
	out->threshold_ns = READ_ONCE(cpu_acct_stall_threshold_ns);
	return 0;
}

int lkl_cpu_acct_preempt_snapshot(struct lkl_cpu_acct_preempt *out)
{
	ACCT_HEADER(preempt);

	ACCT_EACH(preempt) {
		const struct lkl_cpu_acct_preempt *src = &cpu_accounts[nr].preempt;
		unsigned int i;

		ACCT_ADD(sampled_holds, hist);
		ACCT_ADD(op_calls, op_lost_ns);
		ACCT_TOP(out->worst, src->worst, ACCT_LOST);
		for (i = 0; i < LKL_CPU_ACCT_PREEMPT_OPS; i++)
			ACCT_MAX(op_max_lost_ns[i]);
	}
	out->enabled = lkl_ops->thread_cputime && !READ_ONCE(cpu_acct_cputime_off);
	return 0;
}

int lkl_cpu_acct_syscall_steps(struct lkl_cpu_acct_steps *out)
{
	ACCT_HEADER(steps);

	ACCT_EACH(steps) {
		const struct lkl_cpu_acct_steps *src = &cpu_accounts[nr].steps;
		ACCT_ADD(count, cycles);
	}
	return 0;
}

int lkl_cpu_acct_keystat_snapshot(struct lkl_cpu_acct_keystat *out)
{
	u64 pos[NR_CPUS];
	unsigned int left[NR_CPUS], i;
	ACCT_HEADER(keystat);

	ACCT_EACH(keystat) {
		const struct lkl_cpu_acct_keystat *src = &cpu_accounts[nr].keystat;

		ACCT_ADD(slow_n, slow_n);
		for (i = 0; i < LKL_CPU_ACCT_KEYS; i++)
			ACCT_MAX(run_max[i]);
		pos[nr] = READ_ONCE(src->ring_n);
		left[nr] = min_t(u64, pos[nr], LKL_CPU_ACCT_SLOW_RING);
		out->ring_n += pos[nr];
	}
	/* Merge newest to oldest, retaining the ring_n % ring-size ABI. */
	for (i = 0; lkl_ncpus() > 1 && i < LKL_CPU_ACCT_SLOW_RING; i++) {
		const struct lkl_cpu_acct_slow *latest = NULL;
		unsigned int which = 0;
		u64 tsc = 0;

		for (nr = 0; nr < lkl_ncpus(); nr++) {
			const struct lkl_cpu_acct_slow *entry;
			u64 stamp;

			if (!left[nr])
				continue;
			entry = &cpu_accounts[nr].keystat.ring[(pos[nr] - 1) % LKL_CPU_ACCT_SLOW_RING];
			stamp = READ_ONCE(entry->end_tsc);
			if (!latest || stamp > tsc) {
				latest = entry;
				tsc = stamp;
				which = nr;
			}
		}
		if (!latest)
			break;
		out->ring[(out->ring_n - 1 - i) % LKL_CPU_ACCT_SLOW_RING] = *latest;
		pos[which]--;
		left[which]--;
	}
	return 0;
}

int lkl_cpu_acct_longholds_snapshot(struct lkl_cpu_acct_longholds *out)
{
	ACCT_HEADER(longholds);

	ACCT_EACH(longholds) {
		const struct lkl_cpu_acct_longholds *src = &cpu_accounts[nr].longholds;
		unsigned int i, j;

		ACCT_ADD(long_count, all_tsc);
		ACCT_TOP(out->hold, src->hold, ACCT_LONG);
		for (i = 0; i < LKL_CPU_ACCT_LONGAGG; i++) {
			const struct lkl_cpu_acct_longagg *entry = &src->agg[i];
			u64 tsc = READ_ONCE(entry->tsc);

			if (!tsc)
				continue;
			for (j = 0; j < LKL_CPU_ACCT_LONGAGG; j++) {
				struct lkl_cpu_acct_longagg *dst = &out->agg[j];

				if (!dst->tsc) {
					*dst = *entry;
					break;
				}
				if (dst->key == READ_ONCE(entry->key) &&
				    lkl_cpu_acct_comm_equal(dst->comm, entry->comm)) {
					dst->tsc += tsc;
					dst->slices += READ_ONCE(entry->slices);
					dst->holds += READ_ONCE(entry->holds);
					break;
				}
			}
		}
	}
	return 0;
}

#undef ACCT_ADD
#undef ACCT_MAX
#undef ACCT_HEADER
#undef ACCT_EACH
#undef ACCT_TOP
#undef ACCT_LOST
#undef ACCT_STALL
#undef ACCT_LONG

/* Merge equal (pc, caller_pc) keys, preserving the separate overflow row. */
static int lkl_cpu_acct_sites_snapshot(struct lkl_cpu_acct_site *out,
				      unsigned int max, unsigned long *base,
				      bool runs)
{
	struct lkl_cpu_acct_site overflow = { .pc = ~0UL, .caller_pc = ~0UL };
	unsigned int nr, n = 0;

	if (!out || !base)
		return -EINVAL;
	*base = (unsigned long)&lkl_cpu_get;
	for (nr = 0; nr < lkl_ncpus(); nr++) {
		const struct lkl_cpu_account *acct = &cpu_accounts[nr];
		const struct lkl_cpu_acct_site *tab = runs ? acct->ext_runs_tab : acct->sites;
		const struct lkl_cpu_acct_site *extra = runs ? &acct->ext_runs_overflow : &acct->site_overflow;
		unsigned int i;

		for (i = 0; i < LKL_CPU_ACCT_SITE_SLOTS; i++) {
			u64 holds = READ_ONCE(tab[i].holds), pc, caller;
			unsigned int j;

			if (!holds)
				continue;
			pc = READ_ONCE(tab[i].pc);
			caller = READ_ONCE(tab[i].caller_pc);
			for (j = 0; j < n; j++)
				if (out[j].pc == pc && out[j].caller_pc == caller)
					break;
			if (j == n && n < max)
				out[n++] = (struct lkl_cpu_acct_site) { .pc = pc, .caller_pc = caller };
			if (j < n) {
				out[j].holds += holds;
				out[j].held_tsc += READ_ONCE(tab[i].held_tsc);
			}
		}
		overflow.holds += READ_ONCE(extra->holds);
		overflow.held_tsc += READ_ONCE(extra->held_tsc);
	}
	if (n < max && overflow.holds)
		out[n++] = overflow;
	return n;
}

int lkl_cpu_acct_ext_runs(struct lkl_cpu_acct_site *out, unsigned int max,
			  unsigned long *base)
{
	return lkl_cpu_acct_sites_snapshot(out, max, base, true);
}

int lkl_cpu_acct_ext_other_sites(struct lkl_cpu_acct_site *out,
				 unsigned int max, unsigned long *base)
{
	return lkl_cpu_acct_sites_snapshot(out, max, base, false);
}

/*
 * Where a syscall lease hold goes, step by step (stamps: see cpu_acct.h).
 * Called by the lease holder just before it releases the lease with the
 * handle's stamps [0]..[5] and the release time; adds the six intervals
 * bind (acquired -> bound), import (-> xstate/regs imported), enter (->
 * body entered), body, export (-> signals/xstate exported, uaccess reset),
 * release (-> about to release the lease) to the class of the body: short
 * (< LKL_CPU_ACCT_STEP_SHORT_BODY cycles) or long (blocking/slow syscalls).
 * A hold whose body never returned (exit, rejected syscall) has stamp [4]
 * clear and is not counted.  A backwards stamp (a hand-off to another CPU's
 * TSC) counts as a zero interval.  Plain adds under the lease.
 */
void lkl_cpu_acct_steps_commit(u64 *step, u64 release)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());
	u64 delta[LKL_CPU_ACCT_STEPS];
	unsigned int i, cls;

	if (!step || !step[4])
		return;
	if (step[5]) {
		for (i = 0; i < LKL_CPU_ACCT_STEPS; i++) {
			u64 next = i + 1 < LKL_CPU_ACCT_STEPS ? step[i + 1] :
				release;

			delta[i] = next > step[i] ? next - step[i] : 0;
		}
		cls = delta[3] >= LKL_CPU_ACCT_STEP_SHORT_BODY;
		acct->steps.count[cls]++;
		for (i = 0; i < LKL_CPU_ACCT_STEPS; i++)
			acct->steps.cycles[cls][i] += delta[i];
	}
	step[4] = 0;
}

/*
 * Always-on per-syscall stage profile (asm/sysprof.h).  One table per lease token, written by the token's holder with plain adds (the hold's own commit runs just before it);
 * lkl_sysprof_snapshot sums the tables lock-free, a snapshot may span one hold being added.
 */
#ifdef CONFIG_LKL_PROFILING
/* One table per possible CPU in guest memory (lkl_cpu_acct_alloc_logs()): 1.7 MiB for 16, which in the core image's .bss would be the host kernel's memory. */
static struct lkl_sysprof_row (*sysprof_rows)[LKL_SYSPROF_ROWS];

int lkl_sysprof_syscall_hold(struct lkl_external_task *task, u64 nr, const u64 *step)
{
	struct lkl_sysprof_pending *pending = lkl_external_task_sysprof_slot(task);
	struct lkl_ext_acct_stamps *stamps = lkl_external_task_acct_slot(task);

	if (!pending || !stamps || !step || !sysprof_rows)
		return 0;
	return lkl_sysprof_hold(sysprof_rows[lkl_cpu_this()->id], pending, nr, step, stamps->enter_tsc, stamps->acquired_tsc);
}

void lkl_sysprof_syscall_released(struct lkl_external_task *task, u64 export_done, u64 release_begins, u64 returned)
{
	struct lkl_sysprof_pending *pending = lkl_external_task_sysprof_slot(task);

	if (pending)
		lkl_sysprof_released(pending, export_done, release_begins, returned);
}

int lkl_sysprof_snapshot(struct lkl_sysprof *out)
{
	unsigned int cpu, i;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->version = LKL_SYSPROF_VERSION;
	out->rows = LKL_SYSPROF_ROWS;
	for (cpu = 0; sysprof_rows && cpu < nr_cpu_ids; cpu++)
		for (i = 0; i < LKL_SYSPROF_ROWS; i++)
			lkl_sysprof_sum(&out->row[i], &sysprof_rows[cpu][i]);
	return 0;
}
#endif

/*
 * The large accounting tables (the per-hold slice logs, 4 MiB for 16 CPUs, and
 * the per-syscall rows) live in guest memory, for the CPUs this kernel can
 * have.  setup_arch(), once memblock serves; a hold that ran earlier, or an
 * allocation that failed, simply logs no slices and no rows.
 */
void __init lkl_cpu_acct_alloc_logs(void)
{
#ifdef CONFIG_LKL_PROFILING
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		cpu_accounts[cpu].slice_log = memblock_alloc(
			array_size(LKL_CPU_ACCT_SLICE_LOG,
				   sizeof(*cpu_accounts[cpu].slice_log)),
			SMP_CACHE_BYTES);
	sysprof_rows = memblock_alloc(array_size(nr_cpu_ids, sizeof(*sysprof_rows)),
				      SMP_CACHE_BYTES);
#endif
}


/*
 * Called by the lease owner right after an entry point takes the lease:
 * declares the kind of the hold.  Only the outermost entry classifies a
 * hold; a nested entry made while a hold is open leaves it alone.  A later
 * outermost declaration replaces an earlier one (a generic external-task
 * entry declares EXT_OTHER, the syscall/fault entry then refines it).
 */
void lkl_cpu_acct_hint(enum lkl_cpu_acct_hold_kind kind)
{
	struct lkl_cpu *cpu = lkl_cpu_this();

	if (READ_ONCE(cpu->count) == 1)
		cpu->acct_hint = kind + 1;
}

/*
 * TSC taken when the caller's just-completed outermost get acquired the
 * lease (shared with the hold's start, saving a rdtsc); a fresh reading if
 * that get was nested.  Caller holds the lease.
 */
/* TSC of the last lease release that handed the CPU to a sleeping waiter (the sem_up side of lkl_cpu_put); 0 = none yet.  Read by the fault profile (lease hand-off latency). */
u64 lkl_cpu_acct_handoff_tsc(void)
{
	return READ_ONCE(lkl_cpu_this()->handoff_tsc);
}

u64 lkl_cpu_acct_acquired_tsc(void)
{
	struct lkl_cpu *cpu = lkl_cpu_this();

	if (READ_ONCE(cpu->count) == 1)
		return cpu->acct_start;
	return lkl_cpu_acct_tsc();
}

/* Lifecycle intervals are timed by the thread running the Linux code. */
void lkl_cpu_acct_life_add(enum lkl_cpu_acct_life which, u64 cycles)
{
	struct lkl_cpu_account *acct = lkl_cpu_stats(lkl_cpu_this());

	switch (which) {
	case LKL_CPU_ACCT_LIFE_EXEC_REPLACE:
		acct->holds.exec_replace_count++;
		acct->holds.exec_replace_tsc += cycles;
		break;
	case LKL_CPU_ACCT_LIFE_EXEC_IMAGE:
		acct->holds.exec_image_count++;
		acct->holds.exec_image_tsc += cycles;
		break;
	case LKL_CPU_ACCT_LIFE_EXIT:
		acct->holds.exit_count++;
		acct->holds.exit_tsc += cycles;
		break;
	case LKL_CPU_ACCT_LIFE_MM_TEARDOWN:
		acct->holds.mm_teardown_count++;
		acct->holds.mm_teardown_tsc += cycles;
		break;
	}
}
#else

void lkl_cpu_lease_snapshot(struct lkl_cpu_lease_state *state)
{
	size_t i;

	if (!state)
		return;
	/* No CPU or mutex acquisition: the watchdog must never join the stall. */
	state->owner = READ_ONCE(cpu.owner);
	state->count = READ_ONCE(cpu.count);
	state->sleepers = READ_ONCE(cpu.sleepers);
	state->handoffs = READ_ONCE(cpu.handoffs);
	state->owner_pid = READ_ONCE(cpu.owner_pid);
	for (i = 0; i < sizeof(state->owner_comm); i++)
		state->owner_comm[i] = READ_ONCE(cpu.owner_comm[i]);
	state->owner_work_func = READ_ONCE(cpu.owner_work_func);
	state->owner_comm[sizeof(state->owner_comm) - 1] = 0;
}

int lkl_ext_user_cpu_acct_snapshot(struct lkl_cpu_acct_snapshot *out)
{
	const u64 *src = (const u64 *)&cpu_acct;
	u64 *dst = (u64 *)out;
	size_t i;

	BUILD_BUG_ON(sizeof(*out) != 33 * sizeof(u64));
	if (!out)
		return -EINVAL;
	/* Lock-free: a snapshot may span one hold being begun or ended. */
	for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
	return 0;
}

static int lkl_cpu_acct_copy(const void *src_, void *dst_, size_t size)
{
	const u64 *src = src_;
	u64 *dst = dst_;
	size_t i;

	/* Lock-free: a snapshot may span one slice being added. */
	for (i = 0; i < size / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
	return 0;
}

int lkl_cpu_acct_runs_snapshot(struct lkl_cpu_acct_runs *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_acct_runs, out, sizeof(*out));
}

int lkl_cpu_acct_holdhist_snapshot(struct lkl_cpu_acct_holdhist *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_acct_hist, out, sizeof(*out));
}

int lkl_cpu_acct_keystat_snapshot(struct lkl_cpu_acct_keystat *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_acct_keystat, out, sizeof(*out));
}

int lkl_cpu_acct_longholds_snapshot(struct lkl_cpu_acct_longholds *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_acct_long, out, sizeof(*out));
}

int lkl_cpu_acct_idle_snapshot(struct lkl_cpu_acct_idle *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_acct_idle, out, sizeof(*out));
}

int lkl_cpu_acct_phases_snapshot(struct lkl_cpu_acct_phases *out)
{
	if (!out)
		return -EINVAL;
	return lkl_cpu_acct_copy(&cpu_acct_phases, out, sizeof(*out));
}

int lkl_cpu_acct_ext_runs(struct lkl_cpu_acct_site *out, unsigned int max,
			  unsigned long *base)
{
	unsigned int i, n = 0;

	if (!out || !base)
		return -EINVAL;
	*base = (unsigned long)&lkl_cpu_get;
	for (i = 0; i < LKL_CPU_ACCT_SITE_SLOTS && n < max; i++) {
		const struct lkl_cpu_acct_site *site = &cpu_acct_ext_runs_tab[i];
		u64 slices = READ_ONCE(site->holds);

		if (!slices)
			continue;
		out[n].pc = READ_ONCE(site->pc);
		out[n].caller_pc = READ_ONCE(site->caller_pc);
		out[n].holds = slices;
		out[n].held_tsc = READ_ONCE(site->held_tsc);
		n++;
	}
	if (n < max && READ_ONCE(cpu_acct_ext_runs_overflow.holds)) {
		out[n].pc = ~0UL;
		out[n].caller_pc = ~0UL;
		out[n].holds = READ_ONCE(cpu_acct_ext_runs_overflow.holds);
		out[n].held_tsc = READ_ONCE(cpu_acct_ext_runs_overflow.held_tsc);
		n++;
	}
	return n;
}

/*
 * Copy up to @max EXT_OTHER acquirer sites (unordered; the overflow site, if
 * any, last) and return how many.  *@base is the address of lkl_cpu_get():
 * report pc - base, then resolve it offline as symbol(lkl_cpu_get) + delta.
 * Lock-free: an entry may span one hold being added.
 */
int lkl_cpu_acct_ext_other_sites(struct lkl_cpu_acct_site *out,
				 unsigned int max, unsigned long *base)
{
	unsigned int i, n = 0;

	if (!out || !base)
		return -EINVAL;
	*base = (unsigned long)&lkl_cpu_get;
	for (i = 0; i < LKL_CPU_ACCT_SITE_SLOTS && n < max; i++) {
		const struct lkl_cpu_acct_site *site = &cpu_acct_sites[i];
		u64 holds = READ_ONCE(site->holds);

		if (!holds)
			continue;
		out[n].pc = READ_ONCE(site->pc);
		out[n].caller_pc = READ_ONCE(site->caller_pc);
		out[n].holds = holds;
		out[n].held_tsc = READ_ONCE(site->held_tsc);
		n++;
	}
	if (n < max && READ_ONCE(cpu_acct_site_overflow.holds)) {
		out[n].pc = ~0UL;
		out[n].caller_pc = ~0UL;
		out[n].holds = READ_ONCE(cpu_acct_site_overflow.holds);
		out[n].held_tsc = READ_ONCE(cpu_acct_site_overflow.held_tsc);
		n++;
	}
	return n;
}

/*
 * Where a syscall lease hold goes, step by step (stamps: see cpu_acct.h).
 * Called by the lease holder just before it releases the lease with the
 * handle's stamps [0]..[5] and the release time; adds the six intervals
 * bind (acquired -> bound), import (-> xstate/regs imported), enter (->
 * body entered), body, export (-> signals/xstate exported, uaccess reset),
 * release (-> about to release the lease) to the class of the body: short
 * (< LKL_CPU_ACCT_STEP_SHORT_BODY cycles) or long (blocking/slow syscalls).
 * A hold whose body never returned (exit, rejected syscall) has stamp [4]
 * clear and is not counted.  A backwards stamp (a hand-off to another CPU's
 * TSC) counts as a zero interval.  Plain adds under the lease.
 */
static struct lkl_cpu_acct_steps cpu_acct_steps = { .version = 1 };

void lkl_cpu_acct_steps_commit(u64 *step, u64 release)
{
	u64 delta[LKL_CPU_ACCT_STEPS];
	unsigned int i, cls;

	if (!step || !step[4])
		return;
	if (step[5]) {
		for (i = 0; i < LKL_CPU_ACCT_STEPS; i++) {
			u64 next = i + 1 < LKL_CPU_ACCT_STEPS ? step[i + 1] :
				release;

			delta[i] = next > step[i] ? next - step[i] : 0;
		}
		cls = delta[3] >= LKL_CPU_ACCT_STEP_SHORT_BODY;
		cpu_acct_steps.count[cls]++;
		for (i = 0; i < LKL_CPU_ACCT_STEPS; i++)
			cpu_acct_steps.cycles[cls][i] += delta[i];
	}
	step[4] = 0;
}

int lkl_cpu_acct_syscall_steps(struct lkl_cpu_acct_steps *out)
{
	const u64 *src = (const u64 *)&cpu_acct_steps;
	u64 *dst = (u64 *)out;
	size_t i;

	BUILD_BUG_ON(sizeof(*out) != (1 + 2 + 2 * LKL_CPU_ACCT_STEPS) *
		     sizeof(u64));
	if (!out)
		return -EINVAL;
	/* Lock-free: a snapshot may span one hold being committed. */
	for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
	return 0;
}

#ifdef CONFIG_LKL_PROFILING
/* Always-on per-syscall stage profile (asm/sysprof.h): the single token's table, plain adds under the lease. */
static struct lkl_sysprof_row sysprof_rows_up[LKL_SYSPROF_ROWS];

int lkl_sysprof_syscall_hold(struct lkl_external_task *task, u64 nr, const u64 *step)
{
	struct lkl_sysprof_pending *pending = lkl_external_task_sysprof_slot(task);
	struct lkl_ext_acct_stamps *stamps = lkl_external_task_acct_slot(task);

	if (!pending || !stamps || !step)
		return 0;
	return lkl_sysprof_hold(sysprof_rows_up, pending, nr, step, stamps->enter_tsc, stamps->acquired_tsc);
}

void lkl_sysprof_syscall_released(struct lkl_external_task *task, u64 export_done, u64 release_begins, u64 returned)
{
	struct lkl_sysprof_pending *pending = lkl_external_task_sysprof_slot(task);

	if (pending)
		lkl_sysprof_released(pending, export_done, release_begins, returned);
}

int lkl_sysprof_snapshot(struct lkl_sysprof *out)
{
	unsigned int i;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->version = LKL_SYSPROF_VERSION;
	out->rows = LKL_SYSPROF_ROWS;
	for (i = 0; i < LKL_SYSPROF_ROWS; i++)
		lkl_sysprof_sum(&out->row[i], &sysprof_rows_up[i]);
	return 0;
}
#endif

/*
 * Called by the lease owner right after an entry point takes the lease:
 * declares the kind of the hold.  Only the outermost entry classifies a
 * hold; a nested entry made while a hold is open leaves it alone.  A later
 * outermost declaration replaces an earlier one (a generic external-task
 * entry declares EXT_OTHER, the syscall/fault entry then refines it).
 */
void lkl_cpu_acct_hint(enum lkl_cpu_acct_hold_kind kind)
{
	if (READ_ONCE(cpu.count) == 1)
		cpu.acct_hint = kind + 1;
}

/*
 * TSC taken when the caller's just-completed outermost get acquired the
 * lease (shared with the hold's start, saving a rdtsc); a fresh reading if
 * that get was nested.  Caller holds the lease.
 */
/* TSC of the last lease release that handed the CPU to a sleeping waiter (the sem_up side of lkl_cpu_put); 0 = none yet.  Read by the fault profile (lease hand-off latency). */
u64 lkl_cpu_acct_handoff_tsc(void)
{
	return READ_ONCE(cpu.handoff_tsc);
}

u64 lkl_cpu_acct_acquired_tsc(void)
{
	if (READ_ONCE(cpu.count) == 1)
		return cpu.acct_start;
	return lkl_cpu_acct_tsc();
}

/* Lifecycle intervals are timed by the thread running the Linux code. */
void lkl_cpu_acct_life_add(enum lkl_cpu_acct_life which, u64 cycles)
{
	switch (which) {
	case LKL_CPU_ACCT_LIFE_EXEC_REPLACE:
		cpu_acct.exec_replace_count++;
		cpu_acct.exec_replace_tsc += cycles;
		break;
	case LKL_CPU_ACCT_LIFE_EXEC_IMAGE:
		cpu_acct.exec_image_count++;
		cpu_acct.exec_image_tsc += cycles;
		break;
	case LKL_CPU_ACCT_LIFE_EXIT:
		cpu_acct.exit_count++;
		cpu_acct.exit_tsc += cycles;
		break;
	case LKL_CPU_ACCT_LIFE_MM_TEARDOWN:
		cpu_acct.mm_teardown_count++;
		cpu_acct.mm_teardown_tsc += cycles;
		break;
	}
}

/*
 * Host call in flight (patch 0333).  Written only by the lease holder around
 * host operations (nested calls keep the outermost), read lock-free by
 * lkl_cpu_lease_peek(): a wedged holder is then reported as "inside host op X
 * at call site Y since N ms" instead of an anonymous hold.
 */
static struct {
	u64 start, ip, a, b;
	unsigned int ph, depth;
} cpu_hostop;

#endif


/*
 * The guest's allocation frontiers, as offsets from the RAM base: out[0] = highest cleared address of the low zone, out[1] = the movable
 * zone's first address (0 = none), out[2] = highest cleared address of the movable zone (0 = none yet). The supervisor's prefault helper
 * touches only a bounded distance beyond each frontier (never the never-used gap between the zones).
 */
void lkl_ext_user_clear_frontiers(unsigned long *out)
{
	unsigned long low = READ_ONCE(lkl_clear_high_water);
	unsigned long boundary = READ_ONCE(lkl_clear_boundary);
	unsigned long high = READ_ONCE(lkl_clear_high_water_movable);

	out[0] = low > memory_start ? low - memory_start : 0;
	out[1] = boundary > memory_start ? boundary - memory_start : 0;
	out[2] = high > memory_start ? high - memory_start : 0;
}
