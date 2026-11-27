#ifndef LKL_IFACETEST_NATIVE_FAULT_H
#define LKL_IFACETEST_NATIVE_FAULT_H

/*
 * Test-only observer and failure seam for the production native tables
 * (kmod/lkl_loader/lkl_tables.c).
 *
 * The seam is compiled only when LKL_IFACETEST_NATIVE is defined, which the
 * test module alone does; lkl_loader.ko never references this file.  Each
 * site is a boundary INSIDE an adapter thunk, directly before the actual
 * native KPI executes.  Native success always delegates to the real KPI.  An
 * injected failure only withholds that delegation at that exact boundary and
 * makes the thunk return the ordinary error of its contract; it never
 * substitutes a success value and never replaces a whole import.
 *
 * Limits, stated once and never to be relaxed in test detail strings:
 *   - Neither a deadline nor SIGKILL cancels a native KPI that is already
 *     executing (uma M_WAITOK,
 *     vmspace_alloc, ...).  Cancellation is honoured only BEFORE a creating
 *     site enters the KPI.
 *   - A failure injected at IFACE_NSITE_PAGE_WAIT aborts the allocation
 *     before the pause with a real NULL return.  That is a labelled
 *     before-pause failure, not an interrupted sleep.
 *   - Release sites (PAGE_FREE, VM_MAP_REMOVE) never honour cancellation, so
 *     cancellation cannot leak.  Only an explicit plan entry defers them.
 *
 * Observers are keyed to a thread.  Counters are updated atomically; the plan
 * is immutable while armed.  Slots live in static storage, so a thunk running
 * in an unrelated thread can never dereference freed memory.  Untracked
 * threads see production behaviour.
 */

#include <sys/param.h>
#include <sys/systm.h>

struct iface_context;
struct thread;

enum iface_native_site {
	IFACE_NSITE_PAGE_ALLOC = 0,	/* each native contiguous allocation attempt */
	IFACE_NSITE_PAGE_RECLAIM,	/* before vm_page_reclaim_contig (both tiers) */
	IFACE_NSITE_PAGE_WAIT,		/* before the page-daemon wait (both tiers) */
	IFACE_NSITE_PAGE_FREE,		/* before the release loop of page_block_free */
	IFACE_NSITE_VM_MAP_INSERT,
	IFACE_NSITE_VM_MAP_REMOVE,
	IFACE_NSITE_VMSPACE_EXEC,
	IFACE_NSITE_FORK1,
	IFACE_NSITE_THREAD_ALLOC,	/* the table's thread_alloc entry only */
	IFACE_NSITE_KERN_THR_ALLOC,	/* the table's kern_thr_alloc entry only */
	IFACE_NSITE_COUNT
};

/*
 * fail_ordinal[s]: 1-based count of entries at site s at which injection
 * begins; 0 leaves the site observe-only.  fail_count[s]: consecutive entries
 * to fail (0 means 1).  fail_errno[s]: nonzero value the thunk reports; it is
 * an errno for fork1/vmspace_exec/kern_thr_alloc, a KERN_* code for
 * vm_map_insert/vm_map_remove, and only recorded for sites whose KPI returns
 * a pointer or void (page alloc/free, thread_alloc).
 */
struct iface_native_plan {
	unsigned int	fail_ordinal[IFACE_NSITE_COUNT];
	unsigned int	fail_count[IFACE_NSITE_COUNT];
	int		fail_errno[IFACE_NSITE_COUNT];
};

#define IFACE_NATIVE_REASON_NONE	0
#define IFACE_NATIVE_REASON_INJECTED	1
#define IFACE_NATIVE_REASON_CANCELLED	2

struct iface_native_report {
	unsigned int	enters[IFACE_NSITE_COUNT];	/* thunk reached the boundary */
	unsigned int	started[IFACE_NSITE_COUNT];	/* actual KPI invoked */
	unsigned int	completed[IFACE_NSITE_COUNT];	/* actual KPI returned */
	unsigned int	injected[IFACE_NSITE_COUNT];
	unsigned int	cancelled[IFACE_NSITE_COUNT];
	int		last_error[IFACE_NSITE_COUNT];	/* last value withheld by injection/cancel */
	unsigned int	last_reason[IFACE_NSITE_COUNT];
	long		last_result[IFACE_NSITE_COUNT];	/* last real KPI result (pointer/rc/bool) */
	u_long		pages_acquired;		/* pages in successful native allocations */
	u_long		pages_released;		/* pages released by completed frees */
	u_long		pages_wired_at_release;	/* of those, wired when the free began */
};

/*
 * Bind an observer to key (NULL means curthread).  The caller guarantees the
 * key thread is not inside a thunk while arming or finishing; ctx must stay
 * valid until finish and supplies cancellation.  EBUSY when the key already
 * has an observer or all slots are used; EINVAL for a malformed plan.
 * Typical use: arm and finish in the test's own child thread.  A supervisor
 * running a prepare callback may arm for its own curthread the same way.
 */
int iface_native_arm(struct iface_context *ctx, struct thread *key,
    const struct iface_native_plan *plan);

/* Unbind and copy the final report; ENOENT when key has no observer. */
int iface_native_finish(struct thread *key, struct iface_native_report *report);

/* Non-destructive copy for a key whose thunks are quiescent. */
int iface_native_snapshot(struct thread *key, struct iface_native_report *report);

void iface_native_report_add(struct iface_native_report *total,
    const struct iface_native_report *part);

/* Compact "site:enter/start/done/inj/cancel ..." text for result detail. */
void iface_native_report_format(const struct iface_native_report *report,
    char *buffer, size_t length);

/*
 * Thunk side (called from lkl_tables.c).  enter returns 0 to execute the
 * native KPI, otherwise the value the thunk must report instead; cancel_value
 * is that value for cancellation at sites which honour it, 0 where the thunk
 * has no representable cancellation.  done records the completed native call
 * with its result; for PAGE_ALLOC pages is the extent size on success, for
 * PAGE_FREE result is the number of pages wired when the release began.
 */
int iface_native_fault_enter(enum iface_native_site site, int cancel_value);
void iface_native_fault_done(enum iface_native_site site, long result,
    u_long pages);

/*
 * Entry for the native VM/page cases (iface_vm_cases.c). id is a
 * kimports.* or loader.* catalog id; returns ENOENT when the id is not one of
 * page_block_alloc, page_block_free, vm_page_reclaim_contig, pause,
 * vm_map_insert, vm_map_remove, vmspace_exec.  Called with
 * ctx->td == curthread in sleepable context and no locks; runs the case in an
 * owned isolation child through iface_isolation_run_retired and returns its
 * result after native reap. Never reports NOT_IMPLEMENTED: every owned id executes real native
 * calls.
 * iface_vm_case_handles(id) is nonzero for exactly the ids iface_vm_case_run
 * owns; the dispatcher may skip its own generic stage checkpoint for them
 * because each case checkpoints SETUP/FIXTURE/RUNNING/FINISH itself.
 */
int iface_vm_case_run(const char *id, struct iface_context *ctx);
int iface_vm_case_handles(const char *id);

#endif
