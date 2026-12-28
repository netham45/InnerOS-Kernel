/* All FreeBSD headers and version-specific KPI adaptations stay here. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/callout.h>
#include <sys/signalvar.h>
#include <sys/ucred.h>
#include <sys/sysent.h>
#include <sys/syscallsubr.h>
#include <sys/kthread.h>
#include <sys/sched.h>
#include <sys/pcpu.h>
#include <sys/smp.h>
#include <sys/uio.h>
#include <sys/bio.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/malloc.h>
#include <sys/capsicum.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/protosw.h>
#include <net/vnet.h>
#include <sys/mbuf.h>
#include <sys/mman.h>
#include <sys/event.h>
#include <netinet/in.h>
#include <geom/geom.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>
#include <vm/vm_map.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_pageout.h>
#include <sys/vmmeter.h>
#if __FreeBSD_version >= 1400000
#include <vm/vm_pagequeue.h>
#endif
#include <machine/pcb.h>
#include <machine/frame.h>
#include <machine/trap.h>
#include <machine/md_var.h>
#include <machine/sysarch.h>
#include <machine/fpu.h>
#include <sys/sysctl.h>
#include "lkl_loader.h"
#include "lkl_host_backend.h"
#include "lkl_wake_first.h"
#include "lkl_pagealloc.h"
#include "lkl_compat110.h"	/* stock FreeBSD 11.0 adapters, selected at compile time (nothing on 11.4 / 14.4) */
#include "../../kernel/arch/lkl/include/uapi/asm/host_ops.h"

#if LKL_CORE_TEST && __FreeBSD_version >= 1400000
/*
 * The console's CPU sharing (docs/PS5_GUEST_PRIORITY.md), for tests: ULE favours whoever slept, so waits that the console has don't show here.
 * With kern.lkl_loader.console_sched=1 in the kernel's environment before the module is loaded, computing guest threads have one priority and take
 * turns, a token holder is ahead of them and a woken thread is not; with 2, which can be set at any time, it is where lkl_wake_first() allows it.
 * Also needed: kern.sched.preempt_thresh=223 (a better thread interrupts at once) and kern.sched.slice=1 (turns of 8 ms; the console's have 4).
 * The levels are just above ULE's timeshare range, worse than FreeBSD's own kernel threads.
 */
#define CONSOLE_COMPUTE	PRI_MIN_TIMESHARE
#define CONSOLE_WAKE	(PRI_MIN_TIMESHARE - 1)
#define CONSOLE_RT	(PRI_MIN_TIMESHARE - 2)
#define CONSOLE_HOLDER	(PRI_MIN_TIMESHARE - 3)
SYSCTL_DECL(_kern_lkl_loader);
static int console_sched;
SYSCTL_INT(_kern_lkl_loader, OID_AUTO, console_sched, CTLFLAG_RWTUN,
    &console_sched, 0, "Guest threads share CPUs as on the console (1), and woken ones go first (2)");
static struct lkl_wake_line console_line[MAXCPU];
static unsigned long long console_woke[4096];	/* by thread id: when it had a token again after it woke first */

/* The sites are those of the kernel's host operation (host_ops.h); core/target/ps5/ps5_pri.c is the console's own. */
static void
native_sleep_pri(int site)
{
	struct thread *td = curthread;
	unsigned long long *woke = &console_woke[td->td_tid % nitems(console_woke)], now, ran;

	if ((td->td_proc->p_flag & P_SYSTEM) != 0)
		return;
	thread_lock(td);
	if (site < 7) {
		if (td->td_priority == CONSOLE_WAKE)
			*woke = rdtsc();
		if (td->td_lend_user_pri > CONSOLE_COMPUTE)
			sched_lend_user_prio(td, CONSOLE_COMPUTE);
		if (td->td_priority > CONSOLE_HOLDER)
			sched_lend_prio(td, CONSOLE_HOLDER);
		thread_unlock(td);
		return;
	}
	if ((td->td_flags & TDF_BORROWING) == 0) {
		thread_unlock(td);
		return;
	}
	now = rdtsc();
	ran = site >= 8 && *woke != 0 ? now - *woke : 0;
	if (site >= 8)
		*woke = 0;
	if (site >= 8 && console_sched == 2 && td->td_user_pri == CONSOLE_COMPUTE &&
	    lkl_wake_first(&console_line[PCPU_GET(cpuid)], now, ran, sched_runnable(), site == 8)) {
		sched_lend_prio(td, CONSOLE_WAKE);
		thread_unlock(td);
		return;
	}
	sched_unlend_prio(td, PRI_MAX);
	if (site == 7 && sched_runnable())
		mi_switch(SW_INVOL | SWT_REMOTEPREEMPT | SW_PREEMPT);	/* a better thread in line runs; without one this thread goes on */
	else
		thread_unlock(td);
}
#endif

/*
 * Guest priorities use the FreeBSD ULE timeshare class only: native
 * realtime (8..39) would outrank FreeBSD's own kernel workers (40..55).
 * Negative nice and PI/RT are persistent per-thread user-priority lends.
 * Positive nice is best effort: ULE recomputes td_base_user_pri using the
 * shared native process's p_nice at its next interactivity update.
 */
static unsigned
native_guest_user_prio(unsigned guest)
{
	static const struct {
		unsigned first, last, best, worst;
	} map[] = {
		{ 1, 101, PRI_MIN_TIMESHARE, PRI_MIN_TIMESHARE },
		{ 200, 219, PRI_MIN_TIMESHARE, PRI_MIN_TIMESHARE + 38 },
		{ 220, 220, PRI_MAX_TIMESHARE, PRI_MAX_TIMESHARE },
		{ 221, 239, PRI_MIN_TIMESHARE + 98, PRI_MIN_TIMESHARE + 136 },
		{ 240, 240, PRI_MAX_TIMESHARE, PRI_MAX_TIMESHARE },
	};
	unsigned i;

	for (i = 0; i < nitems(map); ++i) {
		if (guest >= map[i].first && guest <= map[i].last) {
			if (map[i].first == map[i].last)
				return (map[i].best);
			return (map[i].best + (guest - map[i].first) *
			    (map[i].worst - map[i].best) /
			    (map[i].last - map[i].first));
		}
	}
	return (PRI_MAX_TIMESHARE);
}

static unsigned
native_guest_priority_apply(void *target, unsigned native_tid, int native_pid,
    struct lkl_host_priority *wanted)
{
	struct thread *td;
	struct proc *p;
	unsigned guest, priority;

	if (native_tid == 0 || native_pid <= 0)
		return (0);
	/* tdfind returns with PROC_LOCK held, which pins the thread against
	 * unlink/free.  The cached endpoint td is only an identity check:
	 * SIGKILL can exit without passing the vec EXIT hook. */
	td = tdfind((lwpid_t)native_tid, (pid_t)native_pid);
	if (td == NULL)
		return (0);
	p = td->td_proc;
	if (td != target) {
		PROC_UNLOCK(p);
		return (0);
	}
	thread_lock(td);
	/* Snapshot only AFTER taking the native lock: a late deboost cannot
	 * overwrite a newer boost delivered by the waking thread. */
	guest = __atomic_load_n(&wanted->requested, __ATOMIC_ACQUIRE);
	if (guest < 1 || (guest > 101 && guest < 200) || guest > 240 ||
	    td->td_pri_class != PRI_TIMESHARE) {
		thread_unlock(td);
		PROC_UNLOCK(p);
		return (0);
	}
	if (guest == __atomic_load_n(&wanted->applied, __ATOMIC_ACQUIRE)) {
		thread_unlock(td);
		PROC_UNLOCK(p);
		return (guest);
	}
	priority = native_guest_user_prio(guest);
#if LKL_CORE_TEST && __FreeBSD_version >= 1400000
	if (console_sched && guest <= 220)
		priority = guest <= 101 ? CONSOLE_RT : CONSOLE_COMPUTE;
#endif
	if (guest > 220) {
		/* Lending only improves priority.  Save the native ULE base
		 * before a positive nice / idle change and restore it on exit. */
		if (wanted->native_base_user_pri == 0)
			wanted->native_base_user_pri = td->td_base_user_pri;
		sched_user_prio(td, (u_char)priority);
	} else if (wanted->native_base_user_pri != 0) {
		sched_user_prio(td, (u_char)wanted->native_base_user_pri);
		wanted->native_base_user_pri = 0;
	}
	sched_lend_user_prio(td, (u_char)(guest > 220 ?
	    PRI_MAX_TIMESHARE : priority));
	/* sched_lend_user_prio defers deboost until userret; a guest endpoint
	 * stays in kernel mode while running Linux user code, so apply now.
	 * Do not cancel an unrelated native turnstile's inherited priority. */
	if ((td->td_flags & TDF_BORROWING) == 0 &&
	    td->td_priority != td->td_user_pri)
		sched_prio(td, td->td_user_pri);
	__atomic_store_n(&wanted->applied, guest, __ATOMIC_RELEASE);
	thread_unlock(td);
	PROC_UNLOCK(p);
	return (guest);
}


