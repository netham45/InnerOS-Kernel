/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_SYSPROF_H
#define _ASM_LKL_SYSPROF_H

/*
 * Always-on per-syscall stage profile (docs/PS5_SYSCALL_TIMING.md, "sysprof"): for every syscall entry of a guest endpoint, the TSC cycles of each stage of the path, added
 * into one row per syscall number, per lease token, with plain adds under the lease (nothing atomic, no lock, no allocation): count, a sum per stage, the largest transport
 * total and a log2 histogram of the transport total.  The core sums the tokens (lkl_sysprof_snapshot), takes the difference between two snapshots per window and prints the
 * top syscalls (ps5_prof.c, `ps5: sysprof`).
 *
 * Stages, all TSC cycles of the guest endpoint's own entry:
 *   ACQ      enter -> lease acquired: the lease wait, and the real-time lend made before the acquire attempt (ps5_pri.c, `ps5: pri ceiling cycles`)
 *   BIND     lease held -> the Linux task is current and its entry state is in place (lkl_ext_user_begin_cpu_held: switch_to_host_task, uaccess reset, the user time the native thread ran)
 *   IMPORT   registers / xstate / fs-gs / LDT into the Linux task
 *   PREBODY  ptrace / seccomp / audit / entry work up to the syscall body
 *   BODY     the Linux syscall handler (includes any sleep inside it)
 *   EXPORT   signals, xstate and registers back out, uaccess resets
 *   UNBIND   export done -> the lease release begins (commit, sclat, stamps)
 *   RELEASE  release begins -> the entry has returned from lkl_ext_user_end_acct (lkl_sched_park, lease put, unlend)
 *   BIND_SW  inside BIND: switch_to_host_task alone (path 0 same task, path 1 a scheduler round trip)
 *   BIND_POST inside BIND: after switch_to_host_task up to the end of BIND (uaccess reset, the native user time charge, the phase marker); BIND minus both is the work before the switch
 * UNBIND and RELEASE are only known after the lease is released, so a hold leaves them in its handle and the same task's next hold adds them to the row of the call they belong to, together
 * with the call's histogram entry.  `transport` = BIND + IMPORT + PREBODY + EXPORT + UNBIND + RELEASE (everything of the call except the lease wait and the Linux body): the histogram, the
 * maximum and the ranking use it.  BIND_SW and BIND_POST are parts of BIND, not extra.
 *
 * Self-contained on purpose: the host test (tests/lkl_sysprof_host.c) compiles this header alone.
 */
#ifndef LKL_SYSPROF_HOST
#include <linux/types.h>
#endif

#define LKL_SYSPROF_ACQ 0
#define LKL_SYSPROF_BIND 1
#define LKL_SYSPROF_IMPORT 2
#define LKL_SYSPROF_PREBODY 3
#define LKL_SYSPROF_BODY 4
#define LKL_SYSPROF_EXPORT 5
#define LKL_SYSPROF_UNBIND 6
#define LKL_SYSPROF_RELEASE 7
#define LKL_SYSPROF_BIND_SW 8
#define LKL_SYSPROF_BIND_POST 9
#define LKL_SYSPROF_PRE_GET 10		/* inside BIND: lease acquired (the hold's start stamp) -> lkl_cpu_get() returned: the rest of the acquisition (gate, unlock, lkl_cpu_enter) */
#define LKL_SYSPROF_PRE_BEGIN 11	/* inside BIND: lkl_cpu_get() returned -> switch_to_host_task is entered: hint, phase markers, the entry checks */
#define LKL_SYSPROF_REL_PARK 12		/* inside RELEASE: lkl_ext_user_end_cpu_held (lkl_sched_park, uaccess reset) */
#define LKL_SYSPROF_REL_PUT 13		/* inside RELEASE: lkl_cpu_put (the lease release and the unlend) */
#define LKL_SYSPROF_STAGES 14
/* Rows: syscall numbers 0..478, the last row collects every larger number (and the 32-bit numbers share the rows of the 64-bit ones). */
#define LKL_SYSPROF_ROWS 480
/* Histogram of the transport total: bucket 0 is < 128 cycles, bucket b (1..22) is [2^(6+b), 2^(7+b)) so its upper bound is 2^(7+b), the last bucket (23) is open. */
#define LKL_SYSPROF_HIST 24
#define LKL_SYSPROF_VERSION 1

struct lkl_sysprof_row {
	u64 n;
	u64 cyc[LKL_SYSPROF_STAGES];
	u64 max;			/* largest transport total of one call */
	u32 hist[LKL_SYSPROF_HIST];
};

struct lkl_sysprof {
	u64 version;
	u64 rows;
	struct lkl_sysprof_row row[LKL_SYSPROF_ROWS];
};

/* What a finished hold leaves in its handle for the task's next hold. */
struct lkl_sysprof_pending {
	u64 unbind, release, rel_park, rel_put;
	u64 partial;			/* the call's transport known under the lease (bind + import + prebody + export) */
	u64 sw0, sw1;			/* TSC around switch_to_host_task of the entry that is being held (written by lkl_ext_user_begin_cpu_held) */
	u64 got;			/* TSC when lkl_cpu_get() returned (lkl_ext_user_begin_acct) */
	u64 parked;			/* TSC after lkl_ext_user_end_cpu_held, before lkl_cpu_put (lkl_ext_user_end_acct) */
	u32 nr;
	u32 valid;
};

