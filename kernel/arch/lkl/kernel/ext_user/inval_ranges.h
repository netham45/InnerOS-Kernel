/* SPDX-License-Identifier: GPL-2.0 */
/*
 * inval_ranges.h - the address ranges of one mm whose MMU notifier START ran and whose END has not (included by mm.c; tests/ext_user_inval_host.c compiles THIS file
 * against stand-ins, so it may use only the names the test provides: READ_ONCE, WRITE_ONCE, smp_load_acquire, smp_store_release, __ffs, ffz, u32).
 *
 * A native mapping must not be installed while its own address is being invalidated.  A fault used to wait until the mm had no invalidation at all, and while the game's
 * pages are swapped out there is always one: reclaim unmaps page after page from several CPUs, so its threads waited for seconds on addresses nobody was touching.
 *
 * begin and end run under projection_lock.  A reader without it loads revoke_seq (acquire) first; each begin is followed by a release increment of its addresses' revoke_seq, so either the
 * reader sees the range here or its install is refused by the sequence.  That also covers a slot reused while it is being read.  end's release pairs with the reader's
 * acquire: a reader that no longer sees a range sees the page table as that invalidation left it.
 */
#ifndef LKL_EXT_USER_INVAL_RANGES_H
#define LKL_EXT_USER_INVAL_RANGES_H

#define LKL_INVAL_SLOTS 32U

struct lkl_inval_ranges {
	u32 used;		/* bit n: slot[n] is under way */
	unsigned int wide;	/* invalidations that found every slot taken: any address may be theirs */
	struct {
		unsigned long start, end;
	} slot[LKL_INVAL_SLOTS];
};

static inline void lkl_inval_begin(struct lkl_inval_ranges *r, unsigned long start, unsigned long end)
{
	unsigned int n;

	if (r->used == ~0U) {
		WRITE_ONCE(r->wide, r->wide + 1);
		return;
	}
	n = ffz(r->used);
	WRITE_ONCE(r->slot[n].start, start);
	WRITE_ONCE(r->slot[n].end, end);
	smp_store_release(&r->used, r->used | 1U << n);
}

/* The range of a begin.  Two equal ranges are the same to every reader, whichever of them has the slot. */
static inline void lkl_inval_end(struct lkl_inval_ranges *r, unsigned long start, unsigned long end)
{
	u32 left;

	for (left = r->used; left; left &= left - 1) {
		const unsigned int n = __ffs(left);

		if (r->slot[n].start == start && r->slot[n].end == end) {
			smp_store_release(&r->used, r->used & ~(1U << n));
			return;
		}
	}
	smp_store_release(&r->wide, r->wide - 1);
}

/* Is any of [start, end) being invalidated? */
static inline bool lkl_inval_overlaps(const struct lkl_inval_ranges *r, unsigned long start, unsigned long end)
{
	u32 left;

	if (smp_load_acquire(&r->wide))
		return true;
	for (left = smp_load_acquire(&r->used); left; left &= left - 1) {
		const unsigned int n = __ffs(left);

		if (READ_ONCE(r->slot[n].start) < end && start < READ_ONCE(r->slot[n].end))
			return true;
	}
	return false;
}

#endif
