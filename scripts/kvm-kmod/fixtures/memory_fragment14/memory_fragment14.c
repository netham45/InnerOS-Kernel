/* VM-only FreeBSD 14 physical fragmentation fixture (the 11.4 fixture, memory_fragment, uses 11-only KPIs).
 *
 * kldload wires every free page the kernel will hand out (NOWAIT, so the page-daemon reserve is untouched), sorts them by physical address and frees
 * all but every STRIDE-th one.  The guest is left with >95% of its memory free but no free run longer than STRIDE-1 pages: with the default stride
 * of 64 there are no 1 MiB runs (256 pages) while 16 KiB runs (4 pages) are plentiful.  That is exactly the state in which
 * vm_page_alloc_noobj_contig(VM_ALLOC_WAITOK) never returns: free pages are above the minimum, so vm_wait_domain() returns at once, and no run exists.
 * kldunload releases every pin.  Test VMs only: refuses to load without LKL_CORE_TEST=1.
 *
 * Tunable debug.klkl_frag14.stride (pages, >=2, default 64); read-only sysctl debug.klkl_frag14.status.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/libkern.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/vmmeter.h>
#include <sys/sysctl.h>
#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>
#include <vm/vm_pagequeue.h>

#ifndef LKL_CORE_TEST
#define LKL_CORE_TEST 0
#endif
#if LKL_CORE_TEST != 1
#error "Physical fragmentation requires explicit LKL_CORE_TEST=1; VM only"
#endif

static MALLOC_DEFINE(M_KLKL_FRAG14, "klkl_frag14", "VM fragmentation pins");

static int stride = 64;
TUNABLE_INT("debug.klkl_frag14.stride", &stride);

static vm_page_t *pins;
static u_long npins, nwired, nfreed, free_before, free_after;

static int
cmp_pa(const void *a, const void *b)
{
	vm_paddr_t x = VM_PAGE_TO_PHYS(*(const vm_page_t *)a), y = VM_PAGE_TO_PHYS(*(const vm_page_t *)b);

	return (x < y ? -1 : x > y);
}

static void
release_pins(void)
{
	u_long i;

	for (i = 0; i < npins; i++) {
		(void)vm_page_unwire_noq(pins[i]);
		vm_page_free(pins[i]);
	}
	free(pins, M_KLKL_FRAG14);
	pins = NULL;
	npins = 0;
}

static int
frag_load(void)
{
	vm_page_t m, *all;
	u_long cap, i, n = 0, kept = 0;

	if (stride < 2)
		return (EINVAL);
	free_before = vm_free_count();
	cap = free_before + 1024;
	all = malloc(cap * sizeof(*all), M_KLKL_FRAG14, M_WAITOK | M_ZERO);
	while (n < cap && (m = vm_page_alloc_noobj(VM_ALLOC_WIRED | VM_ALLOC_NOWAIT)) != NULL)
		all[n++] = m;
	nwired = n;
	qsort(all, n, sizeof(*all), cmp_pa);
	for (i = 0; i < n; i++) {
		if (i % (u_long)stride == 0) {
			all[kept++] = all[i];
			continue;
		}
		(void)vm_page_unwire_noq(all[i]);
		vm_page_free(all[i]);
		nfreed++;
	}
	pins = all;
	npins = kept;
	free_after = vm_free_count();
	printf("klkl_frag14: wired %lu, pinned %lu (stride %d), freed %lu; free pages %lu -> %lu\n", nwired, npins, stride, nfreed, free_before, free_after);
	return (0);
}

static int
status_sysctl(SYSCTL_HANDLER_ARGS)
{
	char buf[200];

	snprintf(buf, sizeof(buf), "wired=%lu pinned=%lu stride=%d freed=%lu free_before=%lu free_after=%lu free_now=%lu\n", nwired, npins, stride, nfreed,
	    free_before, free_after, (u_long)vm_free_count());
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}
SYSCTL_PROC(_debug, OID_AUTO, klkl_frag14_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0, status_sysctl, "A", "fragmentation fixture state");

static int
frag_modevent(module_t mod, int what, void *arg)
{
	(void)mod;
	(void)arg;
	switch (what) {
	case MOD_LOAD:
		return (frag_load());
	case MOD_UNLOAD:
		release_pins();
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t frag_mod = { "klkl_frag14", frag_modevent, NULL };
DECLARE_MODULE(klkl_frag14, frag_mod, SI_SUB_KLD, SI_ORDER_ANY);
