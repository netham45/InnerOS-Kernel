/*
 * fault_log.h - the deferred "segfault at ..." report (x86 show_signal_msg() / show_signal()) of an external-user task.
 *
 * Why not printk in the fault path: lkl_ext_user_set_sync_fault() runs inside the task's fault service with the CPU lease held and often with
 * mmap_lock held; AGENTS.md forbids printing from mm/fault paths (the STAGEJ3 wedge class: a console/ring write that blocks or recurses there
 * stalls the one lease every guest thread needs).  The fault path therefore only RECORDS the event, into a small fixed ring, and a work item
 * (a kernel worker: process context, no mm lock, no lease-hold accounting of the faulting task) formats and prints the same x86-format lines.
 *
 *   record (fault path, task context):  checks show_unhandled_signals / unhandled_signal(); copies comm, pid, address, ip, sp, error, trap,
 *     the VMA's file name and range (mmap_read_trylock, never blocks; no VMA info if the lock is busy) and the 32 code bytes around ip
 *     (copy_from_user_nofault); pushes under a raw spinlock; queues the work.  No printk, no allocation, no sleeping.
 *   emit (work item): pops every record, applies printk_ratelimit() (the x86 behaviour), prints.  A record that is ratelimited is dropped
 *     (counted as `suppressed`).
 *   overflow: a full ring drops the NEWEST record and counts it in `drops`; recorded/drops/suppressed are in the ext-user snapshot
 *     (SNAPSHOT ext-user: fault_log_*), so a lost report is visible without a dump.
 *
 * This header is included by signal.c and compiled by tests/fault_log_host.c against stubs, so it may use only: u8/u32/u64, memcpy, strscpy,
 * the LKL_FAULT_PRINTK / LKL_FAULT_PRINTK_CONT / LKL_FAULT_EMERG / LKL_FAULT_INFO / LKL_FAULT_ERR macros the includer defines, and the lock macros LKL_FAULT_LOCK/UNLOCK(flags).
 */
#ifndef LKL_EXT_USER_FAULT_LOG_H
#define LKL_EXT_USER_FAULT_LOG_H

#define LKL_FAULT_LOG_SLOTS	16u			/* power of two */
#define LKL_FAULT_LOG_NAME	32u			/* VMA file basename kept (x86 prints the basename of the path too) */
#define LKL_FAULT_LOG_CODE	32u			/* bytes at ip - 16, as x86 show_opcodes() with its default */
#define LKL_FAULT_F_SEGV	0x1u			/* trap 14 (page fault): "segfault at"; else "traps:" */
#define LKL_FAULT_F_VMA		0x2u			/* vma_start/vma_len/vma_name valid */
#define LKL_FAULT_F_CODE	0x4u			/* code[] valid (else "Unable to access opcode bytes") */
#define LKL_FAULT_F_INIT	0x8u			/* pid 1: KERN_EMERG as x86 does */
#define LKL_FAULT_F_MAPREF	0x10u			/* a projection MAP the core refused (mm_fault.inc): error in `error`, prot in `trap`, address in `address` */
#define LKL_FAULT_F_SIGBUS	0x20u			/* a SIGBUS delivered by the quartet projection or by Linux (mm_fault.inc): cause in `error`, rehome-refusal reason in `trap`, its vm_flags in `ip`, its pfn in `sp` */

struct lkl_fault_rec {
	u64 address, ip, sp, vma_start, vma_len;
	u32 pid, error, trap, flags;
	char comm[16];
	char vma_name[LKL_FAULT_LOG_NAME];
	u8 code[LKL_FAULT_LOG_CODE];
};

struct lkl_fault_ring {
	struct lkl_fault_rec rec[LKL_FAULT_LOG_SLOTS];
	u32 head, tail;					/* free-running; head - tail = occupied */
	u64 recorded, drops, suppressed;
};

