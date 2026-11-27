/* Native page/VM cases: page_block_alloc/free, vm_map_insert/remove,
 * vmspace_exec and the loader's reclaim-or-wait adapter path.
 *
 * Every success path executes the real imports-table entries, which are the
 * production lkl_tables.c thunks (page_block_*) or the real native KPIs
 * (vm_map_*, vmspace_*). Fault injection is limited to the guarded
 * boundaries in lkl_tables.c: it withholds the native call at that exact
 * point and returns the ordinary error of the contract, and every such step is
 * counted and labelled as injected in the observer report. Nothing here
 * simulates a pass.
 *
 * Execution model. The native allocators can sleep without a deadline
 * (the thunk takes only a timed pause after a failed reclaim, three retries at most;
 * vm_map_entry_create/vmspace_alloc: uma M_WAITOK). Neither a deadline nor
 * SIGKILL interrupts a native KPI that has already entered such a sleep. Each
 * case therefore runs in an owned, empty native child through
 * iface_isolation_run_child: the CLI's wait is interruptible and bounded, the
 * module lease and owned resources persist until the child really exits, and
 * the cases check cancellation cooperatively (iface_case_checkpoint at every
 * stage, thunk-level cancel only BEFORE a creating site enters the KPI). A
 * failure injected before the pause is a real error return from before the
 * sleep, not an interrupted sleep; the cases say so and never claim otherwise.
 *
 * Ownership. Pages, KVA and the address space belong to the case. The
 * address-space cases only touch the child's own private vmspace (a
 * vmspace_fork copy of the empty proc0 map), never a foreign process or the
 * kernel map. Reverse cleanup always runs before the observer is disarmed,
 * and freed pages/vmspaces are never dereferenced afterwards.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/errno.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/proc.h>
#include <sys/pcpu.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_param.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_extern.h>
#include <vm/vm_pageout.h>
#include <sys/callout.h>
#include <sys/vmmeter.h>
#include <machine/atomic.h>
#include "iface_internal.h"
#include "iface_isolation.h"
#include "iface_control.h"
#include "iface_native_fault.h"

#define IVC_MAX_PAGES 16U
#define IVC_REPORT_MAX 160U

struct ivc_run {
	struct iface_context *ctx;
	struct iface_native_report total;
	struct iface_native_report phase;
	bool armed;
	int stop;		/* nonzero: cancelled; stop touching new resources */
	u_long acquired;	/* case-local page ledger */
	u_long released;
	u_long unobserved_released;	/* freed by a callback on another thread */
};

struct ivc_extent {
	void *first;		/* owned vm_page_t, NULL once released */
	u_long npages;
	u_long align;
	vm_paddr_t pa;
	vm_offset_t kva;	/* 0 when unmapped */
};

static const char *
ivc_tier(void)
{
#if __FreeBSD_version >= 1400000
	return ("14.4");
#elif __FreeBSD_version >= 1104000
	return ("11.4");
#else
	return ("11.0");
#endif
}

static void
ivc_begin(struct iface_context *ctx, struct ivc_run *run)
{
	bzero(run, sizeof(*run));
	run->ctx = ctx;
}

static bool
ivc_checkpoint(struct ivc_run *run, unsigned int stage)
{
	int error;

	if (run->stop != 0)
		return (true);
	error = iface_case_checkpoint(run->ctx, stage);
	if (error != 0) {
		run->stop = error;
		run->ctx->result->observed_errno = error;
		return (true);
	}
	return (false);
}

/* A cancelled control record makes an aborted step expected, not a defect. */
static bool
ivc_cancelled(struct ivc_run *run)
{
	if (run->stop != 0)
		return (true);
	if (iface_case_cancelled(run->ctx)) {
		run->stop = ECANCELED;
		run->ctx->result->observed_errno = ECANCELED;
		return (true);
	}
	return (false);
}

static bool
ivc_arm(struct ivc_run *run, const struct iface_native_plan *plan)
{
	int error;

	error = iface_native_arm(run->ctx, curthread, plan);
	run->ctx->result->observed_errno = error;
	run->armed = iface_check(run->ctx, error == 0,
	    "native observer could not be armed");
	return (run->armed);
}

static void
ivc_disarm(struct ivc_run *run)
{
	int error;

	bzero(&run->phase, sizeof(run->phase));
	if (!run->armed)
		return;
	error = iface_native_finish(curthread, &run->phase);
	run->armed = false;
	if (iface_check(run->ctx, error == 0,
	    "native observer vanished before finish"))
		iface_native_report_add(&run->total, &run->phase);
	/* A phase cut short by cancellation makes its exact counts moot. */
	(void)ivc_cancelled(run);
}

static void
ivc_plan_fail(struct iface_native_plan *plan, enum iface_native_site site,
    unsigned int ordinal, unsigned int count, int error)
{
	plan->fail_ordinal[site] = ordinal;
	plan->fail_count[site] = count;
	plan->fail_errno[site] = error;
}

/* Count assertions are only meaningful for a phase that ran to completion. */
static bool
ivc_exact(struct ivc_run *run, bool condition, const char *message)
{
	if (run->stop != 0)
		return (true);
	return (iface_check(run->ctx, condition, message));
}

static void
ivc_finish(struct ivc_run *run, const char *label)
{
	struct iface_context *ctx = run->ctx;
	char report[IVC_REPORT_MAX];

	(void)iface_case_checkpoint(ctx, IFACE_CASE_FINISH);
	iface_check(ctx, run->stop == 0,
	    "case cancelled by the control plane before completion");
	if (ctx->result->detail[0] != '\0')
		return;
	iface_native_report_format(&run->total, report, sizeof(report));
	snprintf(ctx->result->detail, sizeof(ctx->result->detail), "%s %s: %s",
	    ivc_tier(), label, report);
}

static bool
ivc_wired(vm_page_t m)
{
#if __FreeBSD_version >= 1400000
	return (vm_page_wired(m));
#else
	return (m->wire_count > 0);
#endif
}

/* ---- page extents ------------------------------------------------------ */

static bool
ivc_get(struct ivc_run *run, struct ivc_extent *e, u_long npages, u_long align)
{
	struct iface_context *ctx = run->ctx;

	bzero(e, sizeof(*e));
	e->npages = npages;
	e->align = align;
	e->first = ctx->imports->page_block_alloc(npages, align);
	if (e->first == NULL) {
		if (ivc_cancelled(run))
			return (false);
		ctx->result->observed_errno = ENOMEM;
		iface_check(ctx, false, "valid page_block_alloc returned NULL");
		return (false);
	}
	e->pa = VM_PAGE_TO_PHYS((vm_page_t)e->first);
	run->acquired += npages;
	return (true);
}

/* Native page state of an owned, freshly allocated extent. */
static bool
ivc_extent_valid(struct ivc_run *run, struct ivc_extent *e)
{
	struct iface_context *ctx = run->ctx;
	vm_page_t m;
	u_long n;
	bool ok;

	ok = iface_check(ctx, (e->pa & (e->align - 1)) == 0,
	    "extent is not aligned to the requested alignment");
	for (n = 0; n < e->npages; n++) {
		m = ctx->imports->PHYS_TO_VM_PAGE(e->pa + n * PAGE_SIZE);
		if (!iface_check(ctx, m != NULL &&
		    VM_PAGE_TO_PHYS(m) == e->pa + n * PAGE_SIZE,
		    "extent is not physically contiguous")) {
			ok = false;
			break;
		}
		ok &= iface_check(ctx, ivc_wired(m), "extent page is not wired");
		ok &= iface_check(ctx, m->object == NULL,
		    "extent page belongs to a VM object");
	}
	return (ok);
}

