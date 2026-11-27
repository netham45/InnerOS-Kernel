// SPDX-License-Identifier: GPL-2.0
/*
 * futex_fast.c - the Linux half of the core's lease-free private FUTEX_WAKE (docs/PS5_FUTEX_WAKE_FAST.md).
 *
 * lkl_futex_waiters_zero(mm, uaddr): true when the hash bucket of the PRIVATE futex (mm, uaddr) has no waiter queued.  It takes no lock and does not need the CPU lease: it reads the bucket
 * counter, which kernel/futex/futex.h maintains for LKL (futex_hb_waiters_inc / _dec under the lease, with a full barrier after the increment).  The caller (core, the waker's own endpoint
 * thread) issues its own full barrier between the user store of the futex word and this read: Dekker with the waiter's [increment; barrier; read of the futex word], so a waiter that queues
 * concurrently either sees the waker's store (and does not sleep) or is seen here (and the call returns false: the ordinary entry then does the wake under the lease).
 */
#include <linux/kernel.h>
#include <linux/mm_types.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include "../../../kernel/futex/futex.h"

bool lkl_futex_waiters_zero(struct mm_struct *mm, unsigned long uaddr)
{
	union futex_key key = FUTEX_KEY_INIT;
	struct futex_hash_bucket *hb;

	key.both.offset = uaddr % PAGE_SIZE;
	key.private.mm = mm;
	key.private.address = uaddr - key.both.offset;
	hb = futex_hash(&key);
	return READ_ONCE(hb->waiters.counter) == 0;
}
