/* VM-only FreeBSD 11 physical fragmentation fixture. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/libkern.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/vmmeter.h>
#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>

#ifndef LKL_CORE_TEST
#define LKL_CORE_TEST 0
#endif
#if LKL_CORE_TEST != 1
#error "Physical fragmentation requires explicit LKL_CORE_TEST=1; VM only"
#endif

#define FRAGMENT_BLOCK_SIZE ((vm_paddr_t)16 * 1024)

static MALLOC_DEFINE(M_KLKL_FRAG, "klkl_frag", "VM fragmentation pins");

static int fragment_mib = 3584;
static int fragment_free_every = 4;
static int fragment_coverage = 1;
TUNABLE_INT("debug.klkl_fragment.mib", &fragment_mib);
TUNABLE_INT("debug.klkl_fragment.free_every", &fragment_free_every);
TUNABLE_INT("debug.klkl_fragment.coverage", &fragment_coverage);

struct fragment_counts {
	uint64_t requested_mib;
	uint64_t free_every;
	uint64_t coverage;
	uint64_t requested_pages;
	uint64_t allocated_pages;
	uint64_t fill_allocated_pages;
	uint64_t retained_pages;
	uint64_t freed_pages;
	uint64_t coverage_pins;
	uint64_t coverage_attempts;
	uint64_t coverage_failures;
	uint64_t coverage_passes;
	uint64_t coverage_blocks;
	uint64_t coverage_missing_blocks;
	uint64_t coverage_skipped_reserve;
	uint64_t fill_allocation_failures;
	uint64_t fill_stopped_reserve;
	uint64_t free_floor_pages;
	uint64_t free_pages_before;
	uint64_t free_pages_after;
};

static vm_page_t *fragment_pins;
static uint64_t fragment_capacity;
/* Latest pass owns this append range until the next sort or cleanup. */
static uint64_t fragment_last_start;
static uint64_t fragment_last_count;
static uint64_t fragment_last_pass;
static bool fragment_ready;
static struct sx fragment_operation_sx;
SX_SYSINIT(fragment_operation_lock, &fragment_operation_sx,
    "klkl fragment operation");
static struct fragment_counts fragment_result;
static struct mtx fragment_status_mtx;
MTX_SYSINIT(fragment_status_lock, &fragment_status_mtx,
    "klkl fragment status", MTX_DEF);

/* Publish only complete snapshots, including during concurrent load/unload. */
static int
fragment_status(SYSCTL_HANDLER_ARGS)
{
	struct fragment_counts c;
	char buffer[2048];
	int length;

	mtx_lock(&fragment_status_mtx);
	c = fragment_result;
	mtx_unlock(&fragment_status_mtx);
	length = snprintf(buffer, sizeof(buffer),
	    "{\"requested_mib\":%ju,\"free_every\":%ju,\"coverage\":%ju,"
	    "\"requested_pages\":%ju,\"allocated_pages\":%ju,"
	    "\"fill_allocated_pages\":%ju,\"retained_pages\":%ju,"
	    "\"freed_pages\":%ju,\"coverage_pins\":%ju,"
	    "\"coverage_attempts\":%ju,\"coverage_failures\":%ju,"
	    "\"coverage_passes\":%ju,"
	    "\"coverage_block_visits\":%ju,\"coverage_unpinned_visits\":%ju,"
	    "\"coverage_skipped_reserve\":%ju,"
	    "\"fill_allocation_failures\":%ju,\"fill_stopped_reserve\":%ju,"
	    "\"free_floor_pages\":%ju,\"free_pages_before\":%ju,"
	    "\"free_pages_after\":%ju,\"page_size\":%ju,"
	    "\"block_size\":%ju}",
	    (uintmax_t)c.requested_mib, (uintmax_t)c.free_every,
	    (uintmax_t)c.coverage, (uintmax_t)c.requested_pages,
	    (uintmax_t)c.allocated_pages, (uintmax_t)c.fill_allocated_pages,
	    (uintmax_t)c.retained_pages, (uintmax_t)c.freed_pages,
	    (uintmax_t)c.coverage_pins, (uintmax_t)c.coverage_attempts,
	    (uintmax_t)c.coverage_failures, (uintmax_t)c.coverage_passes,
	    (uintmax_t)c.coverage_blocks,
	    (uintmax_t)c.coverage_missing_blocks,
	    (uintmax_t)c.coverage_skipped_reserve,
	    (uintmax_t)c.fill_allocation_failures,
	    (uintmax_t)c.fill_stopped_reserve, (uintmax_t)c.free_floor_pages,
	    (uintmax_t)c.free_pages_before, (uintmax_t)c.free_pages_after,
	    (uintmax_t)PAGE_SIZE, (uintmax_t)FRAGMENT_BLOCK_SIZE);
	if (length < 0 || (size_t)length >= sizeof(buffer))
		return (EOVERFLOW);
	return (sysctl_handle_string(oidp, buffer, sizeof(buffer), req));
}