static bool
ivc_map(struct ivc_run *run, struct ivc_extent *e)
{
	struct iface_context *ctx = run->ctx;
	void *ma[IVC_MAX_PAGES];
	u_long n;

	if (e->npages > IVC_MAX_PAGES)
		return (iface_check(ctx, false, "mapping fixture too large"));
	e->kva = ctx->imports->kva_alloc(e->npages * PAGE_SIZE);
	if (!iface_check(ctx, e->kva != 0, "kva_alloc for extent failed"))
		return (false);
	for (n = 0; n < e->npages; n++)
		ma[n] = ctx->imports->PHYS_TO_VM_PAGE(e->pa + n * PAGE_SIZE);
	ctx->imports->pmap_qenter(e->kva, ma, (int)e->npages);
	for (n = 0; n < e->npages; n++) {
		if (!iface_check(ctx, pmap_kextract(e->kva + n * PAGE_SIZE) ==
		    e->pa + n * PAGE_SIZE,
		    "native mapping does not resolve to the extent")) {
			return (false);
		}
	}
	return (true);
}

static void
ivc_unmap(struct ivc_run *run, struct ivc_extent *e)
{
	struct iface_context *ctx = run->ctx;

	if (e->kva == 0)
		return;
	ctx->imports->pmap_qremove(e->kva, (int)e->npages);
	ctx->imports->kva_free(e->kva, e->npages * PAGE_SIZE);
	e->kva = 0;
}

/* Every byte of page n has value v. */
static bool
ivc_page_is(vm_offset_t kva, u_long n, u_char v)
{
	volatile const u_char *b = (volatile const u_char *)kva + n * PAGE_SIZE;
	u_long i;

	for (i = 0; i < PAGE_SIZE; i++) {
		if (b[i] != v)
			return (false);
	}
	return (true);
}

static bool
ivc_all_zero(struct ivc_run *run, struct ivc_extent *e, const char *message)
{
	u_long n;
	bool ok = true;

	for (n = 0; n < e->npages; n++)
		ok &= ivc_page_is(e->kva, n, 0);
	return (iface_check(run->ctx, ok, message));
}

static u_char
ivc_seed(u_long n, u_char salt)
{
	return ((u_char)(0x31 * (n + 1) + salt) | 1);
}

static void
ivc_fill(struct ivc_extent *e, u_char salt)
{
	u_long n;

	for (n = 0; n < e->npages; n++)
		memset((void *)(e->kva + n * PAGE_SIZE), ivc_seed(n, salt),
		    PAGE_SIZE);
}

static bool
ivc_pattern(struct ivc_run *run, struct ivc_extent *e, u_long from,
    u_char salt, const char *message)
{
	u_long n;
	bool ok = true;

	for (n = from; n < e->npages; n++)
		ok &= ivc_page_is(e->kva, n, ivc_seed(n, salt));
	return (iface_check(run->ctx, ok, message));
}

/* Unmap and release through the real thunk; never touch it afterwards. */
static void
ivc_put(struct ivc_run *run, struct ivc_extent *e)
{
	ivc_unmap(run, e);
	if (e->first != NULL) {
		run->ctx->imports->page_block_free(e->first, e->npages);
		run->released += e->npages;
		e->first = NULL;
	}
}

/* Ledger: the case's view and the thunks' observed view must agree. */
static void
ivc_page_ledger(struct ivc_run *run)
{
	struct iface_context *ctx = run->ctx;

	if (run->stop != 0)
		return;
	iface_check(ctx, run->acquired == run->released,
	    "owned page ledger is not balanced after native free");
	iface_check(ctx, run->total.pages_acquired == run->acquired &&
	    run->total.pages_released + run->unobserved_released ==
	    run->released,
	    "observed native page ledger differs from the case ledger");
	iface_check(ctx, run->total.pages_wired_at_release ==
	    run->total.pages_released,
	    "a released page was not wired at the release boundary");
}

/* One real allocate/verify/dirty/free round; returns the extent's phys base. */
static bool
ivc_round(struct ivc_run *run, u_long npages, u_long align, u_char salt,
    vm_paddr_t *pa)
{
	struct ivc_extent e;
	bool ok;

	if (!ivc_get(run, &e, npages, align))
		return (false);
	ok = ivc_extent_valid(run, &e);
	if (ok && ivc_map(run, &e)) {
		ivc_all_zero(run, &e, "allocation is not zero filled");
		ivc_fill(&e, salt);
		ivc_pattern(run, &e, 0, salt,
		    "writes are not readable across the extent");
	}
	if (pa != NULL)
		*pa = e.pa;
	ivc_put(run, &e);
	return (ok);
}

/* ---- page_block_alloc -------------------------------------------------- */

