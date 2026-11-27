/* Host test of the native contiguous-run retry ladder (kmod/lkl_loader/lkl_pagealloc.h) against a model of the FreeBSD allocator.
 *
 * The model reproduces the property that wedged lkl-task on a fragmented 14.4 guest: with free pages above the minimum but no run of the requested
 * size, a WAITOK allocation never returns (vm_wait_domain returns at once and the search is retried).  The ladder must never rely on that: it only
 * ever asks for NOWAIT attempts, and it terminates with NULL after a bounded number of calls whatever the allocator answers. */
#include <stdio.h>
#include <stddef.h>
#include "../kmod/lkl_loader/lkl_pagealloc.h"

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

struct model {
	int allocs, reclaims, waits;
	int run_after_alloc;     /* attempt number (1-based) from which a run exists; 0 = never (fragmented, nothing reclaimable) */
	int reclaim_result;      /* what reclaim reports: 0 reclaimed, nonzero none */
	int wait_aborts;         /* wait reports cancellation */
	int blocking_calls;      /* would a call have blocked forever: the WAITOK model */
	int free_above_min;      /* the situation in which WAITOK livelocks */
	unsigned long free_count; /* progress(): the free page count */
	unsigned long daemon_adds; /* pages the "page daemon" frees per wait (0 = never runs) */
	int daemon_runs;          /* waits after which the daemon stops freeing (0 = unlimited) */
	int daemon_period;        /* the daemon frees only on every Nth wait and rests in between (the 14.4 pwait rest); 0 = every wait */
	int progresses;
};

static int token;

static void *m_alloc(void *c)
{
	struct model *m = c;

	m->allocs++;
	return (m->run_after_alloc != 0 && m->allocs >= m->run_after_alloc) ? &token : NULL;
}
static int m_reclaim(void *c) { struct model *m = c; m->reclaims++; return m->reclaim_result; }
static int m_wait(void *c)
{
	struct model *m = c;

	m->waits++;
	if ((m->daemon_runs == 0 || m->waits <= m->daemon_runs) && (m->daemon_period == 0 || m->waits % m->daemon_period == 0))
		m->free_count += m->daemon_adds;
	return m->wait_aborts;
}
static unsigned long m_progress(void *c) { struct model *m = c; m->progresses++; return m->free_count; }

/* The model of what the OLD 14.4 code did: one WAITOK call.  It returns only when a run exists; otherwise it spins (counted, and cut off). */
static void *old_waitok_alloc(struct model *m, int spin_limit)
{
	int spins;

	for (spins = 0; spins < spin_limit; spins++) {
		m->allocs++;
		if (m->run_after_alloc != 0 && m->allocs >= m->run_after_alloc)
			return &token;
		if (!m->free_above_min)
			return NULL;     /* true shortage: sleeps in vm_wait, then returns to retry; modelled as a failure */
	}
	m->blocking_calls++;             /* never returned: the livelock */
	return NULL;
}