/*
 * Test-only native observer/failure seam (kmod/lkl_ifacetest). Defined solely
 * when the interface-test module builds this file; lkl_loader.ko never does,
 * and then every NF_* use below compiles to nothing, leaving the original
 * control flow and table contents unchanged.
 */
#ifdef LKL_IFACETEST_NATIVE
#include <vm/vm_param.h>
#include "../lkl_ifacetest/iface_native_fault.h"
#define NF_ENTER(site, cancel) \
	iface_native_fault_enter(IFACE_NSITE_##site, (cancel))
#define NF_DONE(site, result, pages) \
	iface_native_fault_done(IFACE_NSITE_##site, (long)(result), (pages))
#else
#define NF_ENTER(site, cancel) 0
#define NF_DONE(site, result, pages) ((void)0)
#endif

/* 11.4 kernel heap mappings use VM_PROT_ALL; M_EXEC was added later. */
#ifndef M_EXEC
#define M_EXEC 0
#endif

struct page_try {
	lki_ulong npages, alignment;
	int flags;
};

/* One NOWAIT attempt at the requested run (never blocks: see lkl_pagealloc.h). */
static void *
page_try_alloc(void *arg)
{
	struct page_try *t = arg;
	vm_page_t first;

	if (NF_ENTER(PAGE_ALLOC, ENOMEM) != 0)
		return (NULL);
#if __FreeBSD_version >= 1400000
	first = vm_page_alloc_noobj_contig(t->flags, t->npages, 0,
	    ~(vm_paddr_t)0, t->alignment, 0, VM_MEMATTR_DEFAULT);
#else
	first = vm_page_alloc_contig(NULL, 0, t->flags, t->npages, 0,
	    ~(vm_paddr_t)0, t->alignment, 0, VM_MEMATTR_DEFAULT);
#endif
	NF_DONE(PAGE_ALLOC, first, first != NULL ? t->npages : 0);
	return (first);
}

/* 0: a run was reclaimed (retry at once); nonzero: none could be. */
static int
page_try_reclaim(void *arg)
{
	struct page_try *t = arg;
	int failed = 1;

	if (NF_ENTER(PAGE_RECLAIM, 0) == 0) {
#if __FreeBSD_version >= 1400000
		failed = vm_page_reclaim_contig(t->flags, t->npages, 0,
		    ~(vm_paddr_t)0, t->alignment, 0) != 0;
#else
		failed = !vm_page_reclaim_contig(t->flags, t->npages, 0,
		    ~(vm_paddr_t)0, t->alignment, 0);
#endif
		NF_DONE(PAGE_RECLAIM, !failed, 0);
	}
	return (failed);
}

/*
 * One bounded pause for the page daemon: a timed sleep of about 10 ms, never vm_wait()/VM_WAIT, which sleep with no timeout and no cancellation
 * until free pages recover.  The daemon is woken explicitly first: a failed NOWAIT allocation does not wake it (14.4 vm_domain_alloc_fail only
 * counts a deficit; the daemon wakes only when a successful allocation crosses its threshold), so without this a drained free list would be
 * waited on while the daemon sleeps.  Nonzero aborts: a test may cancel here, before the sleep.  The ladder bounds the number of pauses
 * (lkl_pagealloc.h).
 */
static int
page_try_wait(void *arg)
{
#if __FreeBSD_version >= 1400000
	u_int domain;
#endif

	(void)arg;
	if (NF_ENTER(PAGE_WAIT, EINTR) != 0)
		return (1);
#if __FreeBSD_version >= 1400000
	for (domain = 0; domain < (u_int)vm_ndomains; domain++)
		pagedaemon_wakeup(domain);
#else
	pagedaemon_wakeup();
#endif
	pause("lklpg", MAX(1, hz / 100));
	NF_DONE(PAGE_WAIT, 0, 0);
	return (0);
}

#ifndef LKL_IFACETEST_NATIVE
/* Free page count: the ladder's progress signal (is the page daemon freeing pages while it waits). */
static unsigned long
page_try_progress(void *arg)
{
	(void)arg;
#if __FreeBSD_version >= 1400000
	return (vm_free_count());
#else
	return (vm_cnt.v_free_count);
#endif
}
#endif

static void *
native_page_block_alloc(lki_ulong npages, lki_ulong alignment)
{
	vm_page_t first, m;
	u_long n;
	struct page_try t;

	if (npages == 0 || alignment < PAGE_SIZE || !powerof2(alignment))
		return (NULL);
	/*
	 * Neither tier may use a blocking allocation: 14.4's WAITOK noobj_contig never returns NULL when the free count is healthy but fragmented
	 * (endless retry), and 11's allocator neither waits nor reclaims.  Both run the bounded NOWAIT -> reclaim -> wait ladder, which matches
	 * kmem_alloc_contig(M_WAITOK).  Keep the requested physical extent and alignment; the caller owns the smaller-run fallback.
	 */
	t.npages = npages;
	t.alignment = alignment;
	t.flags = VM_ALLOC_WIRED | VM_ALLOC_ZERO;
#if __FreeBSD_version >= 1400000
	t.flags |= VM_ALLOC_NOWAIT;
#else
	t.flags |= VM_ALLOC_NOOBJ | VM_ALLOC_NOBUSY | VM_ALLOC_NOWAIT;
#endif
#ifdef LKL_IFACETEST_NATIVE
	/* The fixtures count exact attempts (quick retries only); the patience phase is exercised by the host model and the page-cache VM proof. */
	first = lkl_page_ladder(&t, page_try_alloc, page_try_reclaim, page_try_wait, NULL);
#else
	/*
	 * Patience only for a single page: it is the last rung of the caller's fallback (host_mem.c ram_single_group), so a failure there fails BOOT.  A larger run
	 * has a smaller-run fallback and must fail fast, not spend a second waiting for contiguity the page daemon cannot create.
	 */
	first = lkl_page_ladder(&t, page_try_alloc, page_try_reclaim, page_try_wait, npages == 1 ? page_try_progress : NULL);
#endif
	if (first == NULL)
		return (NULL);
	for (n = 0; n < npages; n++) {
		m = PHYS_TO_VM_PAGE(VM_PAGE_TO_PHYS(first) + n * PAGE_SIZE);
		if ((m->flags & PG_ZERO) == 0)
			pmap_zero_page(m);
	}
	return (first);
}

#ifdef LKL_IFACETEST_NATIVE
/* Wire state observed at the release boundary, before the page is unwired. */
static u_long
native_page_wired(vm_page_t m)
{
#if __FreeBSD_version >= 1400000
	return (vm_page_wired(m) ? 1 : 0);
#else
	return (m->wire_count > 0 ? 1 : 0);
#endif
}
#endif

static void
native_page_block_free(void *block, lki_ulong npages)
{
	vm_page_t first = block, m;
	vm_paddr_t pa = VM_PAGE_TO_PHYS(first);
	u_long n;
#ifdef LKL_IFACETEST_NATIVE
	u_long wired = 0;
#endif

	/* A test may defer the release; the extent then stays owned. */
	if (NF_ENTER(PAGE_FREE, 0) != 0)
		return;
	for (n = 0; n < npages; n++) {
		m = PHYS_TO_VM_PAGE(pa + n * PAGE_SIZE);
#ifdef LKL_IFACETEST_NATIVE
		wired += native_page_wired(m);
#endif
#if __FreeBSD_version >= 1400000
		(void)vm_page_unwire_noq(m);
#else
		vm_page_lock(m);
		vm_page_unwire(m, PQ_NONE);
		vm_page_unlock(m);
#endif
		vm_page_free(m);
	}
	NF_DONE(PAGE_FREE, wired, npages);
}


static void native_critical_enter(void) { critical_enter(); }
static void native_critical_exit(void) { critical_exit(); }

/* May the calling thread be abandoned from the middle of Linux code (core DEAD unwind of a lease holder)?  See lkl_kimports.h thread_unwind_safe. */
static int
native_thread_unwind_safe(void)
{
	struct thread *td = curthread;

	return (td->td_critnest == 0 && td->td_md.md_spinlock_count == 0 && td->td_pinned == 0 &&
	    td->td_intr_nesting_level == 0);
}

/*
 * Overwrite entries [start, start+num) of td's process LDT (see lkl_kimports.h ldt_set).  amd64_set_ldt() has the same signature on 11.4 and 14.4,
 * takes the descriptors from KERNEL memory (the sysarch wrapper copied them in) and edits them in place (a system-null entry gets its present bit
 * cleared), so the caller's array is copied first.  An explicit start (never LDT_AUTO_ALLOC) accepts any num.
 */
static int
native_ldt_set(void *tdp, lkl_u32 start, lkl_u32 num, const lkl_u64 *descs)
{
	struct thread *td = tdp;
	struct i386_ldt_args args;
	struct user_segment_descriptor *copy;
	lkl_u32 i;
	int error;

	if (num == 0 || num > 8192 || start > 8192)
		return (EINVAL);
	copy = malloc(num * sizeof(*copy), M_LKL, M_WAITOK);
	for (i = 0; i < num; i++)
		((lkl_u64 *)copy)[i] = descs[i];
	args.start = start;
	args.descs = NULL;
	args.num = num;
	error = amd64_set_ldt(td, &args, copy);
	free(copy, M_LKL);
	return (error);
}

/* sys/amd64/amd64/sys_machdep.c (both tiers): the native LDT size, a read-only boot tunable. */
extern int max_ldt_segment;

/* The C handler of the `int $0x80` stub (amd64 ia32 compat, GENERIC on both tiers); only its address is used (lkl_kimports.h ia32_syscall). */
void ia32_syscall(struct trapframe *frame);

/* sys/amd64/amd64/sys_machdep.c: the i386 TLS-base GDT updates (lkl_kimports.h update_gdt_fsbase / update_gdt_gsbase), global text on 14.4, 11.4 and 11.0.  Weak: a
 * kernel without them leaves the (optional) imports NULL, the i386 TLS base is then reported unavailable, and the module still loads. */
extern void update_gdt_fsbase(struct thread *td, u_int base) __attribute__((weak));   /* u_int == the native uint32_t */
extern void update_gdt_gsbase(struct thread *td, u_int base) __attribute__((weak));

/* FreeBSD 14 no longer takes an arena in kmem_malloc/kmem_free. */
static lkl_u64
native_kmem_malloc(void *arena, lkl_u64 size, int flags)
{
#if __FreeBSD_version >= 1400000
	(void)arena;
	return ((uintptr_t)kmem_malloc(size, flags));
#else
	return (kmem_malloc(arena, size, flags));
#endif
}

static void
native_kmem_free(void *arena, lkl_u64 addr, lkl_u64 size)
{
#if __FreeBSD_version >= 1400000
	(void)arena;
	kmem_free((void *)(uintptr_t)addr, size);
#else
	kmem_free(arena, addr, size);
#endif
}

static void *native_phys_to_page(lkl_u64 pa) { return (PHYS_TO_VM_PAGE(pa)); }

/*
 * Accessed bit of an endpoint pmap (lkl_kimports.h v8 pmap_young; core/mm/mm_proj.c mm_young; memory-design 3.6.1).  The caller holds the LKL CPU lease and a Linux PTE
 * spinlock: it must not sleep, so the pmap lock is only TRIED and a busy lock answers "used" (1).  Under that lock FreeBSD cannot free a page-table page, so the walk reads
 * the tables through the direct map.  Every valid 4 KiB PTE or 2 MiB / 1 GiB leaf of [sva, eva) loses PG_A with one atomic and; nothing is invalidated (x86 Linux skips that
 * flush too: a cached translation only delays the next mark).  Endpoint pmaps are ordinary x86 page tables (PT_X86), LA57 or not as the kernel runs them.
 */
#define NATIVE_PT_INDEX(va, shift) (((va) >> (shift)) & (NPTEPG - 1))

/* The entry of va that ends the walk (pmap lock held): a PTE (*shift == PAGE_SHIFT, valid or not), a large leaf, or an absent entry above. */
static uint64_t *
native_pt_entry(pmap_t pmap, vm_offset_t va, int *shift)
{
	uint64_t *t, *e;

	*shift = PML4SHIFT;
#if __FreeBSD_version >= 1300000
	t = (uint64_t *)pmap->pm_pmltop;
	if (la57)
		*shift = PML5SHIFT;
#else
	t = (uint64_t *)pmap->pm_pml4;
#endif
	for (;;) {
		e = &t[NATIVE_PT_INDEX(va, *shift)];
		if (*shift == PAGE_SHIFT || (*e & X86_PG_V) == 0 || (*e & X86_PG_PS) != 0)
			return (e);
		t = (uint64_t *)PHYS_TO_DMAP(*e & PG_FRAME);
		*shift -= PAGE_SHIFT - 3;
	}
}

static int
native_pmap_young(void *pmapp, lkl_u64 sva, lkl_u64 eva)
{
	pmap_t pmap = pmapp;
	vm_offset_t va = trunc_page(sva);
	int young = 0;

	if (pmap->pm_type != PT_X86)
		return (0);
	if (!PMAP_TRYLOCK(pmap))
		return (1);
	while (va < eva) {
		int shift;
		uint64_t *entry = native_pt_entry(pmap, va, &shift), e = *entry;
		vm_offset_t next;

		if (shift == PAGE_SHIFT) {	/* a page table: every entry of the range it holds */
			vm_offset_t stop = MIN(eva, (va | (NBPDR - 1)) + 1);
			volatile uint64_t *p = entry;

			for (; va < stop; va += PAGE_SIZE, p++) {
				if ((*p & (X86_PG_V | X86_PG_A)) == (X86_PG_V | X86_PG_A) &&
				    (__atomic_fetch_and(p, ~(uint64_t)X86_PG_A, __ATOMIC_RELAXED) & X86_PG_A) != 0)
					young = 1;
			}
			continue;
		}
		if ((e & (X86_PG_V | X86_PG_PS | X86_PG_A)) == (X86_PG_V | X86_PG_PS | X86_PG_A) &&
		    (__atomic_fetch_and(entry, ~(uint64_t)X86_PG_A, __ATOMIC_RELAXED) & X86_PG_A) != 0)
			young = 1;				/* a large leaf: one bit for all of it */
		next = (va | ((1ul << shift) - 1)) + 1;		/* past the entry that ended the walk */
		if (next <= va)
			break;
		va = next;
	}
	PMAP_UNLOCK(pmap);
	return (young);
}

/*
 * pmap_remove of many ranges with one shootdown (lkl_kimports.h v10 pmap_remove_ranges).  What pmap_remove does for a 4 KiB mapping of guest RAM (an unmanaged page: no pv
 * entry, no dirty or referenced state to pass on) is done here: the entry, the pmap's counts and the page table's own reference.  The rest goes to pmap_remove itself: large
 * leaves, managed pages (shared-memory windows), and the last entry of a page table, whose page only pmap.c can free.
 */
static void
native_pmap_remove_ranges(void *pmapp, const struct lkl_pmap_range *range, unsigned int count)
{
	pmap_t pmap = pmapp;
	uint64_t left = 0;
	unsigned int i;

#if __FreeBSD_version >= 1400000
	vm_offset_t gone_va = 0;
	unsigned long gone = 0;

	PMAP_LOCK(pmap);
	for (i = 0; i < count; i++) {
		vm_offset_t va = range[i].start, end = range[i].end, next;

		while (va < end) {
			int shift;
			uint64_t *pte = native_pt_entry(pmap, va, &shift), old;
			vm_page_t table;

			if (shift != PAGE_SHIFT) {
				if ((*pte & X86_PG_V) != 0)
					left |= 1ull << i;
				next = (va | ((1ul << shift) - 1)) + 1;
				if (next <= va)
					break;
				va = next;
				continue;
			}
			table = PHYS_TO_VM_PAGE(DMAP_TO_PHYS(trunc_page((vm_offset_t)pte)));
			next = MIN(end, (va | (NBPDR - 1)) + 1);
			for (; va < next; va += PAGE_SIZE, pte++) {
				old = *pte;
				if ((old & X86_PG_V) == 0)
					continue;
				if ((old & (PG_MANAGED | X86_PG_G)) != 0 || table->ref_count == 1) {
					left |= 1ull << i;
					continue;
				}
				old = atomic_swap_long(pte, 0);
				if ((old & PG_W) != 0)
					pmap->pm_stats.wired_count--;
				pmap->pm_stats.resident_count--;
				table->ref_count--;
				gone_va = va;
				gone++;
			}
		}
	}
	if (gone == 1)
		pmap_invalidate_page(pmap, gone_va);
	else if (gone != 0)
		pmap_invalidate_all(pmap);
	PMAP_UNLOCK(pmap);
#else
	left = ~0ull;
#endif
	for (i = 0; i < count; i++)
		if ((left & (1ull << i)) != 0)
			pmap_remove(pmap, range[i].start, range[i].end);
}
#undef NATIVE_PT_INDEX

#if __FreeBSD_version >= 1400000
/*
 * kern_preadv and kern_pwritev of a raw disk (kvmhost's virtio disks).  physio() sends one request per element of the scatter list and waits for it before it sends the next: a
 * read of 1 MiB into single pages from all over the guest's memory made 256 round trips, where the console's disk, a file, takes one call.  Here everything that lies on whole
 * pages is one request.  A disk itself gets the list of pages; what lies on disks (gunion, which splits a list of pages wrongly) gets them mapped in one piece.
 */
static int
native_disk_rw(struct thread *td, int fd, struct uio *uio, off_t offset, bool write)
{
	struct cdevsw *csw = NULL;
	struct cdev *dev = NULL;
	struct file *fp;
	struct iovec *iov = uio->uio_iov;
	vm_page_t *pages;
	vm_offset_t map = 0;
	size_t max, done = 0;
	struct bio *bp;
	bool listed;
	int error, ref = 0, i;

	error = fget(td, fd, write ? &cap_pwrite_rights : &cap_pread_rights, &fp);
	if (error != 0)
		return (error);
	if (uio->uio_iovcnt > 1 && uio->uio_segflg == UIO_SYSSPACE && fp->f_type == DTYPE_VNODE && fp->f_vnode->v_type == VCHR &&
	    (fp->f_flag & (write ? FWRITE : FREAD)) != 0)
		csw = devvn_refthread(fp->f_vnode, &dev, &ref);
	for (i = 0; csw != NULL && i < uio->uio_iovcnt; i++)
		if ((iov[i].iov_len & (DEV_BSIZE - 1)) != 0)
			break;
	if (csw == NULL || i < uio->uio_iovcnt || (csw->d_flags & D_DISK) == 0 || dev->si_iosize_max < PAGE_SIZE) {
		if (csw != NULL)
			dev_relthread(dev, ref);
		fdrop(fp, td);
		return (write ? kern_pwritev(td, fd, uio, offset) : kern_preadv(td, fd, uio, offset));
	}
	max = trunc_page(MIN((size_t)dev->si_iosize_max, (size_t)maxphys));
	pages = malloc((atop(max) + 1) * sizeof(*pages), M_TEMP, M_WAITOK);
	bp = g_alloc_bio();
	listed = (dev->si_flags & SI_UNMAPPED) != 0 && strcmp(((struct g_consumer *)dev->si_drv2)->provider->geom->class->name, "DISK") == 0;
	while (error == 0 && uio->uio_resid > 0) {
		size_t len = 0, moved;
		int npages = 0, first;

		for (i = 0; i < uio->uio_iovcnt && iov[i].iov_len == 0; i++)
			;
		first = i;
		for (; i < uio->uio_iovcnt && len < max; i++) {
			vm_offset_t va = (vm_offset_t)iov[i].iov_base, end = va + MIN(iov[i].iov_len, max - len);

			if (iov[i].iov_len == 0)
				continue;
			if (len != 0 && ((va & PAGE_MASK) != 0 || (((vm_offset_t)iov[first].iov_base + len) & PAGE_MASK) != 0))
				break;
			len += end - va;
			for (va = trunc_page(va); va < end; va += PAGE_SIZE)
				pages[npages++] = PHYS_TO_VM_PAGE(pmap_kextract(va));
		}
		g_reset_bio(bp);
		bp->bio_cmd = write ? BIO_WRITE : BIO_READ;
		bp->bio_dev = dev;
		bp->bio_offset = offset + done;
		bp->bio_length = bp->bio_bcount = len;
		if (len <= iov[first].iov_len) {
			bp->bio_data = iov[first].iov_base;
		} else if (listed) {
			bp->bio_data = unmapped_buf;
			bp->bio_ma = pages;
			bp->bio_ma_n = npages;
			bp->bio_ma_offset = (vm_offset_t)iov[first].iov_base & PAGE_MASK;
			bp->bio_flags |= BIO_UNMAPPED;
		} else {
			while (map == 0 && (map = kva_alloc(max + PAGE_SIZE)) == 0)
				pause("lklkva", 1);
			pmap_qenter(map, pages, npages);
			bp->bio_data = (caddr_t)map + ((vm_offset_t)iov[first].iov_base & PAGE_MASK);
		}
		csw->d_strategy(bp);
		error = biowait(bp, write ? "lklwr" : "lklrd");
		if (len > iov[first].iov_len && !listed)
			pmap_qremove(map, npages);
		moved = len - bp->bio_resid;
		done += moved;
		uio->uio_resid -= moved;
		uio->uio_offset += moved;
		if (moved == 0)
			break;					/* the end of the disk, or an error */
		for (i = first; moved != 0; i++) {
			size_t n = MIN(moved, iov[i].iov_len);

			iov[i].iov_base = (char *)iov[i].iov_base + n;
			iov[i].iov_len -= n;
			moved -= n;
		}
	}
	if (map != 0)
		kva_free(map, max + PAGE_SIZE);
	g_destroy_bio(bp);
	free(pages, M_TEMP);
	dev_relthread(dev, ref);
	fdrop(fp, td);
	td->td_retval[0] = done;
	return (error);
}

static int
native_preadv(struct thread *td, int fd, struct uio *uio, off_t offset)
{
	return (native_disk_rw(td, fd, uio, offset, false));
}

static int
native_pwritev(struct thread *td, int fd, struct uio *uio, off_t offset)
{
	return (native_disk_rw(td, fd, uio, offset, true));
}
#else
#define native_preadv kern_preadv
#define native_pwritev kern_pwritev
#endif

/* 14's plain malloc rejects M_EXEC and small UMA objects remain NX. */
void *
lkl_native_malloc(size_t size, struct malloc_type *type, int flags)
{
#if __FreeBSD_version >= 1400000
	if ((flags & M_EXEC) != 0)
		return (malloc_exec(size, type, flags));
#endif
	return (malloc(size, type, flags));
}

/* copyin/copyout are IFUNCs on 14; their addresses are not data relocations. */
static int native_copyin(const void *u, void *k, lki_ulong n)
{
	return (copyin(u, k, n));
}
static int native_copyout(const void *k, void *u, lki_ulong n)
{
	return (copyout(k, u, n));
}

static int
native_copyinstr(const void *u, void *k, lki_ulong n, lki_ulong *done)
{
	return (copyinstr(u, k, n, done));
}

static int
native_fdrop(void *file, void *td)
{
	return (fdrop((struct file *)file, (struct thread *)td));
}

static int
native_fget(void *td, int fd, const void *rights, void **file)
{
	cap_rights_t empty;

	if (rights == NULL) {
		cap_rights_init(&empty);
		rights = &empty;
	}
#if __FreeBSD_version >= 1400000
	return (fget(td, fd, rights, (struct file **)file));
#else
	/* 11's rights-checking API predates the const qualifier. */
	return (fget(td, fd, __DECONST(cap_rights_t *, rights), (struct file **)file));
#endif
}

/*
 * lkl_kimports.h shm_file_info: the size and write access of a DTYPE_SHM file, the two facts the shared-memory window needs.  `struct file` and `struct shmfd`
 * (sys/file.h, sys/mman.h) differ between the tiers, so the offsets stay here and no KABI field exists for them.  Nothing is written on EINVAL.  shm_size is
 * an aligned 64-bit load without the object lock, as in the native shm_map readers: a concurrent ftruncate yields the old or the new size.
 */
static int
native_shm_file_info(void *file, lkl_u64 *size, lkl_u32 *flags)
{
	struct file *fp = file;

	if (fp->f_type != DTYPE_SHM)
		return (EINVAL);
	*size = (lkl_u64)((struct shmfd *)fp->f_data)->shm_size;
	*flags = (fp->f_flag & FWRITE) != 0 ? 1u : 0u;
	return (0);
}

/*
 * shm_create (memfd objects): an anonymous read-write DTYPE_SHM object in td's process, its descriptor in *fdp.  SHM_ANON admits only O_RDWR (and
 * O_CLOEXEC).  The descriptor number is in td_retval[0] after the call on every tier; no td layout enters the KABI.
 */
static int
native_shm_create(void *tdp, int *fdp)
{
	struct thread *td = tdp;
	int error;

#if __FreeBSD_version >= 1300000
	error = kern_shm_open2(td, SHM_ANON, O_RDWR, 0600, 0, NULL, NULL);
#else
	error = kern_shm_open(td, SHM_ANON, O_RDWR, 0600, NULL);
#endif
	if (error == 0)
		*fdp = td->td_retval[0];
	return (error);
}

/*
 * kq_op (lkl_kimports.h): the GPU doorbell's kqueue, behind one thunk so that no struct kevent / kevent_copyops / kern_kevent difference reaches the core.  Every operation
 * is a kern_kevent / kern_kqueue call on the CALLING thread (td must be curthread: the kernel sleeps and takes the descriptor table of curthread).  Kernel-space
 * change and event lists go through the kevent_copyops callbacks, the per-call state lives on the caller's stack, so several threads may ADD / DEL / WAKE the same
 * kqueue while one sits in WAIT.  Returns >= 0 (descriptor, 0, or the number of events) or a NEGATED FreeBSD errno; ERESTART is reported as EINTR (the core retries).
 */
struct kq_state {
	struct kevent *changes;		/* kernel-space changes still to hand to kern_kevent */
	int nchanges;
	struct lkl_kq_event *ready;	/* kernel-space event records filled by k_copyout */
	int nready, stored;
};

static int
kq_copyin(void *arg, struct kevent *kevp, int count)
{
	struct kq_state *s = arg;
	int n;

	if (count > s->nchanges)
		return (EINVAL);
	for (n = 0; n < count; n++)
		kevp[n] = s->changes[n];
	s->changes += count;
	s->nchanges -= count;
	return (0);
}

static int
kq_copyout(void *arg, struct kevent *kevp, int count)
{
	struct kq_state *s = arg;
	int n;

	for (n = 0; n < count; n++) {
		if (kevp[n].filter == EVFILT_USER)
			continue;	/* the wake-up: consumed, counts for nothing */
		if (s->stored >= s->nready)
			continue;	/* cannot happen: kern_kevent was asked for nready events */
		s->ready[s->stored].udata = kevp[n].udata;
		s->ready[s->stored].data = (lkl_s64)kevp[n].data;
		s->ready[s->stored].flags = ((kevp[n].flags & EV_EOF) != 0 ? LKL_KQ_EV_EOF : 0) | ((kevp[n].flags & EV_ERROR) != 0 ? LKL_KQ_EV_ERROR : 0);
		s->ready[s->stored].pad = 0;
		s->stored++;
	}
	return (0);
}

static int
kq_run(struct thread *td, int kqfd, struct kevent *changes, int nchanges, struct lkl_kq_event *ready, int nready, const struct timespec *tsp)
{
	struct kq_state state = { .changes = changes, .nchanges = nchanges, .ready = ready, .nready = nready, .stored = 0 };
	struct kevent_copyops ops = { .arg = &state, .k_copyout = kq_copyout, .k_copyin = kq_copyin };
	int error;

#if __FreeBSD_version >= 1200000
	ops.kevent_size = sizeof(struct kevent);
#endif
	error = kern_kevent(td, kqfd, nchanges, nready, &ops, tsp);
	if (error == ERESTART)
		error = EINTR;
	if (error != 0)
		return (-error);
	return (state.stored);
}

static int
kq_change(struct thread *td, int kqfd, uintptr_t ident, short filter, u_short flags, u_int fflags, void *udata)
{
	struct kevent kev;
	int error;

	memset(&kev, 0, sizeof(kev));
	kev.ident = ident;
	kev.filter = filter;
	kev.flags = flags;
	kev.fflags = fflags;
	kev.udata = udata;
	/* No room for events: a failed registration is returned as the errno instead of an EV_ERROR record. */
	error = kq_run(td, kqfd, &kev, 1, NULL, 0, NULL);
	return (error);
}

static int
native_kq_op(void *tdp, int op, int kqfd, int fd, void *udata, struct lkl_kq_event *ready, int nready, int timeout_ms)
{
	struct thread *td = tdp;
	struct timespec ts;
	int error, kq;

	if (td != curthread)
		return (-EINVAL);
	switch (op) {
	case LKL_KQ_CREATE:
		error = kern_kqueue(td, 0, NULL);
		if (error != 0)
			return (-error);
		kq = (int)td->td_retval[0];
		error = kq_change(td, kq, LKL_KQ_WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, NULL);
		if (error != 0) {
			(void)kern_close(td, kq);
			return (error);
		}
		return (kq);
	case LKL_KQ_ADD_READ_ONESHOT:
		return (kq_change(td, kqfd, (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, udata));
	case LKL_KQ_ADD_WRITE_ONESHOT:
		return (kq_change(td, kqfd, (uintptr_t)fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, udata));
	case LKL_KQ_DEL:
		error = kq_change(td, kqfd, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, NULL);
		return (error == -ENOENT ? 0 : error);
	case LKL_KQ_DEL_WRITE:
		error = kq_change(td, kqfd, (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, NULL);
		return (error == -ENOENT ? 0 : error);
	case LKL_KQ_WAIT:
		if (ready == NULL || nready <= 0)
			return (-EINVAL);
		if (timeout_ms >= 0) {
			ts.tv_sec = timeout_ms / 1000;
			ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
		}
		return (kq_run(td, kqfd, NULL, 0, ready, nready, timeout_ms >= 0 ? &ts : NULL));
	case LKL_KQ_WAKE:
		error = kq_change(td, kqfd, LKL_KQ_WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, NULL);
		return (error);
	case LKL_KQ_PROC_GONE: {
		struct proc *p = pfind((pid_t)fd);
		int gone;

		if (p == NULL)
			return (1);
		gone = p->p_state == PRS_ZOMBIE;
		PROC_UNLOCK(p);
		return (gone);
	}
	default:
		return (-EINVAL);
	}
}

static void
native_free_soname(void *address)
{
	free(address, M_SONAME);
}

/*
 * soupcall_set, soupcall_clear and solisten_upcall_set are KPI calls whose CALLER holds the socket-buffer (listener: so_lock) mutex; INVARIANTS kernels assert it (14.4
 * SOCK_BUF_LOCK_ASSERT / SOLISTEN_LOCK_ASSERT, 11.x SOCKBUF_LOCK_ASSERT: the 14m MEMGUARD kernel panicked "mutex so_rcv not owned" in the first Ubuntu boot with a network
 * device).  The core never holds a native socket lock (its upcall runs under the buffer lock but only raises an irq), so these thunks take it around the native call.
 */
static void
native_soupcall_set(void *socket, int which, int (*callback)(void *, void *, int), void *arg)
{
	struct socket *so = socket;

#if __FreeBSD_version >= 1400000
	if (which == SO_RCV)
		SOCK_RECVBUF_LOCK(so);
	else
		SOCK_SENDBUF_LOCK(so);
	soupcall_set(so, (sb_which)which, (int (*)(struct socket *, void *, int))callback, arg);
	if (which == SO_RCV)
		SOCK_RECVBUF_UNLOCK(so);
	else
		SOCK_SENDBUF_UNLOCK(so);
#else
	struct sockbuf *sb = which == SO_RCV ? &so->so_rcv : &so->so_snd;

	SOCKBUF_LOCK(sb);
	soupcall_set(so, which, (int (*)(struct socket *, void *, int))callback, arg);
	SOCKBUF_UNLOCK(sb);
#endif
}

static void
native_soupcall_clear(void *socket, int which)
{
	struct socket *so = socket;

#if __FreeBSD_version >= 1400000
	if (which == SO_RCV)
		SOCK_RECVBUF_LOCK(so);
	else
		SOCK_SENDBUF_LOCK(so);
	soupcall_clear(so, (sb_which)which);
	if (which == SO_RCV)
		SOCK_RECVBUF_UNLOCK(so);
	else
		SOCK_SENDBUF_UNLOCK(so);
#else
	struct sockbuf *sb = which == SO_RCV ? &so->so_rcv : &so->so_snd;

	SOCKBUF_LOCK(sb);
	soupcall_clear(so, which);
	SOCKBUF_UNLOCK(sb);
#endif
}

static void
native_solisten_upcall_set(void *socket,
    int (*callback)(void *, void *, int), void *arg)
{
	struct socket *so = socket;

#if __FreeBSD_version >= 1400000
	SOLISTEN_LOCK(so);
	solisten_upcall_set(so, (int (*)(struct socket *, void *, int))callback, arg);
	SOLISTEN_UNLOCK(so);
#else
	SOCKBUF_LOCK(&so->so_rcv);
	if (callback != NULL)
		soupcall_set(so, SO_RCV,
		    (int (*)(struct socket *, void *, int))callback, arg);
	else
		soupcall_clear(so, SO_RCV);
	SOCKBUF_UNLOCK(&so->so_rcv);
#endif
}

/* lkl_kimports.h v9: kern_setsockopt / getsockopt / shutdown / getsockname / getpeername without the descriptor lookup (kernel-space values: sopt_td NULL). */
static int
native_so_setsockopt(void *socket, int level, int name, const void *val, unsigned int valsize, void *thread)
{
	struct sockopt sopt = { .sopt_dir = SOPT_SET, .sopt_level = level, .sopt_name = name,
	    .sopt_val = __DECONST(void *, val), .sopt_valsize = valsize };

	return (sosetopt(socket, &sopt));
}

static int
native_so_getsockopt(void *socket, int level, int name, void *val, unsigned int *valsize, void *thread)
{
	struct sockopt sopt = { .sopt_dir = SOPT_GET, .sopt_level = level, .sopt_name = name,
	    .sopt_val = val, .sopt_valsize = *valsize };
	int error = sogetopt(socket, &sopt);

	if (error == 0)
		*valsize = sopt.sopt_valsize;
	return (error);
}

static int
native_so_shutdown(void *socket, int how, void *thread)
{
	return (soshutdown(socket, how));
}

static int
native_so_sockaddr(void *socket, int peer, void **sa)
{
	struct socket *so = socket;
	int error;

	if (peer && (so->so_state & (SS_ISCONNECTED | SS_ISCONFIRMING)) == 0)
		return (ENOTCONN);
	*sa = NULL;
	CURVNET_SET(so->so_vnet);
#if __FreeBSD_version >= 1400000
	error = (peer ? so->so_proto->pr_peeraddr : so->so_proto->pr_sockaddr)(so, (struct sockaddr **)sa);
#else
	error = (peer ? so->so_proto->pr_usrreqs->pru_peeraddr : so->so_proto->pr_usrreqs->pru_sockaddr)(so, (struct sockaddr **)sa);
#endif
	CURVNET_RESTORE();
	return (error);
}

/* The caller owns a stopped fork child and holds no native locks. */
static int
native_endpoint_cred_set(void *process, void *thread, void *credential)
{
	struct proc *p = process;
	struct thread *td = thread;
	struct ucred *newcred = credential, *oldcred;
#if __FreeBSD_version < 1400000
	struct ucred *oldthreadcred;
#endif

	PROC_LOCK(p);
#if __FreeBSD_version >= 1400000
	oldcred = p->p_ucred;
	proc_set_cred(p, crhold(newcred));
	crcowfree(td);
	td->td_realucred = crcowget(p->p_ucred);
	td->td_ucred = td->td_realucred;
#else
	oldcred = proc_set_cred(p, crhold(newcred));
	oldthreadcred = td->td_ucred;
	td->td_ucred = crhold(p->p_ucred);
#endif
	PROC_UNLOCK(p);
#if __FreeBSD_version < 1400000
	crfree(oldthreadcred);
#endif
	crfree(oldcred);
	return (0);
}

#ifdef LKL_IFACETEST_NATIVE
/*
 * Failure-boundary wrappers: same signature and same real KPI as the
 * production binding. An injected or cancelled entry withholds the KPI call
 * and returns the ordinary error of its contract; native success is never
 * synthesized. The raw thread_alloc/kern_thr_alloc wrappers are independent:
 * kern_thr_alloc's internal thread_alloc does not pass through the former.
 */
static int
native_vmspace_exec(struct proc *p, vm_offset_t minuser, vm_offset_t maxuser)
{
	int error;

	error = NF_ENTER(VMSPACE_EXEC, EINTR);
	if (error != 0)
		return (error);
	error = vmspace_exec(p, minuser, maxuser);
	NF_DONE(VMSPACE_EXEC, error, 0);
	return (error);
}

static int
native_vm_map_insert(vm_map_t map, vm_object_t object, vm_ooffset_t offset,
    vm_offset_t start, vm_offset_t end, vm_prot_t prot, vm_prot_t max, int cow)
{
	int result;

	result = NF_ENTER(VM_MAP_INSERT, KERN_FAILURE);
	if (result != 0)
		return (result);
	result = vm_map_insert(map, object, offset, start, end, prot, max, cow);
	NF_DONE(VM_MAP_INSERT, result, 0);
	return (result);
}

static int
native_vm_map_remove(vm_map_t map, vm_offset_t start, vm_offset_t end)
{
	int result;

	/* Releasing never honours cancellation: only a plan entry defers it. */
	result = NF_ENTER(VM_MAP_REMOVE, 0);
	if (result != 0)
		return (result);
	result = vm_map_remove(map, start, end);
	NF_DONE(VM_MAP_REMOVE, result, 0);
	return (result);
}

static int
native_fork1(struct thread *td, struct fork_req *request)
{
	int error;

	error = NF_ENTER(FORK1, EINTR);
	if (error != 0)
		return (error);
	error = fork1(td, request);
	NF_DONE(FORK1, error, 0);
	return (error);
}

static struct thread *
native_thread_alloc(int pages)
{
	struct thread *td;

	if (NF_ENTER(THREAD_ALLOC, EINTR) != 0)
		return (NULL);
	td = thread_alloc(pages);
	NF_DONE(THREAD_ALLOC, td, 0);
	return (td);
}

static int
native_kern_thr_alloc(struct proc *p, int pages, struct thread **newtd)
{
	int error;

	error = NF_ENTER(KERN_THR_ALLOC, EINTR);
	if (error != 0)
		return (error);
	error = kern_thr_alloc(p, pages, newtd);
	NF_DONE(KERN_THR_ALLOC, error, 0);
	return (error);
}

#define NATIVE_VMSPACE_EXEC native_vmspace_exec
#define NATIVE_VM_MAP_INSERT native_vm_map_insert
#define NATIVE_VM_MAP_REMOVE native_vm_map_remove
#define NATIVE_FORK1 native_fork1
#define NATIVE_THREAD_ALLOC native_thread_alloc
#define NATIVE_KERN_THR_ALLOC native_kern_thr_alloc
#else
#define NATIVE_VMSPACE_EXEC vmspace_exec
#define NATIVE_VM_MAP_INSERT vm_map_insert
#define NATIVE_VM_MAP_REMOVE vm_map_remove
#define NATIVE_FORK1 fork1
#define NATIVE_THREAD_ALLOC thread_alloc
#define NATIVE_KERN_THR_ALLOC kern_thr_alloc
#endif

/* Only offsets explicitly present in a blob's schema are emitted. */
enum native_optional_offsets {
	native_optional_sysentvec_sv_onexit = LKL_KABI_ABSENT,
	native_optional_sysentvec_sv_ontdexit = LKL_KABI_ABSENT,
	native_optional_sysentvec_sv_onexec = LKL_KABI_ABSENT,
	native_optional_sysentvec_sv_thread_detach =
	    __offsetof(struct sysentvec, sv_thread_detach),
	native_optional_thread_td_rb_list = __offsetof(struct thread, td_rb_list),
	native_optional_thread_td_rbp_list = __offsetof(struct thread, td_rbp_list),
	native_optional_thread_td_rb_inact = __offsetof(struct thread, td_rb_inact),
	native_optional_thread_td_uticks = __offsetof(struct thread, td_uticks),
	native_optional_proc_p_handler = LKL_KABI_ABSENT,
#if __FreeBSD_version >= 1400000
	native_optional_socket_so_rerror = __offsetof(struct socket, so_rerror),
#else
	native_optional_socket_so_rerror = LKL_KABI_ABSENT,
#endif
	native_optional_mbuf_m_next = __offsetof(struct mbuf, m_next),
	native_optional_mbuf_m_data = __offsetof(struct mbuf, m_data),
	native_optional_mbuf_m_len = __offsetof(struct mbuf, m_len),
	native_optional_thread_td_sa = LKL_OFF(thread, td_sa),
	native_optional_fork_req_fr_flags2 = LKL_OFF(fork_req, fr_flags2),
#if __FreeBSD_version >= 1400000
	native_optional_syscall_args_narg = LKL_KABI_ABSENT,
	native_optional_syscall_args_original_code =
	    __offsetof(struct syscall_args, original_code),
#else
	native_optional_syscall_args_narg = __offsetof(struct syscall_args, narg),
	native_optional_syscall_args_original_code = LKL_KABI_ABSENT,
#endif
};

extern const struct lkl_host_backend lkl_native_host_backend;

void
lkl_native_tables(struct lkl_kimports *i, struct lkl_kabi *k)
{
	bzero(i, sizeof(*i));
	bzero(k, sizeof(*k));
	i->magic = LKL_KIMPORTS_MAGIC;
	i->version = LKL_KIMPORTS_VERSION;
	i->size = sizeof(*i);
	i->host_backend = &lkl_native_host_backend;	/* lkl_hostbe.c */
	i->pmap_young = native_pmap_young;		/* the accessed bit of the endpoints' pmaps */
	i->pmap_remove_ranges = native_pmap_remove_ranges;
	i->target_major = __FreeBSD_version / 100000;
	/* Opaque object pointers in the wire ABI have native pointer ABI. */
#define BIND(field, symbol) i->field = (__typeof__(i->field))(symbol)
	i->copyin = native_copyin;
	i->copyout = native_copyout;
	i->m_lkl = M_LKL;
	BIND(malloc, lkl_native_malloc);
	BIND(free, free);
	BIND(_sleep, _sleep);
	BIND(wakeup, wakeup);
	BIND(wakeup_one, wakeup_one);
	BIND(pause_sbt, pause_sbt);
	BIND(mtx_init, _mtx_init);
	BIND(mtx_destroy_, _mtx_destroy);
	BIND(mtx_lock_flags_, __mtx_lock_flags);
	BIND(mtx_unlock_flags_, __mtx_unlock_flags);
	BIND(sx_init_flags, sx_init_flags);
	BIND(sx_destroy, sx_destroy);
	BIND(sx_xlock_, _sx_xlock);
	BIND(sx_xunlock_, _sx_xunlock);
	BIND(sx_slock_, _sx_slock);
	BIND(sx_sunlock_, _sx_sunlock);
	i->critical_enter = native_critical_enter;
	i->critical_exit = native_critical_exit;
	i->thread_unwind_safe = native_thread_unwind_safe;
	i->ldt_set = native_ldt_set;
	BIND(ia32_syscall, ia32_syscall);
	BIND(arc4rand, arc4rand);
	BIND(cpuset_setthread, cpuset_setthread);
	BIND(smp_rendezvous, smp_rendezvous);
	if (update_gdt_fsbase != NULL)
		BIND(update_gdt_fsbase, update_gdt_fsbase);
	if (update_gdt_gsbase != NULL)
		BIND(update_gdt_gsbase, update_gdt_gsbase);
	BIND(kern_yield, kern_yield);
	/* K1 preparation: symbols with compatible signatures, plus two thunks. */
	i->page_block_alloc = native_page_block_alloc;
	i->page_block_free = native_page_block_free;
	i->PHYS_TO_VM_PAGE = native_phys_to_page;
	BIND(kva_alloc, kva_alloc);
	BIND(kva_free, kva_free);
	BIND(pmap_qenter, pmap_qenter);
	BIND(pmap_qremove, pmap_qremove);
	i->kmem_malloc = native_kmem_malloc;
	i->kmem_free = native_kmem_free;
	BIND(kernel_arena, &kernel_arena);
	BIND(callout_init, callout_init);
	BIND(callout_reset_sbt_on, callout_reset_sbt_on);
	BIND(callout_stop_safe, _callout_stop_safe);
	BIND(kern_clock_gettime, kern_clock_gettime);
	BIND(nanotime, nanotime);
	BIND(nanouptime, nanouptime);
	i->ticks = &ticks;
	i->hz = &hz;
	i->mp_ncpus = &mp_ncpus;
	BIND(kproc_create, kproc_create);
	BIND(kproc_kthread_add, kproc_kthread_add);
	BIND(kthread_exit, kthread_exit);
	BIND(kproc_exit, kproc_exit);
	/* BOOT's vnode-backed disk worker uses kernel-space uios, not user I/O. */
	BIND(kern_openat, kern_openat);
	BIND(kern_close, kern_close);
	BIND(kern_preadv, native_preadv);
	BIND(kern_pwritev, native_pwritev);
	BIND(kern_fsync, kern_fsync);
	i->fget = native_fget;
	BIND(finstall, finstall);
	BIND(cap_rights_init_, __cap_rights_init);
	i->fdrop = native_fdrop;
	BIND(kern_socket, kern_socket);
	BIND(kern_bindat, kern_bindat);
	BIND(kern_connectat, kern_connectat);
	BIND(kern_listen, kern_listen);
	BIND(kern_accept, kern_accept);
	BIND(kern_sendit, kern_sendit);
	BIND(kern_recvit, kern_recvit);
	BIND(kern_setsockopt, kern_setsockopt);
	BIND(kern_getsockopt, kern_getsockopt);
	BIND(kern_shutdown, kern_shutdown);
	BIND(kern_getsockname, kern_getsockname);
	BIND(kern_getpeername, kern_getpeername);
	i->free_soname = native_free_soname;
	BIND(kern_ioctl, kern_ioctl);
	BIND(sopoll, sopoll);
	BIND(soreceive, soreceive);
	BIND(sosend, sosend);
	BIND(m_freem, m_freem);
	/* Shared-memory window imports (lkl_kimports.h, all OPTIONAL): uipc_shm.c shm_map/shm_unmap, pmap_kextract and m_get2 are global text with one signature on 14.4, 11.4 and 11.0. */
	BIND(shm_map, shm_map);
	BIND(shm_unmap, shm_unmap);
	BIND(pmap_kextract, pmap_kextract);
	BIND(m_get2, m_get2);
	i->shm_file_info = native_shm_file_info;
	i->shm_create = native_shm_create;
	BIND(kern_ftruncate, kern_ftruncate);
	i->kq_op = native_kq_op;
	/* Relay imports (lkl_kimports.h v5, all OPTIONAL): uipc_syscalls.c kern_socketpair and sys_generic.c kern_writev / kern_readv are global text with one signature on 14.4, 11.4 and 11.0. */
	BIND(kern_socketpair, kern_socketpair);
	BIND(kern_writev, kern_writev);
	BIND(kern_readv, kern_readv);
	/* v5 reserved slot: native-only, does not change the PS5 wire ABI. */
	i->reserved[0] = (lkl_u64)(uintptr_t)native_guest_priority_apply;
#if LKL_CORE_TEST && __FreeBSD_version >= 1400000
	if (console_sched)
		i->sleep_pri = native_sleep_pri;
#endif
	i->soupcall_set = native_soupcall_set;
	i->soupcall_clear = native_soupcall_clear;
	i->solisten_upcall_set = native_solisten_upcall_set;
	i->so_setsockopt = native_so_setsockopt;
	i->so_getsockopt = native_so_getsockopt;
	i->so_shutdown = native_so_shutdown;
	i->so_sockaddr = native_so_sockaddr;
	i->endpoint_cred_set = native_endpoint_cred_set;
	/* K2/K3/K4 imports (endpoint processes, threads, vector entry, projection): real symbols, identical on both tiers. */
	i->copyinstr = native_copyinstr;
	BIND(pmap_enter, pmap_enter);
	BIND(pmap_remove, pmap_remove);
	BIND(pmap_protect, pmap_protect);
	BIND(vmspace_exec, NATIVE_VMSPACE_EXEC);
	BIND(vm_map_insert, NATIVE_VM_MAP_INSERT);
	BIND(vm_map_remove, NATIVE_VM_MAP_REMOVE);
	BIND(vm_map_lock_, _vm_map_lock);
	BIND(vm_map_unlock_, _vm_map_unlock);
	BIND(vmspace_acquire_ref, vmspace_acquire_ref);
	BIND(vmspace_free, vmspace_free);
	BIND(fork1, NATIVE_FORK1);
	BIND(thread_lock_flags_, thread_lock_flags_);
	BIND(mtx_unlock_spin_flags_, __mtx_unlock_spin_flags);
	BIND(kern_thr_alloc, NATIVE_KERN_THR_ALLOC);
	BIND(thread_cow_get, thread_cow_get);
	BIND(thread_cow_free, thread_cow_free);
	BIND(thread_free, thread_free);
	BIND(sched_fork_thread, sched_fork_thread);
	BIND(kern_thr_exit, kern_thr_exit);
	BIND(thread_single, thread_single);
	BIND(cpu_fork_kthread_handler, cpu_fork_kthread_handler);
	BIND(thread_alloc, NATIVE_THREAD_ALLOC);
	BIND(cpu_copy_thread, cpu_copy_thread);
	BIND(thread_link, thread_link);
	BIND(tidhash_add, tidhash_add);
	BIND(tdfind, tdfind);
	BIND(sched_add, sched_add);
	BIND(thread_exit, thread_exit);
	BIND(exit1, exit1);
	BIND(kern_wait6, kern_wait6);
	BIND(crhold, crhold);
	BIND(crfree, crfree);
	BIND(tdsignal, tdsignal);
	BIND(kern_sigaction, kern_sigaction);
	BIND(fpugetregs, fpugetregs);
	BIND(fpusetregs, fpusetregs);
#if LKL_CORE_TEST
	BIND(printf, printf);
#endif
#undef BIND
	k->magic = LKL_KABI_MAGIC;
	k->version = LKL_KABI_VERSION;
	k->size = sizeof(*k);
	k->target_major = __FreeBSD_version / 100000;
#if LKL_STOCK_11_0
	k->capabilities = LKL_KABI_CAP_STACK_SYSCALL_ARGS;
#else
	k->capabilities = 0;
#endif
#define X(s, f) k->s##_##f = LKL_OFF(s, f);
	LKL_KABI_OFFSETS(X)
#undef X
#define X(s, f) k->s##_##f = native_optional_##s##_##f;
	LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
#define X(s) k->sizeof_##s = sizeof(struct s);
	LKL_KABI_SIZES(X)
#undef X
#define LKL_KICK_SIG SIGRTMAX
#define UTICK_NS (stathz > 0 ? 1000000000u / (u_int)stathz : \
    hz > 0 ? 1000000000u / (u_int)hz : 0)
#define SYSENT_NARG_SIZE sizeof(((struct sysent *)0)->sy_narg)
#define SYSENT_FLAGS_SIZE sizeof(((struct sysent *)0)->sy_flags)
#define UFSSEL _ufssel
#define UGSSEL _ugssel
#define UCODESEL _ucodesel
#define UDATASEL _udatasel
#define LDT_MAX max_ldt_segment
#define PCB_DBREGS_WORD offsetof(struct pcb, pcb_flags)
#if __FreeBSD_version < 1400000
#define SRQ_HOLDTD 0
#endif
#define X(c) k->k_##c = (c);
	LKL_KABI_CONSTS(X)
#undef X
#undef LKL_KICK_SIG
#undef UTICK_NS
#undef SYSENT_NARG_SIZE
#undef SYSENT_FLAGS_SIZE
#undef UFSSEL
#undef UGSSEL
#undef UCODESEL
#undef UDATASEL
#undef LDT_MAX
#undef PCB_DBREGS_WORD
#if __FreeBSD_version < 1400000
#undef SRQ_HOLDTD
#endif
}