static int
fragment_last_sweep_pins(SYSCTL_HANDLER_ARGS)
{
	char buffer[128];
	uint64_t i;
	int error, length;

	/* Prevent a new sort, append, or unload while streaming the range. */
	sx_slock(&fragment_operation_sx);
	length = snprintf(buffer, sizeof(buffer),
	    "{\"coverage_pass\":%ju,\"added_pages\":%ju,"
	    "\"physical_addresses\":[",
	    (uintmax_t)fragment_last_pass, (uintmax_t)fragment_last_count);
	if (length < 0 || (size_t)length >= sizeof(buffer)) {
		error = EOVERFLOW;
		goto out;
	}
	error = SYSCTL_OUT(req, buffer, length);
	for (i = 0; error == 0 && i < fragment_last_count; i++) {
		length = snprintf(buffer, sizeof(buffer), "%s\"0x%jx\"",
		    i == 0 ? "" : ",",
		    (uintmax_t)VM_PAGE_TO_PHYS(
		    fragment_pins[fragment_last_start + i]));
		if (length < 0 || (size_t)length >= sizeof(buffer)) {
			error = EOVERFLOW;
			break;
		}
		error = SYSCTL_OUT(req, buffer, length);
	}
	if (error == 0)
		error = SYSCTL_OUT(req, "]}", sizeof("]}"));
out:
	sx_sunlock(&fragment_operation_sx);
	return (error);
}

static int fragment_sweep_sysctl(SYSCTL_HANDLER_ARGS);

SYSCTL_NODE(_debug, OID_AUTO, klkl_fragment, CTLFLAG_RD, 0,
    "VM-only physical fragmentation fixture");
SYSCTL_PROC(_debug_klkl_fragment, OID_AUTO, status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    fragment_status, "A", "Pinned-page counts; vm.phys_free is authoritative");
/* No CTLFLAG_ANYBODY: writes require the native sysctl root privilege. */
SYSCTL_PROC(_debug_klkl_fragment, OID_AUTO, sweep,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0,
    fragment_sweep_sysctl, "I", "Write 1 for one additional coverage pass");
SYSCTL_PROC(_debug_klkl_fragment, OID_AUTO, last_sweep_pins,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    fragment_last_sweep_pins, "A", "All physical pages added by the latest pass");

static u_int
fragment_free_pages(void)
{
	u_int count;

	mtx_lock(&vm_page_queue_free_mtx);
	count = vm_cnt.v_free_count;
	mtx_unlock(&vm_page_queue_free_mtx);
	return (count);
}

static u_int
fragment_free_floor(void)
{

	/* Use kernel policy, not a guessed reserve or an emergency class. */
	return (max(vm_cnt.v_free_target, vm_cnt.v_free_reserved));
}

static vm_page_t
fragment_fill_alloc(void)
{

	/*
	 * Unlike alloc_contig(), this FreeBSD 11 KPI never reclaims even
	 * unused reservations. It returns an unmanaged, no-object page.
	 * Leave DMA-only lists alone; coverage can pin their free blocks.
	 */
	return (vm_page_alloc_freelist(VM_FREELIST_DEFAULT,
	    VM_ALLOC_NORMAL | VM_ALLOC_WIRED | VM_ALLOC_NOWAIT));
}

static vm_page_t
fragment_page_alloc(vm_paddr_t low, vm_paddr_t high)
{

	/*
	 * FreeBSD 11's native no-object KPI. No VM_WAIT, WAITOK, retry, or
	 * explicit vm_page_reclaim_contig(). The KPI itself may break unused
	 * superpage reservations on a miss; it does not page out or sleep.
	 * NORMAL also enforces v_free_reserved atomically in the allocator.
	 * ZERO is unnecessary: these pages are never mapped or read.
	 */
	return (vm_page_alloc_contig(NULL, 0,
	    VM_ALLOC_NORMAL | VM_ALLOC_WIRED | VM_ALLOC_NOOBJ |
	    VM_ALLOC_NOBUSY | VM_ALLOC_NOWAIT, 1, low, high,
	    PAGE_SIZE, 0, VM_MEMATTR_DEFAULT));
}

static void
fragment_page_free(vm_page_t page)
{

	vm_page_lock(page);
	vm_page_unwire(page, PQ_NONE);
	vm_page_unlock(page);
	vm_page_free(page);
}