int main(void)
{
	struct model m;
	void *r;

	/* The livelock model itself: healthy free count, no run => the old call never returns (this is the defect). */
	m = (struct model){ .run_after_alloc = 0, .free_above_min = 1 };
	r = old_waitok_alloc(&m, 100000);
	CHECK(r == NULL && m.blocking_calls == 1 && m.allocs == 100000);

	/* First attempt succeeds: one alloc, nothing else. */
	m = (struct model){ .run_after_alloc = 1 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, NULL);
	CHECK(r == &token && m.allocs == 1 && m.reclaims == 0 && m.waits == 0);

	/* Fragmented, no run ever, reclaim finds nothing: bounded and NULL (the caller then falls back to a smaller block). */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 1, .free_above_min = 1 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, NULL);
	CHECK(r == NULL && m.allocs == LKL_PAGE_RETRIES + 1 && m.reclaims == LKL_PAGE_RETRIES && m.waits == LKL_PAGE_RETRIES);

	/* Reclaim reports success each time but the run never materialises: still bounded, and no wait is taken after a successful reclaim. */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 0 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, NULL);
	CHECK(r == NULL && m.allocs == LKL_PAGE_RETRIES + 1 && m.reclaims == LKL_PAGE_RETRIES && m.waits == 0);

	/* A run appears after the second reclaim: three attempts, success. */
	m = (struct model){ .run_after_alloc = 3, .reclaim_result = 0 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, NULL);
	CHECK(r == &token && m.allocs == 3 && m.reclaims == 2 && m.waits == 0);

	/* A run appears only after the page daemon has run (wait before the retry): success on the last permitted attempt. */
	m = (struct model){ .run_after_alloc = LKL_PAGE_RETRIES + 1, .reclaim_result = 1 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, NULL);
	CHECK(r == &token && m.allocs == LKL_PAGE_RETRIES + 1 && m.waits == LKL_PAGE_RETRIES);

	/* A cancelled wait aborts at once with NULL, no further attempt. */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 1, .wait_aborts = 1 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, NULL);
	CHECK(r == NULL && m.allocs == 1 && m.reclaims == 1 && m.waits == 1);

	/* Never a wait while a reclaim keeps producing runs (a cancelled wait cannot even be reached). */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 0, .wait_aborts = 1 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, NULL);
	CHECK(r == NULL && m.waits == 0);

	/* Patience phase.  The page daemon is slow: the run exists only after 20 waits and the free count rises on each.  The quick phase gives up after 3 waits, the
	 * patience phase carries on and succeeds, within LKL_PAGE_PATIENCE. */
	m = (struct model){ .run_after_alloc = 4 + 20, .reclaim_result = 1, .daemon_adds = 100, .free_count = 5 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, m_progress);
	CHECK(r == &token && m.waits == LKL_PAGE_RETRIES + 20 && m.allocs == 4 + 20);

	/* The same slow daemon, but the quick-phase ladder alone (no progress callback) fails, which is the defect. */
	m = (struct model){ .run_after_alloc = 4 + 20, .reclaim_result = 1, .daemon_adds = 100, .free_count = 5 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, NULL);
	CHECK(r == NULL && m.waits == LKL_PAGE_RETRIES);

	/* A true shortage: the free count never rises.  Same cost as before plus LKL_PAGE_STALLS pauses; NULL. */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 1, .daemon_adds = 0, .free_count = 5 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, m_progress);
	CHECK(r == NULL && m.waits == LKL_PAGE_RETRIES + LKL_PAGE_STALLS && m.allocs == LKL_PAGE_RETRIES + 1 + LKL_PAGE_STALLS);

	/* The daemon frees pages forever but the run never forms (fragmented): bounded by LKL_PAGE_PATIENCE pauses, never unbounded. */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 1, .daemon_adds = 100, .free_count = 5 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, m_progress);
	CHECK(r == NULL && m.waits == LKL_PAGE_RETRIES + LKL_PAGE_PATIENCE);

	/* The daemon frees for a while, then runs dry: stops after LKL_PAGE_STALLS pauses without progress. */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 1, .daemon_adds = 100, .daemon_runs = 10, .free_count = 5 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, m_progress);
	CHECK(r == NULL && m.waits == 10 + LKL_PAGE_STALLS);

	/* The 14.4 page daemon rests 100 ms (10 pauses) after a scan that missed its target: it frees on one pause in 11 and the run forms after the third such
	 * burst.  The stall limit must span the rest (this was the BOOT ENOMEM: a 3-pause limit gave up inside it). */
	m = (struct model){ .run_after_alloc = 4 + 33, .reclaim_result = 1, .daemon_adds = 100, .daemon_period = 11, .free_count = 5 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, m_progress);
	CHECK(r == &token && m.waits == LKL_PAGE_RETRIES + 33 && LKL_PAGE_STALLS > 11);

	/* The 11.4 page daemon rests 500 ms (50 pauses, VM_INACT_SCAN_RATE 2) and is not woken by pagedaemon_wakeup(): it frees on one pause in 51.  A request that needs one burst
	 * waits up to 51 pauses without a rise of the free count.  With the 14.4 limits (25 stall pauses) this gave up (the intermittent K0-pagecache BOOT ENOMEM); the 11.x limits
	 * (compiled when __FreeBSD_version < 1400000, test build 2) must span it. */
	m = (struct model){ .run_after_alloc = 4 + 51, .reclaim_result = 1, .daemon_adds = 100, .daemon_period = 51, .free_count = 5 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, m_progress);
#ifdef LKL_TEST_TIER11
	CHECK(r == &token && m.waits == LKL_PAGE_RETRIES + 51 && LKL_PAGE_STALLS > 51 + 10 && LKL_PAGE_PATIENCE > LKL_PAGE_STALLS + 50);
#else
	CHECK(r == NULL);               /* the 14.4 constants cannot span a 500 ms rest: that is why 11.x has its own */
#endif

	/* A cancelled pause in the patience phase aborts at once. */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 1, .daemon_adds = 100, .free_count = 5 };
	m.wait_aborts = 1;
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, m_progress);
	CHECK(r == NULL && m.waits == 1);

	/* A reclaim that succeeds in the patience phase skips the pause and retries at once; bounded by LKL_PAGE_PATIENCE rounds whose progress reads stall. */
	m = (struct model){ .run_after_alloc = 0, .reclaim_result = 0, .free_count = 5 };
	r = lkl_page_ladder(&m, m_alloc, m_reclaim, m_wait, m_progress);
	CHECK(r == NULL && m.waits == 0 && m.reclaims == LKL_PAGE_RETRIES + LKL_PAGE_STALLS);

	printf("{\"test\":\"core_pagealloc_ladder_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", checks, failures, failures != 0);
	return failures != 0;
}
