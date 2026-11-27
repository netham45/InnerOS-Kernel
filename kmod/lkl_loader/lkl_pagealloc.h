#ifndef LKL_PAGEALLOC_H
#define LKL_PAGEALLOC_H

/*
 * The bounded retry ladder of the native contiguous page-run allocator (native_page_block_alloc in lkl_tables.c).  Pure C with callbacks so a host
 * test can drive it with a model of the FreeBSD allocator; it contains no kernel types.
 *
 * Why it exists.  FreeBSD 14.4 vm_page_alloc_noobj_contig(VM_ALLOC_WAITOK) loops until it succeeds: when the free page count is above the minimum
 * but no run of the requested size/alignment exists, vm_domain_alloc_fail() -> vm_wait_domain() returns at once and vm_page_find_contig_domain() is
 * retried, forever and without ever returning NULL.  The caller's smaller-block fallback was therefore unreachable and lkl-task spun for 30+ minutes
 * on a fragmented guest.  The ladder is the kernel's own bounded shape (kmem_alloc_contig_pages): allocate with NOWAIT, then reclaim a run, and pause
 * for the page daemon only when reclaiming could not make one; at most three retries.  The pause is a TIMED sleep (~10 ms), never vm_wait()/VM_WAIT:
 * those sleep with no timeout and cannot be cancelled (11.4 _vm_wait -> pagedaemon_wait without PCATCH), so a count bound alone would not bound time.
 * Quick phase worst case: 4 NOWAIT attempts, 3 reclaim scans, 3 x 10 ms.  The caller's smaller-run fallback then takes over.
 *
 * alloc(ctx)         one NOWAIT attempt; returns the run or NULL.  Never blocks.
 * reclaim(ctx)   try to make a run available; returns 0 when a run was reclaimed (retry at once), nonzero when none could be (a wait is due).
 * wait(ctx)         one bounded timed pause for the page daemon (it wakes the daemon first); returns nonzero to abort the allocation (cancelled before the pause).
 * progress(ctx)  the free page count, or NULL for the quick retries only.
 * Calls without progress: at most LKL_PAGE_RETRIES + 1 alloc, LKL_PAGE_RETRIES reclaim, LKL_PAGE_RETRIES wait.  With progress the patience phase below adds at most
 * LKL_PAGE_PATIENCE alloc/reclaim/wait rounds, and only while the free count rises.
 */
#define LKL_PAGE_RETRIES 3
/*
 * Patience phase (v16.3, found on a 4 GiB 14.4 guest whose free list was a third of the RAM and whose other two thirds were clean page cache: BOOT failed with ENOMEM after
 * 664 MB, the page daemon never having run).  FreeBSD wakes the page daemon only when a SUCCESSFUL allocation takes the free count below its wakeup threshold, never for a
 * failed NOWAIT one (vm_domain_alloc_fail only counts the deficit, vm_page.c), and the daemon then needs scheduling time and a scan.  An allocator that never sleeps can
 * drain the free list to the reserve faster than the daemon frees pages and fail while hundreds of thousands of reclaimable pages exist.  After the quick retries the ladder
 * therefore keeps going while the free page count (progress()) is RISING: each round it reclaims a run, asks the page daemon explicitly (wait() wakes it) and pauses a
 * bounded time.  It gives up after LKL_PAGE_STALLS consecutive pauses without progress or LKL_PAGE_PATIENCE pauses in all, so the worst case per request is
 * LKL_PAGE_PATIENCE x 10 ms and never unbounded (never vm_wait()).  The stall limit is time, not count, and must exceed the page daemon's own rest: 14.4
 * vm_pageout_worker, after a scan that missed its target, does pause("pwait", hz / VM_INACT_SCAN_RATE) = 100 ms and cannot be woken meanwhile (measured: 45 ms scan,
 * then 100 ms rest; a 3-pause stall limit gave up inside the rest and failed BOOT).  25 pauses = 250 ms = 2.5 rests.  A true shortage (nothing reclaimable) costs one
 * extra 250 ms per failing request, once, since the caller then fails BOOT.  progress == NULL disables the phase (the old behaviour).
 */
/*
 * 11.x rest (K0-pagecache second BOOT, FreeBSD 11.4, 2 GiB shmem_init step 3 ENOMEM at 28,937 of 131,072 blocks with ~126k free and ~736k inactive pages; intermittent: seen on
 * 919c81337 and 7587c6b6, a fresh-VM retry of the same blob passes).  11.4's vm_pageout_worker (sys/vm/vm_pageout.c, VM_INACT_SCAN_RATE = 2) rests with
 * pause("pwait", hz / VM_INACT_SCAN_RATE) = 500 ms after a scan that missed its target, and pagedaemon_wakeup() cannot end that pause (it only wakes the "psleep" sleep).
 * One scan frees at most the paging target (v_free_target ~ 4 * v_free_min + reserved, about 21k pages = 80 MB on a 4 GiB guest), which a page-at-a-time BOOT consumes in
 * ~100 ms, so BOOT hits the rest again and again and gives up whenever the rest falls on a 25-pause (250 ms) stall window.  The stall limit must therefore exceed the REST plus a
 * scan on 11.x (500 ms + ~50 ms): 75 pauses = 750 ms; the patience (total pauses per request) must cover it with room: 150.  14.4 keeps 25/100 (rest 100 ms).  The worst
 * case of a true shortage on 11.x is one extra 750 ms per failing request, once, since the caller then fails BOOT.
 */
#ifndef LKL_PAGE_STALLS
#if defined(__FreeBSD_version) && __FreeBSD_version < 1400000
#define LKL_PAGE_PATIENCE 150
#define LKL_PAGE_STALLS 75
#else
#define LKL_PAGE_PATIENCE 100
#define LKL_PAGE_STALLS 25
#endif
#endif

static inline void *
lkl_page_ladder(void *ctx, void *(*alloc)(void *), int (*reclaim)(void *), int (*wait)(void *), unsigned long (*progress)(void *))
{
	void *run;
	unsigned long last, now;
	int tries, stalls = 0;

	for (tries = 0;; tries++) {
		run = alloc(ctx);
		if (run != NULL || tries == LKL_PAGE_RETRIES)
			break;
		if (reclaim(ctx) != 0 && wait(ctx) != 0)
			return (NULL);
	}
	if (run != NULL || progress == NULL)
		return (run);
	last = progress(ctx);
	for (tries = 0; tries < LKL_PAGE_PATIENCE; tries++) {
		if (reclaim(ctx) != 0 && wait(ctx) != 0)
			return (NULL);
		run = alloc(ctx);
		if (run != NULL)
			return (run);
		now = progress(ctx);
		if (now > last)
			stalls = 0;
		else if (++stalls >= LKL_PAGE_STALLS)
			return (NULL);
		last = now;
	}
	return (NULL);
}

#endif