static void
fragment_cleanup(struct fragment_counts *c)
{

	while (c->retained_pages != 0)
		fragment_page_free(fragment_pins[--c->retained_pages]);
	free(fragment_pins, M_KLKL_FRAG);
	fragment_pins = NULL;
	fragment_capacity = 0;
	fragment_last_start = 0;
	fragment_last_count = 0;
	fragment_last_pass = 0;
}

static int
fragment_compare(const void *left, const void *right)
{
	vm_paddr_t a, b;

	a = VM_PAGE_TO_PHYS(*(vm_page_t const *)left);
	b = VM_PAGE_TO_PHYS(*(vm_page_t const *)right);
	return ((a > b) - (a < b));
}

/* Caller holds fragment_operation_sx exclusively, including on load. */
static int
fragment_cover(struct fragment_counts *c)
{
	vm_paddr_t start, end, block, block_end, low, high;
	vm_page_t page;
	uint64_t original_kept, cursor;
	size_t range;
	int error;

	/* Sorting invalidates the previous pass's append range. */
	fragment_last_start = c->retained_pages;
	fragment_last_count = 0;
	/* Include every previous sweep's pins in the sorted coverage index. */
	if (c->retained_pages > 1)
		qsort(fragment_pins, (size_t)c->retained_pages,
		    sizeof(*fragment_pins), fragment_compare);
	original_kept = c->retained_pages;
	cursor = 0;
	error = 0;
	c->coverage_passes++;
	fragment_last_pass = c->coverage_passes;
	/*
	 * Walk real RAM, including partial boundary blocks, never holes.
	 * Ascending order lets a constrained npages=1 request split a free
	 * buddy head before moving to the next 16KiB block. Do not ask for
	 * an aligned four-page run: precisely those runs must disappear.
	 */
	for (range = 0; phys_avail[range + 1] != 0; range += 2) {
		start = phys_avail[range];
		end = phys_avail[range + 1];
		for (block = rounddown2(start, FRAGMENT_BLOCK_SIZE);
		    block < end; block = block_end) {
			block_end = block + FRAGMENT_BLOCK_SIZE;
			if (block_end < block) {
				error = EOVERFLOW;
				goto out;
			}
			c->coverage_blocks++;
			while (cursor < original_kept &&
			    VM_PAGE_TO_PHYS(fragment_pins[cursor]) < block)
				cursor++;
			if (cursor < original_kept &&
			    VM_PAGE_TO_PHYS(fragment_pins[cursor]) < block_end)
				continue;
			/* Adjacent phys_avail ranges can share a block. */
			if (c->coverage_pins != 0 &&
			    rounddown2(VM_PAGE_TO_PHYS(
			    fragment_pins[c->retained_pages - 1]),
			    FRAGMENT_BLOCK_SIZE) == block)
				continue;
			c->free_floor_pages = fragment_free_floor();
			if (fragment_free_pages() <= c->free_floor_pages) {
				c->coverage_skipped_reserve++;
				c->coverage_missing_blocks++;
				continue;
			}
			if (c->retained_pages >= fragment_capacity) {
				error = ENOSPC;
				goto out;
			}
			low = MAX(block, start);
			high = MIN(block_end, end); /* Exclusive upper bound. */
			c->coverage_attempts++;
			page = fragment_page_alloc(low, high);
			if (page == NULL) {
				c->coverage_failures++;
				c->coverage_missing_blocks++;
				continue;
			}
			fragment_pins[c->retained_pages++] = page;
			c->allocated_pages++;
			c->coverage_pins++;
			fragment_last_count++;
		}
	}
out:
	c->free_pages_after = fragment_free_pages();
	return (error);
}

static int
fragment_sweep_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct fragment_counts counts;
	int value, error;

	value = 0;
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (value != 1)
		return (EINVAL);
	sx_xlock(&fragment_operation_sx);
	if (!fragment_ready) {
		sx_xunlock(&fragment_operation_sx);
		return (ENXIO);
	}
	mtx_lock(&fragment_status_mtx);
	counts = fragment_result;
	mtx_unlock(&fragment_status_mtx);
	if (!counts.coverage) {
		sx_xunlock(&fragment_operation_sx);
		return (EOPNOTSUPP);
	}
	error = fragment_cover(&counts);
	/* Even a failed sweep keeps all pins and publishes actual changes. */
	mtx_lock(&fragment_status_mtx);
	fragment_result = counts;
	mtx_unlock(&fragment_status_mtx);
	sx_xunlock(&fragment_operation_sx);
	return (error);
}

