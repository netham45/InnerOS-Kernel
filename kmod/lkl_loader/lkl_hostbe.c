/*
 * lkl_hostbe.c - the native FreeBSD host backend (core/include/lkl_host_backend.h, docs/HOST_VIEW.md): the guest's view of the FreeBSD machine under it.
 * Native kernel code with the real headers; the core sees only the function table `lkl_native_host_backend` (kimports->host_backend).
 *
 * Locking: allproc under sx_slock for the list; a process is found under it and its vmspace referenced (vmspace_acquire_ref) before the list lock is dropped, exactly as
 * kern_proc_vmmap_out does; the vm_map is read under vm_map_lock_read into the caller's kernel snapshot buffer and unlocked before the member returns.
 * No FreeBSD lock is held while the core copies to its caller.
 *
 * Foreground: FreeBSD has no foreground-app concept; `active` is the pid an operator (or the guest, /proc/host/active) set, validated to exist (a process that has since
 * exited reads as ESRCH).  Pools: FreeBSD has none beyond the page counters.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/ucred.h>
#include <sys/mman.h>
#include <sys/vmmeter.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_pageout.h>
#include <vm/vm_param.h>
#include <vm/vm_page.h>
#include <vm/vm_phys.h>
#include <machine/vmparam.h>
#include <machine/pmap.h>
#include <machine/cpufunc.h>
#include <machine/specialreg.h>
#include "lkl_loader.h"
#include "lkl_host_backend.h"

#if __FreeBSD_version >= 1400000
#define HB_ENTRY_FOREACH(e, map) VM_MAP_ENTRY_FOREACH(e, map)
#else
#define HB_ENTRY_FOREACH(e, map) for ((e) = (map)->header.next; (e) != &(map)->header; (e) = (e)->next)
#endif

static volatile pid_t hb_active_pid;

static void
hb_name(char *dst, size_t cap, const char *src)
{
	strlcpy(dst, src, cap);
}

static int
hb_mem_info(struct lkl_host_mem_info *o)
{
	o->page_size = PAGE_SIZE;
	o->total_pages = vm_cnt.v_page_count;
#if __FreeBSD_version >= 1200000
	o->free_pages = vm_free_count();
#else
	o->free_pages = vm_cnt.v_free_count;
#endif
#if __FreeBSD_version >= 1300000
	o->wired_pages = vm_wire_count();
#else
	o->wired_pages = vm_cnt.v_wire_count;
#endif
	o->valid = LKL_HOST_MEM_V_TOTAL | LKL_HOST_MEM_V_FREE | LKL_HOST_MEM_V_WIRED;
	o->npools = 0;
	return (0);
}

static int
hb_proc_list(lkl_u32 skip, lkl_u32 *pids, lkl_u32 max, lkl_u32 *total)
{
	struct proc *p;
	lkl_u32 n = 0;

	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		if (n >= skip && n - skip < max)
			pids[n - skip] = p->p_pid;
		n++;
	}
	sx_sunlock(&allproc_lock);
	*total = n;
	return (0);
}

/* Find `pid` and return its vmspace referenced (NULL vm for a kernel process); fills the scalar fields.  0 or ESRCH. */
static int
hb_find(lkl_u32 pid, struct lkl_host_proc_info *info, struct vmspace **vmp)
{
	struct proc *p;

	*vmp = NULL;
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		if ((lkl_u32)p->p_pid != pid)
			continue;
		if (info != NULL) {
			info->pid = pid;
			info->nthreads = p->p_numthreads;
			info->state = p->p_state == PRS_NORMAL ? LKL_HOST_PS_NORMAL :
			    p->p_state == PRS_ZOMBIE ? LKL_HOST_PS_ZOMBIE : LKL_HOST_PS_NEW;
			hb_name(info->name, sizeof(info->name), p->p_comm);
		}
		if (vmp != NULL && p->p_state == PRS_NORMAL)
			*vmp = vmspace_acquire_ref(p);
		sx_sunlock(&allproc_lock);
		return (0);
	}
	sx_sunlock(&allproc_lock);
	return (LKL_ESRCH);
}

static const char *
hb_label(vm_map_entry_t e, lkl_u32 *shared, int *kind)
{
	vm_object_t obj;

	*shared = 0;
	*kind = 0;
	if (e->eflags & MAP_ENTRY_IS_SUB_MAP)
		return ("[submap]");
	obj = e->object.vm_object;
	if (obj == NULL)
		return ("");
	if ((e->eflags & MAP_ENTRY_COW) == 0 && obj->type != OBJT_DEFAULT && obj->type != OBJT_SWAP)
		*shared = LKL_HOST_MAP_F_SHARED;
	switch (obj->type) {
	case OBJT_VNODE:
		*kind = 1;
		return ("[file]");
	case OBJT_DEVICE: case OBJT_MGTDEVICE: case OBJT_SG: case OBJT_PHYS:
		*kind = 2;
		return ("[device]");
	default:
		return ("");
	}
}