static int
ivc_alloc_child(struct iface_context *ctx)
{
	struct iface_native_plan plan;
	struct ivc_extent a, b;
	struct ivc_run run;
	void *page;

	ivc_begin(ctx, &run);
	bzero(&a, sizeof(a));
	bzero(&b, sizeof(b));
	if (ivc_checkpoint(&run, IFACE_CASE_SETUP))
		goto out;

	/* Phase 1, observe only: invalid requests are refused before any native
	 * allocation; valid requests succeed on the real native allocator. */
	bzero(&plan, sizeof(plan));
	if (!ivc_arm(&run, &plan))
		goto out;
	iface_check(ctx, ctx->imports->page_block_alloc(0, PAGE_SIZE) == NULL,
	    "page_block_alloc accepted zero pages");
	iface_check(ctx, ctx->imports->page_block_alloc(1, 0) == NULL,
	    "page_block_alloc accepted zero alignment");
	iface_check(ctx, ctx->imports->page_block_alloc(1, PAGE_SIZE - 1) == NULL,
	    "page_block_alloc accepted sub-page alignment");
	iface_check(ctx, ctx->imports->page_block_alloc(1, 3 * PAGE_SIZE) == NULL,
	    "page_block_alloc accepted non-power-of-two alignment");
	/* One page, and the 4-page/16 KiB-aligned block the core requires. */
	if (!ivc_get(&run, &a, 1, PAGE_SIZE) ||
	    !ivc_get(&run, &b, 4, 4 * PAGE_SIZE))
		goto out;
	/* The allocator's real wired extents, not just its observer plan, are
	 * retained while cancellation/unload probes hold either stage. */
	if (ivc_checkpoint(&run, IFACE_CASE_FIXTURE) ||
	    ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;
	if (ivc_extent_valid(&run, &a) && ivc_extent_valid(&run, &b)) {
		iface_check(ctx, a.pa + PAGE_SIZE <= b.pa ||
		    b.pa + 4 * PAGE_SIZE <= a.pa, "live extents overlap");
		if (ivc_map(&run, &a) && ivc_map(&run, &b)) {
			ivc_all_zero(&run, &a, "one-page allocation is not zero filled");
			ivc_all_zero(&run, &b, "16 KiB allocation is not zero filled");
			ivc_fill(&a, 0x10);
			ivc_fill(&b, 0x20);
			ivc_pattern(&run, &a, 0, 0x10,
			    "one-page extent does not read back its pattern");
			ivc_pattern(&run, &b, 0, 0x20,
			    "16 KiB extent does not read back across all pages");
		}
	}
	ivc_put(&run, &b);	/* freed dirty: the next allocation must re-zero */
	ivc_put(&run, &a);
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;
	ivc_round(&run, 4, 4 * PAGE_SIZE, 0x30, NULL);
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.injected[IFACE_NSITE_PAGE_ALLOC] == 0 &&
	    run.phase.cancelled[IFACE_NSITE_PAGE_ALLOC] == 0 &&
	    run.phase.completed[IFACE_NSITE_PAGE_ALLOC] ==
	    run.phase.started[IFACE_NSITE_PAGE_ALLOC],
	    "native allocator calls were injected or did not complete");
	ivc_exact(&run, run.phase.started[IFACE_NSITE_PAGE_ALLOC] >= 3 &&
	    run.phase.started[IFACE_NSITE_PAGE_ALLOC] <= 12 &&
	    run.phase.pages_acquired == 9,
	    "allocation did not complete three native requests within the 4-attempt cap");
	ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_FREE] == 3 &&
	    run.phase.completed[IFACE_NSITE_PAGE_FREE] == 3 &&
	    run.phase.pages_released == 9,
	    "native free did not release exactly the allocated extents");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Phase 2: failure at the adapter's allocation boundary. On both tiers
	 * every retry attempt fails (lkl_pagealloc.h: NOWAIT, reclaim, wait; at
	 * most three retries), steering the thunk through its real reclaim and
	 * its before-wait decision; the wait boundary also fails so that the
	 * uninterruptible wait itself is never entered. */
	bzero(&plan, sizeof(plan));
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_ALLOC, 1, 4, ENOMEM);
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_WAIT, 1, 8, EINTR);
	if (!ivc_arm(&run, &plan))
		goto out;
	page = ctx->imports->page_block_alloc(4, 4 * PAGE_SIZE);
	if (page != NULL) {
		/* Never leak, then report: injected failure returned success. */
		ctx->imports->page_block_free(page, 4);
		iface_check(ctx, false,
		    "injected allocation failure was not returned as NULL");
	}
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.pages_acquired == 0 &&
	    run.phase.started[IFACE_NSITE_PAGE_ALLOC] == 0 &&
	    run.phase.completed[IFACE_NSITE_PAGE_ALLOC] == 0,
	    "native allocation ran despite injection at every attempt");
	if (run.phase.enters[IFACE_NSITE_PAGE_WAIT] == 0) {
		/* Every real reclaim succeeded: three retries then give up. */
		ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_ALLOC] == 4 &&
		    run.phase.injected[IFACE_NSITE_PAGE_ALLOC] == 4 &&
		    run.phase.enters[IFACE_NSITE_PAGE_RECLAIM] == 3 &&
		    run.phase.completed[IFACE_NSITE_PAGE_RECLAIM] == 3 &&
		    run.phase.last_result[IFACE_NSITE_PAGE_RECLAIM] != 0,
		    "retry path did not use three real reclaims");
	} else {
		/* A real reclaim failed: abort before the pause, never inside it. */
		ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_WAIT] == 1 &&
		    run.phase.injected[IFACE_NSITE_PAGE_WAIT] == 1 &&
		    run.phase.started[IFACE_NSITE_PAGE_WAIT] == 0 &&
		    run.phase.enters[IFACE_NSITE_PAGE_ALLOC] ==
		    run.phase.enters[IFACE_NSITE_PAGE_RECLAIM] &&
		    run.phase.last_result[IFACE_NSITE_PAGE_RECLAIM] == 0,
		    "wait decision did not follow a failed real reclaim");
	}
	ivc_exact(&run, run.phase.started[IFACE_NSITE_PAGE_RECLAIM] ==
	    run.phase.enters[IFACE_NSITE_PAGE_RECLAIM] &&
	    run.phase.completed[IFACE_NSITE_PAGE_RECLAIM] ==
	    run.phase.started[IFACE_NSITE_PAGE_RECLAIM],
	    "reclaim boundary was injected or did not complete");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Phase 3: the allocator recovers; a real native allocation follows. */
	bzero(&plan, sizeof(plan));
	if (!ivc_arm(&run, &plan))
		goto out;
	ivc_round(&run, 4, 4 * PAGE_SIZE, 0x40, NULL);
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.injected[IFACE_NSITE_PAGE_ALLOC] == 0 &&
	    run.phase.completed[IFACE_NSITE_PAGE_ALLOC] >= 1 &&
	    run.phase.completed[IFACE_NSITE_PAGE_FREE] == 1,
	    "allocation did not recover with one real native alloc and free");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Phase 4: a request no memory state can satisfy (16 GiB contiguous in a
	 * guest of a few GiB) must come back NULL in bounded time with the real
	 * native allocator.  A blocking allocation (14.4 noobj_contig WAITOK)
	 * retries such a request for ever when free pages are above the minimum;
	 * the thunk's NOWAIT attempt, reclaim and pause ladder makes at most four
	 * attempts and three reclaim scans. */
	{
		struct timespec t0, t1;
		uint64_t elapsed;
		void *impossible;

		bzero(&plan, sizeof(plan));
		if (!ivc_arm(&run, &plan))
			goto out;
		nanouptime(&t0);
		impossible = ctx->imports->page_block_alloc(1UL << 22, 1UL << 20);
		nanouptime(&t1);
		ivc_disarm(&run);
		elapsed = ((uint64_t)t1.tv_sec - (uint64_t)t0.tv_sec) *
		    1000000000ULL + (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec;
		if (impossible != NULL) {
			ctx->imports->page_block_free(impossible, 1UL << 22);
			iface_check(ctx, false,
			    "an unsatisfiable contiguous request returned memory");
		}
		iface_check(ctx, (int64_t)elapsed >= 0 &&
		    elapsed < 10000000000ULL,
		    "an unsatisfiable contiguous request did not fail promptly");
		ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_ALLOC] <= 4 &&
		    run.phase.enters[IFACE_NSITE_PAGE_RECLAIM] <= 3 &&
		    run.phase.enters[IFACE_NSITE_PAGE_WAIT] <= 3 &&
		    run.phase.injected[IFACE_NSITE_PAGE_ALLOC] == 0,
		    "an unsatisfiable request exceeded the 4-attempt ladder");
	}
out:
	/* Reverse cleanup first, while the observer still records it. */
	ivc_put(&run, &b);
	ivc_put(&run, &a);
	ivc_disarm(&run);
	ivc_page_ledger(&run);
	ivc_finish(&run, "native page alloc; injected=adapter boundary only");
	return (run.stop);
}

/* ---- page_block_free --------------------------------------------------- */

