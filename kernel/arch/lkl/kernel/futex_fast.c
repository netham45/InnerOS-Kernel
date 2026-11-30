// SPDX-License-Identifier: GPL-2.0
/* Token-free side of private futex wake; share Linux's key and bucket lookup. */
#include <linux/kernel.h>
#include <linux/mm_types.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include "../../../kernel/futex/futex.h"

bool lkl_futex_waiters_zero(struct mm_struct *mm, unsigned long uaddr)
{
	union futex_key key;
	struct futex_hash_bucket *hb;

	futex_private_key(&key, mm, uaddr);
	hb = futex_hash(&key);
#ifdef CONFIG_SMP
	return !futex_hb_waiters_pending(hb);	/* includes (B) */
#else
	/* smp_mb() is only a compiler barrier on LKL UP. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);	/* (B) against the Linux waiter */
	return READ_ONCE(hb->waiters.counter) == 0;
#endif
}