/* Under the ring lock.  1 = stored, 0 = full (counted in drops; the newest record is the one lost). */
static inline int lkl_fault_ring_push(struct lkl_fault_ring *r, const struct lkl_fault_rec *rec)
{
	if (r->head - r->tail >= LKL_FAULT_LOG_SLOTS) {
		__atomic_store_n(&r->drops, r->drops + 1, __ATOMIC_RELAXED);	/* under the ring lock: one writer; the SNAPSHOT readers load these words lock-free */
		return 0;
	}
	r->rec[r->head & (LKL_FAULT_LOG_SLOTS - 1u)] = *rec;
	r->head++;
	__atomic_store_n(&r->recorded, r->recorded + 1, __ATOMIC_RELAXED);
	return 1;
}

/* Under the ring lock.  1 = *out filled (oldest first), 0 = empty. */
static inline int lkl_fault_ring_pop(struct lkl_fault_ring *r, struct lkl_fault_rec *out)
{
	if (r->head == r->tail)
		return 0;
	*out = r->rec[r->tail & (LKL_FAULT_LOG_SLOTS - 1u)];
	r->tail++;
	return 1;
}

/* The x86 lines (arch/x86/mm/fault.c show_signal_msg, arch/x86/kernel/traps.c show_signal, print_vma_addr, show_opcodes). */
static inline void lkl_fault_rec_emit(const struct lkl_fault_rec *rec)
{
	const char *lvl = (rec->flags & LKL_FAULT_F_INIT) ? LKL_FAULT_EMERG : LKL_FAULT_INFO;

	if (rec->flags & LKL_FAULT_F_MAPREF) {
		LKL_FAULT_PRINTK("%sLKL projection MAP refused: error %d prot %#x addr %#llx pid %d\n", LKL_FAULT_ERR, (int)rec->error, rec->trap,
				 (unsigned long long)rec->address, (int)rec->pid);
		return;
	}

	if (rec->flags & LKL_FAULT_F_SIGBUS) {
		/* a process that handles SIGBUS itself (Xorg) leaves no kernel line otherwise: this names the cause (errno, or 0x10000|VM_FAULT_* for Linux's own) and the last rehome refusal */
		LKL_FAULT_PRINTK("%sLKL SIGBUS: %s[%d] addr %#llx cause %d refusal why %u vm_flags %#llx pfn %#llx\n", LKL_FAULT_ERR, rec->comm, (int)rec->pid,
				 (unsigned long long)rec->address, (int)rec->error, rec->trap, (unsigned long long)rec->ip, (unsigned long long)rec->sp);
		return;
	}
	if (rec->flags & LKL_FAULT_F_SEGV)
		LKL_FAULT_PRINTK("%s%s[%d]: segfault at %llx ip %px sp %px error %x", lvl, rec->comm, (int)rec->pid,
				 (unsigned long long)rec->address, (void *)(unsigned long)rec->ip, (void *)(unsigned long)rec->sp, rec->error);
	else
		LKL_FAULT_PRINTK("%straps: %s[%d] trap %u ip:%lx sp:%lx error:%x", lvl, rec->comm, (int)rec->pid, rec->trap,
				 (unsigned long)rec->ip, (unsigned long)rec->sp, rec->error);
	if (rec->flags & LKL_FAULT_F_VMA)
		LKL_FAULT_PRINTK_CONT(" in %s[%lx+%lx]", rec->vma_name, (unsigned long)rec->vma_start, (unsigned long)rec->vma_len);
	LKL_FAULT_PRINTK_CONT("\n");
	if (rec->flags & LKL_FAULT_F_CODE)
		LKL_FAULT_PRINTK("%sCode: %*ph\n", lvl, (int)LKL_FAULT_LOG_CODE, rec->code);
	else
		LKL_FAULT_PRINTK("%sCode: Unable to access opcode bytes at %px.\n", lvl, (void *)(unsigned long)(rec->ip - 16));
}

#endif /* LKL_EXT_USER_FAULT_LOG_H */