static int
fragment_prepare(struct fragment_counts *c)
{
	vm_paddr_t start, end, previous_end;
	vm_page_t page;
	uint64_t blocks, capacity, fill_limit, i, kept;
	size_t range;
	u_int free_count;

	if (fragment_mib <= 0 || fragment_free_every < 2 ||
	    (fragment_coverage != 0 && fragment_coverage != 1))
		return (EINVAL);
	if (PAGE_SIZE > FRAGMENT_BLOCK_SIZE ||
	    FRAGMENT_BLOCK_SIZE % PAGE_SIZE != 0 || physmem <= 0)
		return (EOPNOTSUPP);
	c->requested_mib = fragment_mib;
	c->free_every = fragment_free_every;
	c->coverage = fragment_coverage;
	c->requested_pages = c->requested_mib * 1024 * 1024 / PAGE_SIZE;

	/* Bound metadata by real RAM, not the highest address or a tunable. */
	blocks = 0;
	previous_end = 0;
	for (range = 0; phys_avail[range + 1] != 0; range += 2) {
		start = phys_avail[range];
		end = phys_avail[range + 1];
		if (start >= end || start < previous_end ||
		    (start & PAGE_MASK) != 0 || (end & PAGE_MASK) != 0)
			return (EINVAL);
		blocks += (end - 1) / FRAGMENT_BLOCK_SIZE -
		    start / FRAGMENT_BLOCK_SIZE + 1;
		previous_end = end;
	}
	if (blocks == 0)
		return (ENXIO);
	c->free_floor_pages = fragment_free_floor();
	free_count = fragment_free_pages();
	c->free_pages_before = free_count;
	fill_limit = MIN(c->requested_pages, (uint64_t)physmem);
	fill_limit = MIN(fill_limit, free_count > c->free_floor_pages ?
	    free_count - c->free_floor_pages : 0);
	capacity = fill_limit + (fragment_coverage ? blocks : 0);
	if (capacity < fill_limit || capacity > SIZE_MAX / sizeof(*fragment_pins))
		return (EOVERFLOW);
	if (capacity != 0) {
		/* All pin metadata is allocated before applying page pressure. */
		fragment_pins = malloc((size_t)capacity * sizeof(*fragment_pins),
		    M_KLKL_FRAG, M_NOWAIT);
		if (fragment_pins == NULL)
			return (ENOMEM);
	}
	fragment_capacity = capacity;

	for (i = 0; i < fill_limit; i++) {
		c->free_floor_pages = fragment_free_floor();
		if (fragment_free_pages() <= c->free_floor_pages) {
			c->fill_stopped_reserve = 1;
			break;
		}
		page = fragment_fill_alloc();
		if (page == NULL) {
			c->fill_allocation_failures++;
			break;
		}
		fragment_pins[c->retained_pages++] = page;
		c->allocated_pages++;
		c->fill_allocated_pages++;
	}
	if (fill_limit < MIN(c->requested_pages, (uint64_t)physmem))
		c->fill_stopped_reserve = 1;
	if (c->retained_pages > 1)
		qsort(fragment_pins, (size_t)c->retained_pages,
		    sizeof(*fragment_pins), fragment_compare);
	kept = 0;
	for (i = 0; i < c->fill_allocated_pages; i++) {
		if ((i + 1) % c->free_every == 0) {
			fragment_page_free(fragment_pins[i]);
			c->freed_pages++;
		} else
			fragment_pins[kept++] = fragment_pins[i];
	}
	c->retained_pages = kept;
	if (fragment_coverage)
		return (fragment_cover(c));
	c->free_pages_after = fragment_free_pages();
	/* allocated_pages == retained_pages + freed_pages, including sweep. */
	return (0);
}

static int
fragment_event(module_t module, int event, void *argument)
{
	struct fragment_counts counts;
	int error;

	(void)module;
	(void)argument;
	bzero(&counts, sizeof(counts));
	switch (event) {
	case MOD_LOAD:
		sx_xlock(&fragment_operation_sx);
		error = fragment_prepare(&counts);
		if (error != 0) {
			fragment_cleanup(&counts);
			sx_xunlock(&fragment_operation_sx);
			return (error);
		}
		mtx_lock(&fragment_status_mtx);
		fragment_result = counts;
		mtx_unlock(&fragment_status_mtx);
		fragment_ready = true;
		sx_xunlock(&fragment_operation_sx);
		return (0);
	case MOD_UNLOAD:
		sx_xlock(&fragment_operation_sx);
		fragment_ready = false;
		mtx_lock(&fragment_status_mtx);
		counts = fragment_result;
		bzero(&fragment_result, sizeof(fragment_result));
		mtx_unlock(&fragment_status_mtx);
		fragment_cleanup(&counts);
		sx_xunlock(&fragment_operation_sx);
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t fragment_module = {
	"klkl_fragment", fragment_event, NULL
};
DECLARE_MODULE(klkl_fragment, fragment_module, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
MODULE_VERSION(klkl_fragment, 1);
