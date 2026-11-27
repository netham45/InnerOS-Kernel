/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_LKL_STACKWALK_H
#define _ASM_LKL_STACKWALK_H

/*
 * Bounded frame-pointer walk (shared by arch/lkl/kernel/stacktrace.c and the host test tests/core_stackwalk_host.c; no kernel headers needed).
 *
 * Every Linux context of this port runs on a private core-allocated stack window; the outermost frames chain into the native host thread's frames or into
 * garbage.  Dereferencing an out-of-window frame pointer is a kernel-mode access to unmapped KVA in a NOFAULT map entry, which the FreeBSD host answers with a
 * PANIC (pcb_onfault cannot catch it).  So a frame is dereferenced only when it is 8-byte aligned and lies completely inside [lo, hi), and the chain must
 * ascend strictly.  visit() returns non-zero to stop.  Returns the number of frames visited.
 */
struct lkl_stack_frame {
	struct lkl_stack_frame *next_frame;
	unsigned long return_address;
};

/*
 * The window a walk may touch.  [base, base + size) is what host_ops->thread_stack() publishes for the running context: the private stack of an endpoint / vector
 * frame (core/vec/vec_dispatch.c lkl_host_stack_set), or - when none is registered - the host thread's own kernel stack (core/host/host_thread.c, td_kstack).
 * It is trusted only when the current frame lies inside it (a stale or wrong window is ignored); otherwise the walk is confined to the page of the
 * current frame, which is mapped by construction.  A window never extends past `base + size` and the walk never leaves the window.
 */
static inline void lkl_stack_window(unsigned long frame, unsigned long base, unsigned long size,
				    unsigned long *lo, unsigned long *hi)
{
	if (base && size && frame >= base && frame - base < size && size <= (1ul << 24)) {
		*lo = base;
		*hi = base + size;
	} else {
		*lo = frame;
		*hi = (frame | 4095ul) + 1;
	}
}

static inline int lkl_stack_walk(unsigned long fp, unsigned long lo, unsigned long hi,
				 int (*visit)(void *ctx, unsigned long ret), void *ctx)
{
	int n = 0;

	while (fp && !(fp & (sizeof(long) - 1)) && fp >= lo && fp < hi &&
	       hi - fp >= sizeof(struct lkl_stack_frame)) {
		const struct lkl_stack_frame *f = (const struct lkl_stack_frame *)fp;
		unsigned long next = (unsigned long)f->next_frame;

		if (visit(ctx, f->return_address))
			break;
		n++;
		if (next <= fp)
			break;
		fp = next;
	}
	return n;
}

/*
 * The no-frame-pointer variant: scan the words from `start` up for values the caller recognises (kernel text addresses), confined to [lo, hi).  visit() returns
 * non-zero to stop.  Returns the number of words examined.  (The upstream scan runs "until the address is THREAD_SIZE-aligned", which only works for stacks
 * aligned that way; the private stack windows of this port are not.)
 */
static inline unsigned long lkl_stack_scan(unsigned long start, unsigned long lo, unsigned long hi,
					   int (*visit)(void *ctx, unsigned long word), void *ctx)
{
	unsigned long n = 0;

	start = (start + sizeof(long) - 1) & ~(sizeof(long) - 1);
	while (start >= lo && start < hi && hi - start >= sizeof(long)) {
		unsigned long w = *(const unsigned long *)start;

		start += sizeof(long);
		n++;
		if (visit(ctx, w))
			break;
	}
	return n;
}

#endif
