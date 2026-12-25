/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Synchronous native projection.
 *
 * Lock/lifetime contract:
 * - Under SMP, the token does not serialize other Linux CPUs.
 * - Notifier START revokes native entries before Linux takes the PTL and
 *   shares, replaces or frees a frame. Shootdown completion is synchronous.
 * - PTE hooks never call the host or allocate. They queue exact downgrades;
 *   notifier END, PTL-unlock queue-pressure and mmu_gather boundaries drain
 *   them before frame reuse. flush_tlb_* itself may run under PTL.
 * - Reclaim and migration unmap a batch of pages with only those queued
 *   revocations, and try_to_unmap_flush() drains each mm once, before the
 *   first of the pages is written out, copied or freed (rmap.c).
 * - A fault pins its projector under RCU, reads revoke_seq then the strict
 *   gate, samples the PTE under PTL and retains a page reference. The core
 *   compares the sequence of the address (its 2 MiB block's) under the
 *   vmproj lock before installing. Revokes take that same vmproj lock; a
 *   stale sample cannot survive its synchronous drain. After three stale
 *   attempts the old projection_lock protocol handles the install.
 * - SMP uaccess holds mmap_lock and the final PTL through each chunk. No
 *   TLB/PTE hook waits for a copier, and no copier needs projection_lock
 *   while it holds PTL.
 * - Every opaque is one vmspace. MAP targets the faulting thread group;
 *   revocation and release visit all vmspaces, including CLONE_VM children.
 * Projectors are released at the start of exit_mmap, before notifier release.
 */
#include <linux/atomic.h>
#include <linux/dcache.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#ifdef CONFIG_LKL_EXT_USER_THP
#include <linux/huge_mm.h>
#endif
#include <linux/mmu_notifier.h>
#include <linux/mutex.h>
#include <linux/oom.h>
#include <linux/pagemap.h>
#include <linux/pgtable.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/userfaultfd_k.h>
#include <linux/vmstat.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#ifdef CONFIG_LKL_SMP
#include <linux/wait.h>
#endif
#include <asm/cpu.h>
#include <asm/ext_user.h>
#include <asm/ext_user_mm.h>
#ifdef CONFIG_LKL_SMP
#include <asm/external_tasks.h>
#endif
#include <asm/page.h>
#include <asm/tlb.h>
#include "ldt.h"
#include "inval_ranges.h"

/* Entry helpers share the CPU lease with entry.c. */
int lkl_ext_user_begin_cpu_held(struct lkl_external_task *task);
void lkl_ext_user_end_cpu_held(struct lkl_external_task *task);
long lkl_ext_user_resume_in_hold(struct lkl_external_task *handle, struct lkl_ext_user_regs *regs);

#define LKL_KERNEL_PENDING_OPS 1024U
#define LKL_KERNEL_PROJECT_CHUNK 128U
/* A fault looks through this many queued revocations for its own address; with more it drains them all. */
#define LKL_KERNEL_PENDING_SCAN 128U
/* A revocation makes only the installs under way in its own 2 MiB blocks sample again (addresses share a sequence every 128 MiB). */
#define LKL_KERNEL_REVOKE_SEQS 64U

struct lkl_kernel_projector {
	/* Walked on every fault under RCU (link, tgid, detached): written only at attach and detach. */
	struct list_head link;
	void *opaque;
	pid_t tgid;
#ifdef CONFIG_LKL_SMP
	bool detached;
	wait_queue_head_t idle;
	struct rcu_head rcu;
#endif
#ifdef CONFIG_LKL_EXT_USER_THP
	bool map2m_capable;
#endif
#ifdef CONFIG_LKL_SMP
	/* Incremented and decremented by every faulting CPU: on its own line so those writes do not invalidate the read-mostly fields above (the struct size is a multiple of the line). */
	atomic_t busy ____cacheline_aligned_in_smp;
#endif
};

/*
 * Fields are grouped by WRITER, one cache line group each, because every fault reads most of them without a lock (lkl_kernel_project_checked_page):
 *   read-mostly  set at init / attach / detach / exit; nothing on the fault, queue or flush paths writes here
 *   producer     PTL producers (lkl_kernel_queue) and the drain's swap, under pending_lock
 *   flush        the projection_lock holder
 *   generation   every PTE update that changes a present entry (lkl_ext_user_pte_update and friends)
 * so a queued revocation, a flush and a PTE install no longer bounce the line the lookup leg reads `dying`, `projectors` and `id` from.
 */
struct lkl_ext_mm {
	struct list_head projectors;
	struct list_head all_mms;
	struct mm_struct *mm;
	struct mmu_notifier *notifier;
	struct lkl_ext_user_projection *pending;
	u64 id;
	bool dying;
#ifdef CONFIG_LKL_EXT_USER_THP
	/* All native endpoints sharing an mm must understand a leaf MAP. */
	bool native_2m_capable;
#endif
#ifdef CONFIG_LKL_SMP
	spinlock_t pending_lock ____cacheline_aligned_in_smp;	/* PTL -> pending_lock; projection_lock -> pending_lock */
	u32 pending_offset;	/* swap the producer and consumer halves at drain */
#endif
	u32 pending_count;
	bool revoke_all;
#ifdef CONFIG_LKL_SMP
	/* Plain aligned words shared with the core, one per 2 MiB block of
	 * addresses (lkl_kernel_revoke_seq): the increment precedes queue
	 * publication, and the core compares under the vmproj lock. */
	u64 revoke_seq[LKL_KERNEL_REVOKE_SEQS];
#endif
	struct mutex projection_lock ____cacheline_aligned_in_smp;
#ifdef CONFIG_LKL_EXT_USER_STATS
	u64 projection_started, projection_wait;
	pid_t projection_pid;
	unsigned int projection_stage;
#endif
#ifdef CONFIG_LKL_SMP
	bool draining;	/* a drain, or the release of a projector, has not finished with the native side */
	wait_queue_head_t invalidate_wait;
	struct lkl_inval_ranges inval ____cacheline_aligned_in_smp;	/* changed under projection_lock */
#endif
	atomic64_t uaccess_generation ____cacheline_aligned_in_smp;
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
	/* Addresses of the last successful native installs; projection_lock held. */
	u64 audit_installs[64];
	u32 audit_head;
	u32 audit_count;
#endif
};

struct lkl_kernel_notifier {
	struct mmu_notifier notifier;
};

static LIST_HEAD(lkl_kernel_mms);
#ifdef CONFIG_LKL_SMP
static DEFINE_SPINLOCK(lkl_kernel_mms_lock);
#endif
static atomic64_t lkl_kernel_next_mm_id = ATOMIC64_INIT(0);
static const struct lkl_ext_user_projection_ops *lkl_kernel_projection_ops;
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
static atomic64_t lkl_proj_audit_unsupported = ATOMIC64_INIT(0);
#endif
static struct lkl_ext_user_inval_profile lkl_kernel_inval_profile;

/* Snapshots are not transactional. Keep ordinary updates on UP. */
static inline void lkl_mm_profile_add(u64 *counter, u64 delta)
{
#ifdef CONFIG_LKL_SMP
	__atomic_fetch_add(counter, delta, __ATOMIC_RELAXED);
#else
	*counter += delta;
#endif
}

static inline u64 lkl_mm_profile_read(const u64 *counter)
{
#ifdef CONFIG_LKL_SMP
	return __atomic_load_n(counter, __ATOMIC_RELAXED);
#else
	return *counter;
#endif
}
#ifdef CONFIG_LKL_EXT_USER_THP
static atomic_long_t lkl_kernel_map2m_capable_attaches;
#endif

/* The native caller may have released its lease and cleared current.
 * Only a holder writes a token-local slot; detached callers use atomic overflow.
 */
static unsigned int lkl_mm_stats_slot(void)
{
#ifdef CONFIG_LKL_SMP
	struct thread_info *ti;

	if (!lkl_smp_ops.version)
		return NR_CPUS;
	ti = current_thread_info();
	if (!ti || !lkl_cpu_held_by_self() || READ_ONCE(ti->cpu) >= nr_cpu_ids)
		return NR_CPUS;
	return READ_ONCE(ti->cpu);
#else
	return 0;
#endif
}

#if defined(LKL_MM_DIAG) && LKL_MM_DIAG
static struct lkl_mm_diag_cpu {
	u64 fork_starts, fork_unmap_ops, fork_unmap_slots;
	u64 fork_protect_ops, fork_protect_slots;
	u64 projection_only_faults, strict_starts, relaxed_starts, busy_waits;
	u64 stale_retries, slow_installs;
} ____cacheline_aligned_in_smp lkl_mm_diag[NR_CPUS + 1];
#define LKL_DIAG_ADD(field, delta) do {				\
	unsigned int slot = lkl_mm_stats_slot();			\
	u64 *counter = &lkl_mm_diag[slot].field;			\
	if (slot == NR_CPUS)					\
		__atomic_fetch_add(counter, (delta), __ATOMIC_RELAXED);	\
	else							\
		*counter += (delta);				\
} while (0)
#endif

#include "mm_projection.inc"