static inline unsigned int lkl_sysprof_row_of(u64 nr)
{
	return nr < LKL_SYSPROF_ROWS - 1 ? (unsigned int)nr : LKL_SYSPROF_ROWS - 1;
}

static inline unsigned int lkl_sysprof_bucket(u64 cycles)
{
	u64 v = cycles >> 7;
	unsigned int b = 0;

	while (v) {			/* at most 24 steps: the loop is shorter than a branchy fls on the common small totals */
		b++;
		v >>= 1;
		if (b >= LKL_SYSPROF_HIST - 1)
			break;
	}
	return b;
}

/* An interval between two TSC stamps; 0 when a stamp is missing or runs backwards (a hand-off to another CPU's TSC). */
static inline u64 lkl_sysprof_span(u64 from, u64 to)
{
	return from && to > from ? to - from : 0;
}

/* The deferred stages of the previous hold of this task, now that the lease is held again: its unbind and release, and with them its histogram entry and its maximum. */
static inline void lkl_sysprof_add_pending(struct lkl_sysprof_row *rows, struct lkl_sysprof_pending *p)
{
	if (p->valid) {
		struct lkl_sysprof_row *r = &rows[lkl_sysprof_row_of(p->nr)];
		u64 transport = p->partial + p->unbind + p->release;

		r->cyc[LKL_SYSPROF_UNBIND] += p->unbind;
		r->cyc[LKL_SYSPROF_RELEASE] += p->release;
		r->cyc[LKL_SYSPROF_REL_PARK] += p->rel_park;
		r->cyc[LKL_SYSPROF_REL_PUT] += p->rel_put;
		if (transport > r->max)
			r->max = transport;
		r->hist[lkl_sysprof_bucket(transport)]++;
		p->valid = 0;
	}
}

/*
 * One finished syscall hold, the lease held.  @step = the handle's six step stamps ([0] lease acquired, [1] bound, [2] imported, [3] body entered, [4] body returned,
 * [5] exported), @enter / @acquired = the entry's lease stamps.  A hold whose body never returned (step[4] == 0: exit, rejected call) is not counted.
 */
static inline int lkl_sysprof_hold(struct lkl_sysprof_row *rows, struct lkl_sysprof_pending *pending, u64 nr, const u64 *step, u64 enter, u64 acquired)
{
	struct lkl_sysprof_row *r;
	u64 d[LKL_SYSPROF_STAGES];
	unsigned int i;

	lkl_sysprof_add_pending(rows, pending);
	if (!step[4] || !step[5])
		return 0;
	d[LKL_SYSPROF_ACQ] = lkl_sysprof_span(enter, acquired);
	d[LKL_SYSPROF_BIND] = lkl_sysprof_span(step[0], step[1]);
	d[LKL_SYSPROF_IMPORT] = lkl_sysprof_span(step[1], step[2]);
	d[LKL_SYSPROF_PREBODY] = lkl_sysprof_span(step[2], step[3]);
	d[LKL_SYSPROF_BODY] = lkl_sysprof_span(step[3], step[4]);
	d[LKL_SYSPROF_EXPORT] = lkl_sysprof_span(step[4], step[5]);
	d[LKL_SYSPROF_UNBIND] = 0;
	d[LKL_SYSPROF_RELEASE] = 0;
	d[LKL_SYSPROF_BIND_SW] = lkl_sysprof_span(pending->sw0, pending->sw1);
	d[LKL_SYSPROF_BIND_POST] = lkl_sysprof_span(pending->sw1, step[1]);
	d[LKL_SYSPROF_PRE_GET] = lkl_sysprof_span(step[0], pending->got);
	d[LKL_SYSPROF_PRE_BEGIN] = lkl_sysprof_span(pending->got, pending->sw0);
	d[LKL_SYSPROF_REL_PARK] = 0;
	d[LKL_SYSPROF_REL_PUT] = 0;
	r = &rows[lkl_sysprof_row_of(nr)];
	r->n++;
	for (i = 0; i < LKL_SYSPROF_STAGES; i++)
		r->cyc[i] += d[i];
	pending->partial = d[LKL_SYSPROF_BIND] + d[LKL_SYSPROF_IMPORT] + d[LKL_SYSPROF_PREBODY] + d[LKL_SYSPROF_EXPORT];
	pending->nr = (u32)lkl_sysprof_row_of(nr);
	return 1;
}

/* After the lease release: the stages that were not known under the lease, kept for the next hold.  pending->parked was stamped between the park and the lease put. */
static inline void lkl_sysprof_released(struct lkl_sysprof_pending *pending, u64 export_done, u64 release_begins, u64 returned)
{
	pending->unbind = lkl_sysprof_span(export_done, release_begins);
	pending->release = lkl_sysprof_span(release_begins, returned);
	pending->rel_park = lkl_sysprof_span(release_begins, pending->parked);
	pending->rel_put = lkl_sysprof_span(pending->parked, returned);
	pending->valid = 1;
}

/* Add @src into @dst (the tokens' tables into one snapshot). */
static inline void lkl_sysprof_sum(struct lkl_sysprof_row *dst, const struct lkl_sysprof_row *src)
{
	unsigned int i;

	dst->n += src->n;
	for (i = 0; i < LKL_SYSPROF_STAGES; i++)
		dst->cyc[i] += src->cyc[i];
	if (src->max > dst->max)
		dst->max = src->max;
	for (i = 0; i < LKL_SYSPROF_HIST; i++)
		dst->hist[i] += src->hist[i];
}

#endif /* _ASM_LKL_SYSPROF_H */