static int
ivc_free_child(struct iface_context *ctx)
{
	struct iface_native_plan plan;
	struct ivc_extent e;
	struct ivc_run run;
	vm_page_t half;
	u_long n;
	bool wired;

	ivc_begin(ctx, &run);
	bzero(&e, sizeof(e));
	if (ivc_checkpoint(&run, IFACE_CASE_SETUP))
		goto out;

	/* Phase 1: a deferred release (injected before the release loop) leaves
	 * the extent wired and intact; the real release then completes it. */
	bzero(&plan, sizeof(plan));
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_FREE, 1, 1, EBUSY);
	if (!ivc_arm(&run, &plan))
		goto out;
	if (!ivc_get(&run, &e, 4, 4 * PAGE_SIZE))
		goto out;
	if (ivc_checkpoint(&run, IFACE_CASE_FIXTURE))
		goto out;
	if (!ivc_extent_valid(&run, &e) || !ivc_map(&run, &e))
		goto out;
	ivc_fill(&e, 0x50);
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;
	ctx->imports->page_block_free(e.first, e.npages);	/* deferred */
	wired = true;
	for (n = 0; n < e.npages; n++)
		wired &= ivc_wired(ctx->imports->PHYS_TO_VM_PAGE(e.pa + n * PAGE_SIZE));
	iface_check(ctx, wired, "deferred release unwired owned pages");
	ivc_pattern(&run, &e, 0, 0x50, "deferred release changed owned contents");
	if (run.stop == 0) {
		iface_check(ctx, iface_native_snapshot(curthread, &run.phase) == 0 &&
		    run.phase.injected[IFACE_NSITE_PAGE_FREE] == 1 &&
		    run.phase.completed[IFACE_NSITE_PAGE_FREE] == 0 &&
		    run.phase.pages_released == 0,
		    "deferred release was counted as completed");
	}
	ivc_put(&run, &e);	/* real release, ordinal 2 */
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_FREE] == 2 &&
	    run.phase.injected[IFACE_NSITE_PAGE_FREE] == 1 &&
	    run.phase.started[IFACE_NSITE_PAGE_FREE] == 1 &&
	    run.phase.completed[IFACE_NSITE_PAGE_FREE] == 1 &&
	    run.phase.pages_released == 4 &&
	    run.phase.pages_wired_at_release == 4,
	    "real release did not complete exactly once for four wired pages");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Phase 2: pages are released individually; freeing half an extent
	 * leaves the other half owned, wired and intact. */
	bzero(&plan, sizeof(plan));
	if (!ivc_arm(&run, &plan))
		goto out;
	if (!ivc_get(&run, &e, 4, 4 * PAGE_SIZE))
		goto out;
	if (!ivc_extent_valid(&run, &e) || !ivc_map(&run, &e))
		goto out;
	ivc_fill(&e, 0x60);
	ivc_unmap(&run, &e);
	/* Page pointers are array arithmetic over the owned extent. */
	half = ctx->imports->PHYS_TO_VM_PAGE(e.pa + 2 * PAGE_SIZE);
	ctx->imports->page_block_free(e.first, 2);
	run.released += 2;
	e.npages = 2;
	e.first = half;
	e.pa += 2 * PAGE_SIZE;
	e.align = PAGE_SIZE;
	if (ivc_map(&run, &e)) {
		iface_check(ctx, ivc_wired(half) &&
		    ivc_wired(ctx->imports->PHYS_TO_VM_PAGE(e.pa + PAGE_SIZE)),
		    "partial release unwired the remaining owned half");
		/* The second half keeps the seeds of pages 2 and 3. */
		iface_check(ctx, ivc_page_is(e.kva, 0, ivc_seed(2, 0x60)) &&
		    ivc_page_is(e.kva, 1, ivc_seed(3, 0x60)),
		    "partial release changed the remaining half's contents");
	}
	ivc_put(&run, &e);
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_FREE] == 2 &&
	    run.phase.completed[IFACE_NSITE_PAGE_FREE] == 2 &&
	    run.phase.pages_released == 4 &&
	    run.phase.pages_wired_at_release == 4 &&
	    run.phase.pages_acquired == 4,
	    "split release was not two completed frees of two wired pages");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Phase 3: pages released dirty are zero again on the next real
	 * allocation, and the one-page release path works. */
	bzero(&plan, sizeof(plan));
	if (!ivc_arm(&run, &plan))
		goto out;
	ivc_round(&run, 4, 4 * PAGE_SIZE, 0x70, NULL);
	ivc_round(&run, 4, 4 * PAGE_SIZE, 0x71, NULL);
	ivc_round(&run, 1, PAGE_SIZE, 0x72, NULL);
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.completed[IFACE_NSITE_PAGE_FREE] == 3 &&
	    run.phase.injected[IFACE_NSITE_PAGE_FREE] == 0 &&
	    run.phase.pages_released == 9,
	    "dirty release/reallocation rounds did not complete three frees");
out:
	/* Disarm first: an unspent FREE injection must never defer cleanup. */
	ivc_disarm(&run);
	ivc_put(&run, &e);
	ivc_page_ledger(&run);
	ivc_finish(&run, "native page free; injected=deferral only");
	return (run.stop);
}

/* ---- loader reclaim / wait adapter path -------------------------------- */

