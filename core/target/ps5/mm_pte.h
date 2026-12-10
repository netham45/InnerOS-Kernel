/*
 * mm_pte.h - core-owned 4 KiB protection of a 16 KiB-mapped user granule (docs/PS5_PORT_PLAN.md 5.4, WP-M3).  Owner: Ps5Mem.
 *
 * Sony's pmap_enter maps one contiguous 16 KiB descriptor. This module locates
 * its four PTEs through the DMAP, then edits slots under the pmap lock with
 * TLB invalidation. Protection-only edits preserve PA, accessed/dirty, wired,
 * managed, cache and Sony protection-code bits. The independent-frame install
 * replaces PA and clears the accounted dark scaffold's software marker.
 *
 * Hole encoding (a slot Linux has no mapping for, or PROT_NONE): V stays SET, U and RW are clear, NX is set.  The user gets a protection fault
 * (error code P=1), never a mapping of whatever the owner frame holds, and Sony's own removal logic keeps seeing a live group: pmap_remove's one-group fast
 * path tests PTE0 & (V | b52 | b54) and would skip the whole group if slot 0 were a V=0 hole (ps5_mm_adapt.h).
 *
 * Access encoding: LKL_MM_PROT_READ 1 | WRITE 2 | EXEC 4; x86 has no write-only or execute-only mapping, so a nonzero access always includes READ.
 * Return values are negative errnos (-2 ENOENT: the group has no page-table path or PTE0 is not valid: nothing is mapped there; -22 EINVAL).
 */
#ifndef PS5_MM_PTE_H
#define PS5_MM_PTE_H

#include "ps5_mm_adapt.h"

extern ps5_u64 ps5_pte_v, ps5_pte_rw, ps5_pte_u, ps5_pte_ps;
extern ps5_u64 ps5_pte_nx, ps5_pte_frame, ps5_pte_seen, ps5_pte_accessed;
extern ps5_u64 ps5_leaf_2m_frame;
#define PS5_PTE_V ps5_pte_v
#define PS5_PTE_RW ps5_pte_rw
#define PS5_PTE_U ps5_pte_u
#define PS5_PTE_PS ps5_pte_ps
#define PS5_PTE_NX ps5_pte_nx
#define PS5_PTE_FRAME ps5_pte_frame
#define PS5_PTE_SEEN ps5_pte_seen
#define PS5_PTE_ACCESSED ps5_pte_accessed
void ps5_pte_fw_bind(void);

#define PS5_ACC_R 1u
#define PS5_ACC_W 2u
#define PS5_ACC_X 4u

/* Pure encoders (host-tested without a kernel). */
unsigned ps5_pte_access(ps5_u64 pte);                         /* user access a PTE grants: 0 for V=0 or U=0 */
ps5_u64 ps5_pte_with_access(ps5_u64 pte, unsigned access);    /* the PTE with exactly that access; 0 => hole encoding */

/* Locate the four PTEs of the group at va (16 KiB aligned) WITHOUT locking: for the caller that already holds the pmap lock.  NULL when no leaf path exists. */
volatile ps5_u64 *ps5_pte_locate(void *pmap, ps5_u64 va);

/* Snapshot of the group under the pmap lock: pte[4] and the per-slot accessible mask (bit i = slot i grants user access).  0, or -ENOENT. */
int ps5_pte_read(void *pmap, ps5_u64 va, ps5_u64 pte[4], unsigned *accessible);
/* Keep Sony's pmap lock across the dark enter and all four frame rewrites:
 * another native pmap operation must not observe a partially installed group. */
void ps5_pte_group_lock(void *pmap);
void ps5_pte_group_unlock(void *pmap);
/* Replace all four frames and accesses in an already accounted, initially
 * inaccessible 16 KiB scaffold. Clear its Sony software marker, set the
 * x86 Accessed bit, and keep every slot present (holes supervisor-only). */
int ps5_pte_set_frames(void *pmap, ps5_u64 va, const ps5_u64 pa[4],
                       const unsigned char want[4]);

/* Set slot i of the group to want[i] for every i in slot_mask.  Returns the number of PTEs changed (>= 0) or -ENOENT/-EINVAL; *accessible (optional) = the accessible
 * mask after the edit (0 means the group holds no accessible slot: the caller may remove it). */
int ps5_pte_set(void *pmap, ps5_u64 va, unsigned slot_mask, const unsigned char want[4], unsigned *accessible);
/* As set(), but only if the existing group's four frames equal pa[].
 * -ENOENT means an empty group, -E2BIG a native 2 MiB PDE leaf,
 * -EEXIST another owner or a removable dark scaffold, -EOPNOTSUPP an
 * unsupported 1 GiB PDP leaf or malformed nonremovable group. No mismatch
 * edits a slot; comparison and edit share one pmap lock. */
int ps5_pte_set_if_frames(void *pmap, ps5_u64 va, const ps5_u64 pa[4],
                          const unsigned char want[4]);
/* Independent-frame MAP_SLOTS may reuse only an unmanaged group: a managed
 * Sony entry's PV must be removed before rewriting its access. */
int ps5_pte_set_if_frames_unmanaged(void *pmap, ps5_u64 va,
                                     const ps5_u64 pa[4], const unsigned char want[4]);


/* For every i in slot_mask: access(i) &= allowed (never an upgrade); a result without READ becomes a hole. Same returns as ps5_pte_set. */
int ps5_pte_restrict(void *pmap, ps5_u64 va, unsigned slot_mask, unsigned allowed, unsigned *accessible);


/* ---- 2 MiB leaves in a user pmap (docs/PS5_PT_CAPACITY_DESIGN.md L1) ---------------------------------------------------------------------------------------
 * The physical-range mapper (0x8f2d80) installs unmanaged 2 MiB PDE leaves into an ABSENT PDE; pmap_remove of a WHOLE leaf is clean; a partial range or a pmap_enter into a leaf makes Sony demote (a PT page
 * from the pool: a panic when it is empty).  The core therefore never hands Sony a partial leaf: it drops the whole leaf itself (ps5_pde_drop_leaves) before any operation that touches part of one. */
#define PS5_WINDOW_BYTES (2ull << 20)
#define PS5_WINDOW_NONE  (~0ull)

/* The page-directory entry of the 2 MiB window containing va: 0 with *e = the raw entry (0 = empty) when a PD page exists, -ENOENT when the PML4/PDP level is absent. */
int ps5_pde_probe(void *pmap, ps5_u64 va, ps5_u64 *e);
/* Base of the first window in [sva, eva) whose PDE is a PS (2 MiB leaf) entry, PS5_WINDOW_NONE when there is none.  Absent upper levels are skipped (cheap on a sparse address space). */
ps5_u64 ps5_pde_next_leaf(void *pmap, ps5_u64 sva, ps5_u64 eva);
/* The first run of consecutive present PDE windows (page table or 2 MiB leaf) in [sva, eva): its base (>= the window of sva), *run_end its end (a window multiple, not clipped to eva); PS5_WINDOW_NONE when
 * none.  Lets UNMAP/PROTECT skip the (usually huge) never-projected parts of a range without a pmap call or a per-granule walk. */
ps5_u64 ps5_pde_next_run(void *pmap, ps5_u64 sva, ps5_u64 eva, ps5_u64 *run_end);
/* Remove every leaf window intersecting [sva, eva) whole (pmap_remove of the full 2 MiB range each).  Returns how many were dropped. */
unsigned ps5_pde_drop_leaves(void *pmap, ps5_u64 sva, ps5_u64 eva);

#endif
