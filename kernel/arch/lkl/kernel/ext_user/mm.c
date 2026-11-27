/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Synchronous native projection.
 *
 * Lock/lifetime contract:
 * - The CPU lease serializes Linux execution, not native user CPUs.
 * - Notifier START revokes native entries before Linux takes the PTL and
 *   shares, replaces or frees a frame. Shootdown completion is synchronous.
 * - PTE hooks never call the host or allocate. They queue exact downgrades;
 *   notifier END, PTL-unlock queue-pressure and mmu_gather boundaries drain
 *   them before frame reuse. flush_tlb_* itself may run under PTL.
 * - The projection mutex is acquired before sampling a Linux PTE. The PTL
 *   is dropped before any host call. Host callbacks retain the CPU lease
 *   and must not re-enter Linux, so the sampled PTE cannot change between
 *   that unlock and installation. A page reference covers the host call.
 * - Every opaque is one vmspace. MAP targets the faulting thread group;
 *   revocation and release visit all vmspaces, including CLONE_VM children.
 * Ordinary notifier release precedes exit_mmap.
 */
#include <linux/atomic.h>
#include <linux/dcache.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/mm.h>
#ifdef CONFIG_LKL_EXT_USER_THP
#include <linux/huge_mm.h>
#endif
#include <linux/mmu_notifier.h>
#include <linux/mutex.h>
#include <linux/oom.h>
#include <linux/pagemap.h>
#include <linux/pgtable.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/userfaultfd_k.h>
#include <linux/vmstat.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <asm/cpu.h>
#include <asm/ext_user.h>
#include <asm/ext_user_mm.h>
#include <asm/page.h>
#include <asm/tlb.h>
#ifdef CONFIG_LKL_EXT_USER_QUARTET
#include <asm/lkl_quartet.h>
#endif
#include "ldt.h"

/* Entry helpers share the CPU lease with entry.c. */
int lkl_ext_user_begin_cpu_held(struct lkl_external_task *task);
void lkl_ext_user_end_cpu_held(struct lkl_external_task *task);
long lkl_ext_user_resume_in_hold(struct lkl_external_task *handle, struct lkl_ext_user_regs *regs);

#define LKL_KERNEL_PENDING_OPS 1024U
#define LKL_KERNEL_PROJECT_CHUNK 128U

struct lkl_kernel_projector {
	struct list_head link;
	void *opaque;
	pid_t tgid;
#ifdef CONFIG_LKL_EXT_USER_THP
	bool map2m_capable;
#endif
};

struct lkl_ext_mm {
	struct mutex projection_lock;
#ifdef CONFIG_LKL_EXT_USER_QUARTET
	struct mutex quartet_lock;
#endif
	struct list_head projectors;
	struct list_head all_mms;
	struct mm_struct *mm;
	struct mmu_notifier *notifier;
	struct lkl_ext_user_projection *pending;
	u32 pending_count;
	bool revoke_all;
	bool dying;
#ifdef CONFIG_LKL_EXT_USER_THP
	/* All native endpoints sharing an mm must understand a leaf MAP. */
	bool native_2m_capable;
#endif
	u64 id;
	atomic64_t uaccess_generation;
};

struct lkl_kernel_notifier {
	struct mmu_notifier notifier;
};

static LIST_HEAD(lkl_kernel_mms);
static atomic64_t lkl_kernel_next_mm_id = ATOMIC64_INIT(0);
static const struct lkl_ext_user_projection_ops *lkl_kernel_projection_ops;
static struct lkl_ext_user_inval_profile lkl_kernel_inval_profile;
#ifdef CONFIG_LKL_EXT_USER_THP
static atomic_long_t lkl_kernel_map2m_capable_attaches;
#endif

#include "mm_projection.inc"