static int
hb_proc_info(lkl_u32 pid, struct lkl_host_proc_info *o)
{
	struct vmspace *vm;
	vm_map_entry_t e;
	vm_map_t map;
	lkl_u64 anon = 0, file = 0, dev = 0, mapped = 0;
	int err;

	err = hb_find(pid, o, &vm);
	if (err != 0)
		return (err);
	if (vm == NULL)
		return (0);
	map = &vm->vm_map;
	vm_map_lock_read(map);
	HB_ENTRY_FOREACH(e, map) {
		lkl_u32 sh;
		int kind;
		lkl_u64 len = e->end - e->start;

		(void)hb_label(e, &sh, &kind);
		if (e->eflags & MAP_ENTRY_IS_SUB_MAP)
			continue;
		mapped += len;
		if (kind == 1)
			file += len;
		else if (kind == 2)
			dev += len;
		else
			anon += len;
	}
	vm_map_unlock_read(map);
	vmspace_free(vm);
	hb_name(o->mem[0].name, sizeof(o->mem[0].name), "anonymous"); o->mem[0].bytes = anon;
	hb_name(o->mem[1].name, sizeof(o->mem[1].name), "file"); o->mem[1].bytes = file;
	hb_name(o->mem[2].name, sizeof(o->mem[2].name), "device"); o->mem[2].bytes = dev;
	hb_name(o->mem[3].name, sizeof(o->mem[3].name), "mapped"); o->mem[3].bytes = mapped;
	o->nmem = 4;
	vm = NULL;
	return (0);
}

static int
hb_proc_maps(lkl_u32 pid, lkl_u32 skip, struct lkl_host_map_entry *ents, lkl_u32 max, lkl_u32 *nout, lkl_u32 *total, lkl_u64 *gen)
{
	struct vmspace *vm;
	vm_map_entry_t e;
	vm_map_t map;
	lkl_u32 n = 0, stored = 0;
	int err;

	err = hb_find(pid, NULL, &vm);
	if (err != 0)
		return (err);
	if (vm == NULL)
		return (LKL_ESRCH);
	map = &vm->vm_map;
	vm_map_lock_read(map);
	HB_ENTRY_FOREACH(e, map) {
		lkl_u32 sh;
		int kind;
		const char *label = hb_label(e, &sh, &kind);

		if (e->eflags & MAP_ENTRY_IS_SUB_MAP)
			continue;
		if (n >= skip && stored < max) {
			struct lkl_host_map_entry *o = &ents[stored++];

			o->start = e->start;
			o->end = e->end;
			o->offset = e->offset;
			o->inode = 0;
			o->prot = ((e->protection & VM_PROT_READ) ? LKL_HOST_MAP_R : 0) |
			    ((e->protection & VM_PROT_WRITE) ? LKL_HOST_MAP_W : 0) |
			    ((e->protection & VM_PROT_EXECUTE) ? LKL_HOST_MAP_X : 0);
			o->flags = sh;
			hb_name(o->name, sizeof(o->name), label);
		}
		n++;
	}
	*gen = map->timestamp;
	vm_map_unlock_read(map);
	vmspace_free(vm);
	*nout = stored;
	*total = n;
	return (0);
}

static int
hb_active_get(lkl_u32 *pid, char name[LKL_HOST_NAME_MAX])
{
	struct lkl_host_proc_info info;
	struct vmspace *vm;
	pid_t want = hb_active_pid;
	int err;

	if (want == 0)
		return (LKL_ENOENT);
	bzero(&info, sizeof(info));
	err = hb_find((lkl_u32)want, &info, &vm);
	if (err != 0)
		return (err);
	if (vm != NULL)
		vmspace_free(vm);
	*pid = (lkl_u32)want;
	hb_name(name, LKL_HOST_NAME_MAX, info.name);
	return (0);
}

static int
hb_active_set(lkl_u32 pid)
{
	struct vmspace *vm;
	int err = hb_find(pid, NULL, &vm);

	if (err != 0)
		return (err);
	if (vm != NULL)
		vmspace_free(vm);
	hb_active_pid = (pid_t)pid;
	return (0);
}

static int
hb_phys_info(lkl_u64 *phys_max, lkl_u64 *dmap_base)
{
	*phys_max = 1ull << 48;
	*dmap_base = PHYS_TO_DMAP(0);
	return (0);
}

/*
 * Is the direct-map page of physical address pa present in the kernel page tables?  PHYS_TO_DMAP never checks: a read of a direct-map address no PTE covers (a hole above the
 * last RAM, a range the kernel did not map) is a kernel page fault, i.e. a panic of the machine under the guest.  So every access walks the kernel's own tables first, the
 * way the hardware does (read-only, no lock: a racing demotion or promotion of a direct-map entry swaps one valid entry for another).  The tables themselves are RAM the
 * direct map covers.  An absent page is EFAULT to the guest, what /dev/mem answers for an address it cannot read.
 */
