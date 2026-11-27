/*
 * cpu.c: accounting snapshots and per-syscall step accounting.
 * Part of cpu.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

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