static int
ivc_reclaim_child(struct iface_context *ctx)
{
	struct iface_native_plan plan;
	struct ivc_extent e;
	struct ivc_run run;

	ivc_begin(ctx, &run);
	bzero(&e, sizeof(e));
	if (ivc_checkpoint(&run, IFACE_CASE_SETUP))
		goto out;
	/* Phase 1: the first attempt fails at the adapter; the thunk then takes
	 * its real vm_page_reclaim_contig. If that reclaims, the retry is a real
	 * native allocation and its result is verified; if not, the thunk reaches
	 * the wait decision, which the plan fails before the pause. */
	bzero(&plan, sizeof(plan));
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_ALLOC, 1, 1, ENOMEM);
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_WAIT, 1, 8, EINTR);
	if (!ivc_arm(&run, &plan))
		goto out;
	if (ivc_checkpoint(&run, IFACE_CASE_FIXTURE))
		goto out;
	e.first = ctx->imports->page_block_alloc(4, 4 * PAGE_SIZE);
	if (e.first != NULL) {
		e.npages = 4;
		e.align = 4 * PAGE_SIZE;
		e.pa = VM_PAGE_TO_PHYS((vm_page_t)e.first);
		run.acquired += 4;
		if (ivc_extent_valid(&run, &e) && ivc_map(&run, &e))
			ivc_all_zero(&run, &e,
			    "allocation after real reclaim is not zero filled");
		ivc_put(&run, &e);
	}
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.started[IFACE_NSITE_PAGE_RECLAIM] == 1 &&
	    run.phase.completed[IFACE_NSITE_PAGE_RECLAIM] == 1 &&
	    run.phase.injected[IFACE_NSITE_PAGE_ALLOC] == 1 &&
	    run.phase.started[IFACE_NSITE_PAGE_ALLOC] ==
	    (run.phase.last_result[IFACE_NSITE_PAGE_RECLAIM] != 0 ? 1U : 0U) &&
	    run.phase.started[IFACE_NSITE_PAGE_WAIT] == 0,
	    "failed first attempt did not take exactly one real reclaim");
	if (run.phase.last_result[IFACE_NSITE_PAGE_RECLAIM] != 0)
		ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_ALLOC] == 2 &&
		    run.phase.completed[IFACE_NSITE_PAGE_ALLOC] == 1 &&
		    run.phase.enters[IFACE_NSITE_PAGE_WAIT] == 0 &&
		    run.phase.pages_acquired == 4 && run.phase.pages_released == 4,
		    "successful real reclaim was not followed by one native retry");
	else
		ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_ALLOC] == 1 &&
		    run.phase.enters[IFACE_NSITE_PAGE_WAIT] == 1 &&
		    run.phase.injected[IFACE_NSITE_PAGE_WAIT] == 1 &&
		    run.phase.pages_acquired == 0,
		    "unsuccessful real reclaim did not stop before the wait");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Phase 2: injection at every decision boundary. Reclaim reports false
	 * without running, the wait boundary aborts: deterministic NULL, with
	 * no native allocation, reclaim or wait executed. */
	bzero(&plan, sizeof(plan));
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_ALLOC, 1, 1, ENOMEM);
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_RECLAIM, 1, 1, EAGAIN);
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_WAIT, 1, 8, EINTR);
	if (!ivc_arm(&run, &plan))
		goto out;
	e.first = ctx->imports->page_block_alloc(4, 4 * PAGE_SIZE);
	if (e.first != NULL) {
		ctx->imports->page_block_free(e.first, 4);
		e.first = NULL;
		iface_check(ctx, false,
		    "fully injected allocation was not returned as NULL");
	}
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_ALLOC] == 1 &&
	    run.phase.injected[IFACE_NSITE_PAGE_ALLOC] == 1 &&
	    run.phase.enters[IFACE_NSITE_PAGE_RECLAIM] == 1 &&
	    run.phase.injected[IFACE_NSITE_PAGE_RECLAIM] == 1 &&
	    run.phase.enters[IFACE_NSITE_PAGE_WAIT] == 1 &&
	    run.phase.injected[IFACE_NSITE_PAGE_WAIT] == 1 &&
	    run.phase.started[IFACE_NSITE_PAGE_ALLOC] == 0 &&
	    run.phase.started[IFACE_NSITE_PAGE_RECLAIM] == 0 &&
	    run.phase.started[IFACE_NSITE_PAGE_WAIT] == 0 &&
	    run.phase.pages_acquired == 0,
	    "decision path was not alloc, reclaim, then before-wait abort");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Phase 3: pure native path, no injection. */
	bzero(&plan, sizeof(plan));
	if (!ivc_arm(&run, &plan))
		goto out;
	ivc_round(&run, 4, 4 * PAGE_SIZE, 0x82, NULL);
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.injected[IFACE_NSITE_PAGE_ALLOC] == 0 &&
	    run.phase.completed[IFACE_NSITE_PAGE_ALLOC] >= 1 &&
	    run.phase.completed[IFACE_NSITE_PAGE_FREE] == 1,
	    "native allocation did not complete one real alloc and free");
out:
	ivc_put(&run, &e);
	ivc_disarm(&run);
	ivc_page_ledger(&run);
	ivc_finish(&run, "real reclaim; injected=alloc/reclaim/before-wait");
	return (run.stop);
}

/* ---- private user vmspace: vm_map_insert / vm_map_remove ---------------- */

struct ivc_mapstat {
	int		nentries;
	vm_size_t	size;
};

struct ivc_entry {
	bool		found;
	bool		submap;
	vm_offset_t	start;
	vm_offset_t	end;
	vm_prot_t	protection;
	vm_prot_t	max_protection;
	void		*object;
	vm_ooffset_t	offset;
	vm_pindex_t	object_pages;
	u_int		object_refs;
	bool		anonymous;
};

/* Entry fields are copied under the map lock: no stale entry pointer. */
static void
ivc_lookup(struct iface_context *ctx, vm_map_t map, vm_offset_t address,
    struct ivc_entry *out, struct ivc_mapstat *stat)
{
	vm_map_entry_t entry;

	bzero(out, sizeof(*out));
	ctx->imports->vm_map_lock_(map, __FILE__, __LINE__);
	if (vm_map_lookup_entry(map, address, &entry)) {
		out->found = true;
		out->start = entry->start;
		out->end = entry->end;
		out->protection = entry->protection;
		out->max_protection = entry->max_protection;
		out->object = entry->object.vm_object;
		out->submap = (entry->eflags & MAP_ENTRY_IS_SUB_MAP) != 0;
		out->offset = entry->offset;
		if (out->object != NULL && !out->submap) {
			vm_object_t object = entry->object.vm_object;
			VM_OBJECT_RLOCK(object);
			out->object_pages = object->size;
			out->object_refs = object->ref_count;
#if __FreeBSD_version >= 1400000
			out->anonymous = object->type == OBJT_SWAP &&
			    (object->flags & OBJ_ANON) != 0;
#else
			out->anonymous = object->type == OBJT_DEFAULT;
#endif
			VM_OBJECT_RUNLOCK(object);
		}
	}
	if (stat != NULL) {
		stat->nentries = map->nentries;
		stat->size = map->size;
	}
	ctx->imports->vm_map_unlock_(map, __FILE__, __LINE__);
}

static void
ivc_stat(struct iface_context *ctx, vm_map_t map, struct ivc_mapstat *stat)
{
	struct ivc_entry unused;

	ivc_lookup(ctx, map, vm_map_min(map), &unused, stat);
}

/* Entry must cover [s, e) exactly, as one object-less no-access entry. */
static void
ivc_expect_entry(struct ivc_run *run, vm_map_t map, vm_offset_t s,
    vm_offset_t e, const char *message)
{
	struct ivc_entry en;
	vm_offset_t a;

	for (a = s; a < e; a += PAGE_SIZE) {
		ivc_lookup(run->ctx, map, a, &en, NULL);
		if (!iface_check(run->ctx, en.found && en.start == s &&
		    en.end == e && en.protection == VM_PROT_NONE &&
		    en.max_protection == VM_PROT_NONE && en.object == NULL &&
		    !en.submap,
		    message))
			return;
	}
}

static void
ivc_expect_absent(struct ivc_run *run, vm_map_t map, vm_offset_t s,
    vm_offset_t e, const char *message)
{
	struct ivc_entry en;
	vm_offset_t a;

	for (a = s; a < e; a += PAGE_SIZE) {
		ivc_lookup(run->ctx, map, a, &en, NULL);
		if (!iface_check(run->ctx, !en.found, message))
			return;
	}
}

static void
ivc_expect_stat(struct ivc_run *run, vm_map_t map, int nentries,
    vm_size_t size, const char *message)
{
	struct ivc_mapstat st;

	ivc_stat(run->ctx, map, &st);
	iface_check(run->ctx, st.nentries == nentries && st.size == size,
	    message);
}

static int
ivc_insert(struct iface_context *ctx, vm_map_t map, vm_offset_t s,
    vm_offset_t e)
{
	int rc;

	ctx->imports->vm_map_lock_(map, __FILE__, __LINE__);
	rc = ctx->imports->vm_map_insert(map, NULL, 0, s, e, VM_PROT_NONE,
	    VM_PROT_NONE, 0);
	ctx->imports->vm_map_unlock_(map, __FILE__, __LINE__);
	return (rc);
}