static int
hb_dmap_mapped(vm_paddr_t pa)
{
	const volatile uint64_t *tbl;
	uint64_t e;
	vm_offset_t va;

	if (pa >= DMAP_MAX_ADDRESS - DMAP_MIN_ADDRESS)
		return (0);
	va = DMAP_MIN_ADDRESS + pa;
#if __FreeBSD_version >= 1400000
	tbl = (const volatile uint64_t *)kernel_pmap->pm_pmltop;
	if ((rcr4() & CR4_LA57) != 0) {		/* five-level paging: the top table is the PML5, one more step to the PML4 */
		e = tbl[(va >> PML5SHIFT) & 0x1ff];
		if ((e & X86_PG_V) == 0)
			return (0);
		tbl = (const volatile uint64_t *)(DMAP_MIN_ADDRESS + (e & PG_FRAME));
	}
#else
	tbl = (const volatile uint64_t *)kernel_pmap->pm_pml4;
#endif
	e = tbl[(va >> PML4SHIFT) & 0x1ff];
	if ((e & X86_PG_V) == 0)
		return (0);
	tbl = (const volatile uint64_t *)(DMAP_MIN_ADDRESS + (e & PG_FRAME));
	e = tbl[(va >> PDPSHIFT) & 0x1ff];
	if ((e & X86_PG_V) == 0)
		return (0);
	if ((e & X86_PG_PS) != 0)
		return (1);			/* 1 GiB leaf */
	tbl = (const volatile uint64_t *)(DMAP_MIN_ADDRESS + (e & PG_FRAME));
	e = tbl[(va >> PDRSHIFT) & 0x1ff];
	if ((e & X86_PG_V) == 0)
		return (0);
	if ((e & X86_PG_PS) != 0)
		return (1);			/* 2 MiB leaf */
	tbl = (const volatile uint64_t *)(DMAP_MIN_ADDRESS + (e & PG_FRAME));
	e = tbl[(va >> PAGE_SHIFT) & 0x1ff];
	return ((e & X86_PG_V) != 0);
}

/* Every page of [pa, pa + len) is in the direct map (len >= 1, wrapping already refused by the core). */
static int
hb_phys_span_mapped(lkl_u64 pa, lkl_u32 len)
{
	lkl_u64 p, end = pa + len;

	for (p = pa & ~(lkl_u64)PAGE_MASK; p < end; p += PAGE_SIZE)
		if (!hb_dmap_mapped(p))
			return (0);
	return (1);
}

static int
hb_phys_read(lkl_u64 pa, void *buf, lkl_u32 len)
{
	if (!hb_phys_span_mapped(pa, len))
		return (LKL_EFAULT);
	bcopy((const void *)(DMAP_MIN_ADDRESS + pa), buf, len);
	return (0);
}

static int
hb_phys_write(lkl_u64 pa, const void *buf, lkl_u32 len)
{
	if (!hb_phys_span_mapped(pa, len))
		return (LKL_EFAULT);
	bcopy(buf, (void *)(DMAP_MIN_ADDRESS + pa), len);
	return (0);
}

/*
 * A page the guest may map: PHYS_TO_VM_PAGE is no test.  amd64 indexes vm_page_array densely over the whole RAM range, holes included, so for ROM or a reserved range
 * it answers a zeroed, never initialised descriptor and pmap_enter on that crashes.  vm_phys_paddr_to_vm_page looks the address up in the physical segments (the memory the VM
 * really manages) and answers NULL for everything else.
 */
static int
hb_phys_page_ok(lkl_u64 pa)
{
	return (vm_phys_paddr_to_vm_page((vm_paddr_t)pa) != NULL ? 0 : LKL_ENXIO);
}

extern const struct lkl_host_fs_ops lkl_freebsd_host_fs_ops;
extern const struct lkl_host_exec_ops lkl_freebsd_host_exec_ops;

const struct lkl_host_backend lkl_native_host_backend = {
	.size = sizeof(struct lkl_host_backend),
	.version = LKL_HOST_BACKEND_VERSION,
	.name = "freebsd",
	.mem_info = hb_mem_info,
	.proc_list = hb_proc_list,
	.proc_info = hb_proc_info,
	.proc_maps = hb_proc_maps,
	.active_get = hb_active_get,
	.active_set = hb_active_set,
	.phys_info = hb_phys_info,
	.phys_read = hb_phys_read,
	.phys_write = hb_phys_write,
	.phys_page_ok = hb_phys_page_ok,
	.fs = &lkl_freebsd_host_fs_ops,			/* lkl_hostfs.c: the host file tree (innerhostfs) */
	.exec = &lkl_freebsd_host_exec_ops,		/* lkl_hostfs.c: host programs (binfmt_host) */
};
