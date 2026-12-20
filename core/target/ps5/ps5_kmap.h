/*
 * ps5_kmap.h - the core's own 4 KiB mappings in the KERNEL pmap (docs/PS5_OWNED_PAGE_TABLES.md section 6).  Owner: Ps5Mem.  Position independent, no libc.
 *
 * Guest frames reach kernel virtual addresses in two ways: Linux's hosted vmalloc / per-CPU aliases of RAM frames (core/host/host_mem.c) and the donated RAM arena.  Sony's mappers (pmap_qenter, the physical-range
 * mapper, pmap_remove) map and unmap 16 KiB groups of one descriptor, so a 4 KiB Linux vmalloc page had to be allocated, aligned and freed in 16 KiB blocks.  The core now writes the 4 KiB PTEs itself:
 *
 *   * the KVA is the core's own kva_alloc reservation.  The kernel grew the kernel page tables over it (pmap_growkernel pre-creates one page-table page per 2 MiB), so the page-table page behind every PDE of the
 *     range exists, is empty and is never freed or reused by Sony while the reservation lives (kernel page-table pages are never freed; pmap_remove does no page-table accounting for kernel addresses);
 *   * every operation runs under the kernel pmap's own mutex (the word Sony's pmap_enter / pmap_remove take), writes PTEs of that page-table page only (never a PDE, except the explicit 2 MiB leaf below) and
 *     never touches Sony's accounting (resident_count, wire counts, pv lists): the mappings are unmanaged and have no vm_page;
 *   * a range that needs a table page that is not there (a PDE that is empty, or a leaf) is refused (ENOENT), never created: the core does not take page-table pages from Sony's pool for these mappings;
 *   * every change that removes or replaces a translation is followed by pmap's all-CPU invalidation of the kernel range (raw->invalidate_range under the lock: the same call and the same all-CPU shootdown as
 *     ps5_ownpt.c, for kernel addresses every CPU is in the active set).  A first install needs none (x86 caches no not-present entries).  One exception, owned by host_mem.c: the guest's vunmap of a hosted alias
 *     (ps5_kmap_unmap_lazy) clears the PTE at once and leaves the invalidation to ps5_kmap_flush, which the guest's flush_tlb_kernel_range reaches before Linux reuses the address (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md 8b).
 *
 * Results are positive errno values: 22 EINVAL, 2 ENOENT (no page-table page behind the address), 17 EEXIST (a PTE is already present: the arena is never mapped twice).
 */
#ifndef PS5_KMAP_H
#define PS5_KMAP_H

#include "ps5_abi.h"

#define PS5_KMAP_PAGE 4096ull

/* Map n frames: the 4 KiB page kva + 4096*i -> pa[i] (4 KiB aligned), read/write, write-back, supervisor, no execute.  All or nothing: nothing is written unless every page of the range has its page-table page and an empty PTE. */
int ps5_kmap_map(ps5_u64 kva, const ps5_u64 *pa, unsigned n);
/* Clear every present PTE of [kva, kva + bytes) and invalidate the range on every CPU.  Returns the number of PTEs cleared. */
ps5_u64 ps5_kmap_unmap(ps5_u64 kva, ps5_u64 bytes);
/* The same PTE clear without the all-CPU invalidate: other CPUs may keep using the translations they cached until ps5_kmap_flush covers them (the guest's vunmap semantics, host_mem.c).  The caller must flush every
 * page this cleared before it maps that address again, before it hands the frame to anyone who needs no stale view of it, and before kva_free.  Returns the number of PTEs cleared (0: nothing was cached to flush). */
ps5_u64 ps5_kmap_unmap_lazy(ps5_u64 kva, ps5_u64 bytes);
/* Invalidate [kva, kva + bytes) (rounded out to 4 KiB) on every CPU, synchronously (every CPU has dropped the translations when this returns).  Needs interrupts enabled, like every all-CPU shootdown of the kernel pmap. */
void ps5_kmap_flush(ps5_u64 kva, ps5_u64 bytes);
/* Counters since boot (TSC cycles).  unmap_*: every ps5_kmap_unmap / _lazy call; `single` = calls of exactly one page (a Linux pte_clear), `lazy` = calls that left the invalidate to ps5_kmap_flush, `if_off` = synchronous calls made with
 * interrupts disabled (the all-CPU invalidate would hit its ud2).  flush_*: ps5_kmap_flush calls, the pages of their ranges, cycles per call summed / worst, calls made with interrupts disabled. */
struct ps5_kmap_stats {
    ps5_u64 unmap_calls, unmap_pages, unmap_cleared, unmap_single, unmap_cycles, unmap_max_cycles, unmap_if_off, unmap_lazy;
    ps5_u64 flush_calls, flush_pages, flush_cycles, flush_max_cycles, flush_if_off;
};
void ps5_kmap_stats_get(struct ps5_kmap_stats *out);
/* The page-directory entry of a kernel address (read-only walk through the DMAP; 0 when the PML4 / PDP entry is empty or a 1 GiB leaf). */
volatile ps5_u64 *ps5_kmap_pde(ps5_u64 kva);
/* Is the kernel virtual address translated in the kernel pmap (read-only walk through the DMAP, a leaf at any level counts)?  The only safe way to ask before dereferencing an address no code of the core mapped itself. */
int ps5_kmap_mapped(ps5_u64 kva);
/* One 2 MiB leaf (kva and pa 2 MiB aligned, read/write, write-back): replaces the PDE of the region, which must be the empty page-table page the kernel pre-created (the caller has saved it, see ps5_ram.c) or empty.
 * 22 / 2 / 17 as above (17: the PDE is already a leaf).  The leaf is removed by the caller restoring the saved PDE (ps5_kmap_leaf_restore). */
int ps5_kmap_leaf2m(ps5_u64 kva, ps5_u64 pa);
/* Put `saved` (0 or the original PDE) back into the PDE of the 2 MiB region at kva when it is a leaf whose frame satisfies `pa_ok`; invalidates the region on every CPU.  0 = restored, 1 = it was not such a leaf. */
int ps5_kmap_leaf_restore(ps5_u64 kva, ps5_u64 saved, int (*pa_ok)(ps5_u64 pa));

#endif