static void
ivc_expect_rc(struct ivc_run *run, int rc, int expected, const char *message)
{
	if (rc != expected && ivc_cancelled(run))
		return;
	run->ctx->result->observed_errno = rc;
	iface_check(run->ctx, rc == expected, message);
}

/* The child's own vmspace: private, never proc0's, never the kernel map. */
static bool
ivc_private_vm(struct iface_context *ctx, struct vmspace **vmp)
{
	struct vmspace *vm = curproc->p_vmspace;
	bool ok;

	ok = iface_check(ctx, ctx->td == curthread &&
	    ctx->td->td_proc == curproc,
	    "VM case is not running in its owned child thread");
	ok &= iface_check(ctx, vm != NULL && vm != proc0.p_vmspace &&
	    vm->vm_refcnt == 1 && !vm->vm_map.system_map &&
	    vm->vm_map.pmap == vmspace_pmap(vm),
	    "child does not own a private user vmspace");
	*vmp = vm;
	return (ok);
}

static int
ivc_map_child(struct iface_context *ctx)
{
	struct iface_native_plan plan;
	struct ivc_mapstat base;
	struct ivc_run run;
	struct ivc_entry head, tail;
	struct vmspace *vm;
	vm_map_t map;
	vm_offset_t s1, e1, s2, e2, s3, e3, oob;
	vm_size_t len;
	int rc;
	struct ivc_mapstat now;
	vm_offset_t clean_start = 0, clean_end = 0;

	ivc_begin(ctx, &run);
	bzero(&base, sizeof(base));
	vm = NULL;
	map = NULL;
	if (ivc_checkpoint(&run, IFACE_CASE_SETUP))
		goto out;
	if (!ivc_private_vm(ctx, &vm))
		goto out;
	map = &vm->vm_map;
	ivc_stat(ctx, map, &base);
	if (!iface_check(ctx, base.nentries == 0 && base.size == 0,
	    "private child map is not empty before the fixture"))
		goto out;

	len = 3 * PAGE_SIZE;
	s1 = trunc_page(vm_map_min(map)) + 0x100000;
	e1 = s1 + len;
	s2 = e1 + 2 * PAGE_SIZE;	/* gapped: adjacent entries could merge */
	e2 = s2 + len;
	s3 = e2 + 2 * PAGE_SIZE;
	e3 = s3 + len;
	oob = trunc_page(vm_map_max(map));
	clean_start = s1;
	clean_end = e3;
	if (!iface_check(ctx, e3 + PAGE_SIZE < oob && s1 >= vm_map_min(map),
	    "fixture range does not fit the private map"))
		goto out;

	/* INSERT ordinals: 1 A, 2-4 overlaps, 5 out-of-range, 6 injected B,
	 * 7 B, 8 C.  REMOVE ordinal 1 is injected; 2..7 are real. */
	bzero(&plan, sizeof(plan));
	ivc_plan_fail(&plan, IFACE_NSITE_VM_MAP_INSERT, 6, 1,
	    KERN_RESOURCE_SHORTAGE);
	ivc_plan_fail(&plan, IFACE_NSITE_VM_MAP_REMOVE, 1, 1, KERN_FAILURE);
	if (!ivc_arm(&run, &plan))
		goto out;

	rc = ivc_insert(ctx, map, s1, e1);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "vm_map_insert of a free range failed");
	if (rc != KERN_SUCCESS)
		goto out;
	ivc_expect_entry(&run, map, s1, e1,
	    "inserted entry has wrong bounds, protection or object");
	if (ivc_checkpoint(&run, IFACE_CASE_FIXTURE))
		goto out;
	ivc_expect_stat(&run, map, 1, len, "insert did not add exactly one entry");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	rc = ivc_insert(ctx, map, s1, e1);
	ivc_expect_rc(&run, rc, KERN_NO_SPACE, "exact overlap was not rejected");
	rc = ivc_insert(ctx, map, s1 + PAGE_SIZE, e1 + PAGE_SIZE);
	ivc_expect_rc(&run, rc, KERN_NO_SPACE, "tail overlap was not rejected");
	rc = ivc_insert(ctx, map, s1 - PAGE_SIZE, s1 + PAGE_SIZE);
	ivc_expect_rc(&run, rc, KERN_NO_SPACE, "head overlap was not rejected");
	rc = ivc_insert(ctx, map, oob - PAGE_SIZE, oob + PAGE_SIZE);
	ivc_expect_rc(&run, rc, KERN_INVALID_ADDRESS,
	    "range beyond the map maximum was not rejected");
	ivc_expect_entry(&run, map, s1, e1,
	    "a rejected insert changed the existing entry");
	ivc_expect_stat(&run, map, 1, len, "a rejected insert changed the map");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Injected at the adapter boundary: models entry-allocation failure
	 * as the returned code; the map must be unchanged. */
	rc = ivc_insert(ctx, map, s2, e2);
	ivc_expect_rc(&run, rc, KERN_RESOURCE_SHORTAGE,
	    "injected insert failure was not returned");
	ivc_expect_absent(&run, map, s2, e2,
	    "injected insert failure left an entry behind");
	ivc_expect_stat(&run, map, 1, len, "injected insert failure changed the map");

	rc = ivc_insert(ctx, map, s2, e2);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "insert after injected failure failed");
	ivc_expect_entry(&run, map, s2, e2, "second entry has wrong attributes");
	ivc_expect_entry(&run, map, s1, e1, "second insert changed the first entry");
	ivc_expect_stat(&run, map, 2, 2 * len, "two inserts are not two entries");
	rc = ivc_insert(ctx, map, s3, e3);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "third insert failed");
	ivc_expect_stat(&run, map, 3, 3 * len, "three inserts are not three entries");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Removal. The first is deferred at the adapter: entry stays. */
	rc = ctx->imports->vm_map_remove(map, s1, e1);
	ivc_expect_rc(&run, rc, KERN_FAILURE, "injected remove failure not returned");
	ivc_expect_entry(&run, map, s1, e1,
	    "deferred removal changed the entry it did not remove");
	ivc_expect_stat(&run, map, 3, 3 * len, "deferred removal changed the map");

	rc = ctx->imports->vm_map_remove(map, s1, e1);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "vm_map_remove of an entry failed");
	ivc_expect_absent(&run, map, s1, e1,
	    "removed range is still found by native lookup");
	ivc_expect_entry(&run, map, s2, e2, "removal disturbed a neighbouring entry");
	ivc_expect_stat(&run, map, 2, 2 * len, "removal did not drop one entry");
	rc = ctx->imports->vm_map_remove(map, s1, e1);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "removing an empty range failed");
	ivc_expect_stat(&run, map, 2, 2 * len, "removing an empty range changed the map");
	rc = ctx->imports->vm_map_remove(map, s2, e2);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "second vm_map_remove failed");
	ivc_expect_absent(&run, map, s2, e2, "second removed range is still found");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	/* Partial removal splits the entry around the removed middle page. */
	rc = ctx->imports->vm_map_remove(map, s3 + PAGE_SIZE, s3 + 2 * PAGE_SIZE);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "partial vm_map_remove failed");
	ivc_expect_absent(&run, map, s3 + PAGE_SIZE, s3 + 2 * PAGE_SIZE,
	    "partially removed page is still found");
	/* Native clipping materializes one shared anonymous backing object.
	 * Validate its real references/offsets instead of insisting on NULL. */
	ivc_lookup(ctx, map, s3, &head, NULL);
	ivc_lookup(ctx, map, s3 + 2 * PAGE_SIZE, &tail, NULL);
	iface_check(ctx, head.found && head.start == s3 &&
	    head.end == s3 + PAGE_SIZE && head.protection == VM_PROT_NONE &&
	    head.max_protection == VM_PROT_NONE && !head.submap,
	    "head split bounds or protections are wrong");
	iface_check(ctx, tail.found && tail.start == s3 + 2 * PAGE_SIZE &&
	    tail.end == e3 && tail.protection == VM_PROT_NONE &&
	    tail.max_protection == VM_PROT_NONE && !tail.submap,
	    "tail split bounds or protections are wrong");
	iface_check(ctx, head.object != NULL && head.object == tail.object &&
	    head.anonymous && tail.anonymous && head.offset == 0 &&
	    tail.offset == 2 * PAGE_SIZE && head.object_pages == 3 &&
	    tail.object_pages == 3 && head.object_refs == 2 && tail.object_refs == 2,
	    "native split did not retain its shared anonymous object and offsets");
	ivc_expect_stat(&run, map, 2, 2 * PAGE_SIZE, "split did not leave two entries");
	rc = ctx->imports->vm_map_remove(map, s3, s3 + PAGE_SIZE);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "head remainder removal failed");
	ivc_lookup(ctx, map, s3 + 2 * PAGE_SIZE, &tail, NULL);
	iface_check(ctx, tail.found && tail.object == head.object &&
	    tail.object_refs == 1 && tail.offset == 2 * PAGE_SIZE,
	    "head removal did not release exactly one split-object reference");
	rc = ctx->imports->vm_map_remove(map, s3 + 2 * PAGE_SIZE, e3);
	ivc_expect_rc(&run, rc, KERN_SUCCESS, "tail remainder removal failed");
	ivc_expect_absent(&run, map, s3, e3, "third range is still found");
	ivc_expect_stat(&run, map, base.nentries, base.size,
	    "map did not return to its empty baseline");
