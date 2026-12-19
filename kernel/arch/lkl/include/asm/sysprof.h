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
 *   BIND     lease held -> the Linux task is current (switch_to_host_task: path 0 nothing, path 1 a scheduler round trip)
 *   IMPORT   registers / xstate / fs-gs / LDT into the Linux task
 *   PREBODY  ptrace / seccomp / audit / entry work up to the syscall body
 *   BODY     the Linux syscall handler (includes any sleep inside it)
 *   EXPORT   signals, xstate and registers back out, uaccess resets
 *   UNBIND   export done -> the lease release begins (commit, sclat, stamps)
 *   RELEASE  release begins -> the entry has returned from lkl_ext_user_end_acct (park, lease put, unlend)
 * UNBIND and RELEASE are only known after the lease is released, so a hold leaves them in its handle and the same task's next hold adds them to the row of the call they belong to.
 * `transport` = BIND + IMPORT + PREBODY + EXPORT (the part the original per-stage means of `ps5: steps` covered) and is what the histogram and the ranking use.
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
#define LKL_SYSPROF_STAGES 8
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
	u64 unbind, release;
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

/* The deferred stages of the previous hold of this task, now that the lease is held again. */
static inline void lkl_sysprof_add_pending(struct lkl_sysprof_row *rows, struct lkl_sysprof_pending *p)
{
	if (p->valid) {
		struct lkl_sysprof_row *r = &rows[lkl_sysprof_row_of(p->nr)];

		r->cyc[LKL_SYSPROF_UNBIND] += p->unbind;
		r->cyc[LKL_SYSPROF_RELEASE] += p->release;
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
	u64 d[LKL_SYSPROF_STAGES], transport;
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
	transport = d[LKL_SYSPROF_BIND] + d[LKL_SYSPROF_IMPORT] + d[LKL_SYSPROF_PREBODY] + d[LKL_SYSPROF_EXPORT];
	r = &rows[lkl_sysprof_row_of(nr)];
	r->n++;
	for (i = 0; i < LKL_SYSPROF_STAGES; i++)
		r->cyc[i] += d[i];
	if (transport > r->max)
		r->max = transport;
	r->hist[lkl_sysprof_bucket(transport)]++;
	pending->nr = (u32)lkl_sysprof_row_of(nr);
	return 1;
}

/* After the lease release: the two stages that were not known under the lease, kept for the next hold. */
static inline void lkl_sysprof_released(struct lkl_sysprof_pending *pending, u64 export_done, u64 release_begins, u64 returned)
{
	pending->unbind = lkl_sysprof_span(export_done, release_begins);
	pending->release = lkl_sysprof_span(release_begins, returned);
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
