/*
 * diag_log.h - the -EIO diagnostics of the external-user entry path (entry.c lkl_ext_finish_user / lkl_ext_user_syscall), recorded instead of printed.
 *
 * They used to pr_emerg() from inside the entry frame: two of the four sites run with the CPU lease HELD (AGENTS.md: no printing from paths that
 * hold the lease; a console/ring write that blocks or recurses there stalls the one lease every guest thread needs), the other two run on the
 * endpoint's LKL entry stack with the lease NOT held (no Linux state may be touched at all: no pid lookup, no workqueue).  So:
 *
 *   every stage      a counter (atomic, lock-free, callable without the lease), reported in SNAPSHOT ext-user (entry_diag_count[]);
 *   stages whose caller holds the lease (POST_SYSCALL, EXIT_TO_USER): additionally one record (pid, syscall nr, syscall result, action) pushed into a
 *                    small fixed ring under a raw spinlock and a work item prints the original text later (process context, outside the hold),
 *                    printk_ratelimit()ed; a full ring drops the NEWEST record (counted in `drops`).
 *   stages without the lease (SYSCALL_BEGIN, SYSCALL_RESULT): the counter only, plus the syscall number / result of the LAST event in two atomics.
 *
 * This header is compiled by tests/diag_log_host.c against stubs, so it may use only u32/u64/s64, memcpy, and the LKL_DIAG_PRINTK macro.
 */
#ifndef LKL_EXT_USER_DIAG_LOG_H
#define LKL_EXT_USER_DIAG_LOG_H

#define LKL_DIAG_STAGE_POST_SYSCALL	0u	/* lkl_ext_finish_user: lkl_ext_user_post_syscall() returned -EIO (lease held) */
#define LKL_DIAG_STAGE_EXIT_TO_USER	1u	/* lkl_ext_finish_user: lkl_ext_user_exit_to_user() returned -EIO (lease held) */
#define LKL_DIAG_STAGE_SYSCALL_BEGIN	2u	/* lkl_ext_user_syscall: lkl_ext_user_begin_acct() returned -EIO (lease NOT held) */
#define LKL_DIAG_STAGE_SYSCALL_RESULT	3u	/* lkl_ext_user_syscall: the body returned -EIO, lease already released */
#define LKL_DIAG_STAGES			4u
#define LKL_DIAG_SLOTS			16u	/* power of two */

struct lkl_diag_rec {
	u64 syscall;
	s64 result, action;
	u32 pid, stage;
};

struct lkl_diag_ring {
	struct lkl_diag_rec rec[LKL_DIAG_SLOTS];
	u32 head, tail;					/* free-running; head - tail = occupied */
	u64 recorded, drops, suppressed;
};

/* Under the ring lock.  1 = stored, 0 = full (counted in drops; the newest record is the one lost). */
static inline int lkl_diag_ring_push(struct lkl_diag_ring *r, const struct lkl_diag_rec *rec)
{
	if (r->head - r->tail >= LKL_DIAG_SLOTS) {
		__atomic_store_n(&r->drops, r->drops + 1, __ATOMIC_RELAXED);	/* under the ring lock: one writer; the SNAPSHOT readers load these words lock-free */
		return 0;
	}
	r->rec[r->head & (LKL_DIAG_SLOTS - 1u)] = *rec;
	r->head++;
	__atomic_store_n(&r->recorded, r->recorded + 1, __ATOMIC_RELAXED);
	return 1;
}

/* Under the ring lock.  1 = *out filled (oldest first), 0 = empty. */
static inline int lkl_diag_ring_pop(struct lkl_diag_ring *r, struct lkl_diag_rec *out)
{
	if (r->head == r->tail)
		return 0;
	*out = r->rec[r->tail & (LKL_DIAG_SLOTS - 1u)];
	r->tail++;
	return 1;
}

/* The original pr_emerg() lines of entry.c, verbatim. */
static inline void lkl_diag_rec_emit(const struct lkl_diag_rec *rec)
{
	if (rec->stage == LKL_DIAG_STAGE_POST_SYSCALL)
		LKL_DIAG_PRINTK("ext_user_diag stage=finish_post_syscall pid=%d syscall=%lu syscall_result=%ld action=%ld\n",
				(int)rec->pid, (unsigned long)rec->syscall, (long)rec->result, (long)rec->action);
	else if (rec->stage == LKL_DIAG_STAGE_EXIT_TO_USER)
		LKL_DIAG_PRINTK("ext_user_diag stage=finish_exit_to_user pid=%d syscall=%lu syscall_result=%ld error=%d\n",
				(int)rec->pid, (unsigned long)rec->syscall, (long)rec->result, (int)rec->action);
}

#endif /* LKL_EXT_USER_DIAG_LOG_H */