out:
	/* The observer's single remove injection may still be unspent after a
	 * failure, so disarm first; cleanup is then a plain native removal. */
	ivc_disarm(&run);
	if (map != NULL && clean_end != 0) {
		ivc_stat(ctx, map, &now);
		if (now.nentries != base.nentries)
			(void)ctx->imports->vm_map_remove(map, clean_start, clean_end);
		ivc_stat(ctx, map, &now);
		if (run.stop == 0)
			iface_check(ctx, now.nentries == base.nentries &&
			    now.size == base.size,
			    "private map did not return to its empty baseline");
	}
	ivc_exact(&run, run.phase.enters[IFACE_NSITE_VM_MAP_INSERT] == 8 &&
	    run.phase.started[IFACE_NSITE_VM_MAP_INSERT] == 7 &&
	    run.phase.completed[IFACE_NSITE_VM_MAP_INSERT] == 7 &&
	    run.phase.injected[IFACE_NSITE_VM_MAP_INSERT] == 1 &&
	    run.phase.last_error[IFACE_NSITE_VM_MAP_INSERT] ==
	    KERN_RESOURCE_SHORTAGE,
	    "insert boundary counts are not seven native calls plus one injection");
	ivc_exact(&run, run.phase.enters[IFACE_NSITE_VM_MAP_REMOVE] == 7 &&
	    run.phase.started[IFACE_NSITE_VM_MAP_REMOVE] == 6 &&
	    run.phase.completed[IFACE_NSITE_VM_MAP_REMOVE] == 6 &&
	    run.phase.injected[IFACE_NSITE_VM_MAP_REMOVE] == 1,
	    "remove boundary counts are not six native calls plus one deferral");
	ivc_finish(&run, "private vmspace; injected=adapter boundary only");
	return (run.stop);
}

/* ---- vmspace_exec on the owned executing child -------------------------- */

static int
ivc_exec_child(struct iface_context *ctx)
{
	struct iface_native_plan plan;
	struct ivc_run run;
	struct vmspace *vm, *observer, *fresh;
	struct pmap *oldpmap, *active;
	vm_offset_t oldmin, oldmax, nmin, nmax;
	bool exec_done;
	int rc;

	ivc_begin(ctx, &run);
	vm = observer = NULL;
	exec_done = false;
	if (ivc_checkpoint(&run, IFACE_CASE_SETUP))
		goto out;
	if (!ivc_private_vm(ctx, &vm))
		goto out;
	oldmin = vm_map_min(&vm->vm_map);
	oldmax = trunc_page(vm_map_max(&vm->vm_map));
	oldpmap = vmspace_pmap(vm);
	nmin = oldmin + 16 * PAGE_SIZE;
	nmax = oldmax - 16 * PAGE_SIZE;

	/* EXEC ordinal 1 fails at the adapter (allocation-failure contract:
	 * ENOMEM with the previous vmspace untouched); ordinal 2 is real. */
	bzero(&plan, sizeof(plan));
	ivc_plan_fail(&plan, IFACE_NSITE_VMSPACE_EXEC, 1, 1, ENOMEM);
	if (!ivc_arm(&run, &plan))
		goto out;
	observer = ctx->imports->vmspace_acquire_ref(curproc);
	if (!iface_check(ctx, observer == vm && vm->vm_refcnt == 2,
	    "explicit observer reference is not the process vmspace"))
		goto out;
	if (ivc_checkpoint(&run, IFACE_CASE_FIXTURE))
		goto out;

	rc = ctx->imports->vmspace_exec(curproc, nmin, nmax);
	ivc_expect_rc(&run, rc, ENOMEM,
	    "injected vmspace_exec failure was not returned");
	iface_check(ctx, curproc->p_vmspace == vm && vm->vm_refcnt == 2 &&
	    vmspace_pmap(vm) == oldpmap &&
	    (curthread->td_pflags & TDP_EXECVMSPC) == 0,
	    "failed vmspace_exec changed the previous vmspace or ownership");
	if (ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;

	rc = ctx->imports->vmspace_exec(curproc, nmin, nmax);
	ivc_expect_rc(&run, rc, 0, "vmspace_exec on the owned child failed");
	if (rc == 0) {
		exec_done = true;
		fresh = curproc->p_vmspace;
		iface_check(ctx, fresh != NULL && fresh != vm &&
		    vmspace_pmap(fresh) != oldpmap,
		    "vmspace_exec did not install a distinct vmspace and pmap");
		iface_check(ctx, vm_map_min(&fresh->vm_map) == nmin &&
		    vm_map_max(&fresh->vm_map) == nmax,
		    "requested user address bounds were not applied");
		iface_check(ctx, fresh->vm_refcnt == 1 &&
		    fresh->vm_map.nentries == 0 && fresh->vm_map.size == 0,
		    "replacement vmspace is not a single-reference empty map");
		iface_check(ctx, (curthread->td_pflags & TDP_EXECVMSPC) != 0,
		    "vmspace_exec did not mark the caller TDP_EXECVMSPC");
		/* vmspace_exec leaves the old vmspace to its caller. */
		iface_check(ctx, vm->vm_refcnt == 2,
		    "vmspace_exec itself dropped an old vmspace reference");
		critical_enter();
		active = PCPU_GET(curpmap);
		critical_exit();
		iface_check(ctx, active == vmspace_pmap(fresh),
		    "replacement pmap is not active on the executing CPU");
	}
out:
	/* Production-equivalent exec cleanup (core/proc/proc_start.c): clear
	 * TDP_EXECVMSPC and drop the process's reference to the old vmspace
	 * exactly once. The explicit observer reference keeps it alive for the
	 * check; its drop is the final one and nothing reads vm afterwards. */
	if (exec_done) {
		curthread->td_pflags &= ~TDP_EXECVMSPC;
		ctx->imports->vmspace_free(vm);
		iface_check(ctx, vm->vm_refcnt == 1,
		    "old vmspace is not held solely by the observer reference");
	}
	if (observer != NULL) {
		ctx->imports->vmspace_free(observer);
		observer = NULL;
	}
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.enters[IFACE_NSITE_VMSPACE_EXEC] == 2 &&
	    run.phase.started[IFACE_NSITE_VMSPACE_EXEC] == 1 &&
	    run.phase.completed[IFACE_NSITE_VMSPACE_EXEC] == 1 &&
	    run.phase.injected[IFACE_NSITE_VMSPACE_EXEC] == 1 &&
	    run.phase.last_error[IFACE_NSITE_VMSPACE_EXEC] == ENOMEM &&
	    run.phase.last_result[IFACE_NSITE_VMSPACE_EXEC] == 0,
	    "exec boundary counts are not one native call plus one injection");
	ivc_finish(&run, "vmspace_exec on owned child; injected=adapter only");
	return (run.stop);
}

/* ---- bounded timed pause (loader.pause) --------------------------------
 *
 * The page_block_alloc thunk pauses for the page daemon only after a failed reclaim, with a TIMED sleep (pause(), about 10 ms, wmesg "lklpg";
 * lkl_pagealloc.h).  It never uses vm_wait/VM_WAIT, which sleep with no timeout and no cancellation.  The first two allocation attempts fail by
 * injection and the reclaim step reports "no run" by injection, so the thunk takes its pause twice; the pause boundary itself is NOT injected,
 * both sleeps execute natively and the observer counts them started and completed.  The third attempt is a real native allocation, verified.
 */
static int
ivc_pause_child(struct iface_context *ctx)
{
	struct iface_native_plan plan;
	struct ivc_run run;

	ivc_begin(ctx, &run);
	if (ivc_checkpoint(&run, IFACE_CASE_SETUP))
		goto out;
	bzero(&plan, sizeof(plan));
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_ALLOC, 1, 2, ENOMEM);
	ivc_plan_fail(&plan, IFACE_NSITE_PAGE_RECLAIM, 1, 2, EAGAIN);
	if (!ivc_arm(&run, &plan))
		goto out;
	if (ivc_checkpoint(&run, IFACE_CASE_FIXTURE) ||
	    ivc_checkpoint(&run, IFACE_CASE_RUNNING))
		goto out;
	ivc_round(&run, 4, 4 * PAGE_SIZE, 0x83, NULL);
	ivc_disarm(&run);
	ivc_exact(&run, run.phase.enters[IFACE_NSITE_PAGE_ALLOC] == 3 &&
	    run.phase.injected[IFACE_NSITE_PAGE_ALLOC] == 2 &&
	    run.phase.started[IFACE_NSITE_PAGE_ALLOC] == 1 &&
	    run.phase.completed[IFACE_NSITE_PAGE_ALLOC] == 1 &&
	    run.phase.enters[IFACE_NSITE_PAGE_RECLAIM] == 2 &&
	    run.phase.injected[IFACE_NSITE_PAGE_RECLAIM] == 2 &&
	    run.phase.enters[IFACE_NSITE_PAGE_WAIT] == 2 &&
	    run.phase.started[IFACE_NSITE_PAGE_WAIT] == 2 &&
	    run.phase.completed[IFACE_NSITE_PAGE_WAIT] == 2 &&
	    run.phase.injected[IFACE_NSITE_PAGE_WAIT] == 0 &&
	    run.phase.cancelled[IFACE_NSITE_PAGE_WAIT] == 0 &&
	    run.phase.pages_acquired == 4,
	    "the bounded timed pause did not execute and return exactly twice");
out:
	ivc_disarm(&run);
	ivc_page_ledger(&run);
	ivc_finish(&run, "native pause(lklpg) x2; injected=alloc/reclaim only");
	return (run.stop);
}

/* ---- entry ------------------------------------------------------------- */

static iface_isolation_child_fn
ivc_select(const char *id)
{
	const char *name;

	if (strncmp(id, "kimports.", 9) == 0)
		name = id + 9;
	else if (strncmp(id, "loader.", 7) == 0)
		name = id + 7;
	else
		return (NULL);
	if (strcmp(id, "loader.pause") == 0)
		return (ivc_pause_child);
	if (strcmp(name, "page_block_alloc") == 0 ||
	    strcmp(name, "VM_ALLOC_NOOBJ") == 0 ||
	    strcmp(name, "vm_page_alloc_noobj_contig") == 0 ||
	    strcmp(name, "vm_page_alloc_contig") == 0)
		return (ivc_alloc_child);
	if (strcmp(name, "page_block_free") == 0)
		return (ivc_free_child);
	if (strcmp(name, "vm_page_reclaim_contig") == 0)
		return (ivc_reclaim_child);
	if (strcmp(name, "vm_map_insert") == 0 ||
	    strcmp(name, "vm_map_remove") == 0)
		return (ivc_map_child);
	if (strcmp(name, "vmspace_exec") == 0)
		return (ivc_exec_child);
	return (NULL);
}

/* Nonzero for every ID iface_vm_case_run owns. The dispatcher may skip its
 * own generic stage checkpoint for these: each case checkpoints itself. */
int
iface_vm_case_handles(const char *id)
{
	return (ivc_select(id) != NULL);
}

/* Publish FINISH after real native exit/reap, like the fd/VFS fixture
 * families. A real retirement callback also suppresses pre-acquisition
 * supervisor gates: FIXTURE/RUNNING belong to the live resources above. */
static int
ivc_retired(struct iface_context *ctx)
{
	return (iface_case_checkpoint(ctx, IFACE_CASE_FINISH));
}

int
iface_vm_case_run(const char *id, struct iface_context *ctx)
{
	iface_isolation_child_fn fn;

	fn = ivc_select(id);
	if (fn == NULL)
		return (ENOENT);
	/* The native allocators have no deadline: the owned child, not the
	 * ioctl thread, may sit inside them; the CLI wait is interruptible. */
	return (iface_isolation_run_retired(ctx, fn, ivc_retired));
}
