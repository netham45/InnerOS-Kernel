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
#define PS5_ACC_A 8u                                          /* ps5_ownpt.c installs only: the entry starts with its accessed bit set (Linux's entry is young, LKL_MM_PROJECT_F_YOUNG) */

/* Pure encoders (host-tested without a kernel). */
unsigned ps5_pte_access(ps5_u64 pte);                         /* user access a PTE grants: 0 for V=0 or U=0 */
ps5_u64 ps5_pte_with_access(ps5_u64 pte, unsigned access);    /* the PTE with exactly that access; 0 => hole encoding */

/* Locate the four PTEs of the group at va (16 KiB aligned) WITHOUT locking: for the caller that already holds the pmap lock.  NULL when no leaf path exists. */
volatile ps5_u64 *ps5_pte_locate(void *pmap, ps5_u64 va);

/* Snapshot of the group under the pmap lock: pte[4] and the per-slot accessible mask (bit i = slot i grants user access).  0, or -ENOENT. */
int ps5_pte_read(void *pmap, ps5_u64 va, ps5_u64 pte[4], unsigned *accessible);
/* Keep Sony's pmap lock across several operations on one pmap: the core's own page tables (ps5_ownpt.c) edit under it, so another native pmap operation never observes a half-done change. */
void ps5_pte_group_lock(void *pmap);
void ps5_pte_group_unlock(void *pmap);

/* Set slot i of the group to want[i] for every i in slot_mask.  Returns the number of PTEs changed (>= 0) or -ENOENT/-EINVAL; *accessible (optional) = the accessible
 * mask after the edit (0 means the group holds no accessible slot: the caller may remove it). */
int ps5_pte_set(void *pmap, ps5_u64 va, unsigned slot_mask, const unsigned char want[4], unsigned *accessible);

/* The page-directory entry of the 2 MiB window containing va: 0 with *e = the raw entry (0 = empty) when a PD page exists, -ENOENT when the PML4/PDP level is absent. */
int ps5_pde_probe(void *pmap, ps5_u64 va, ps5_u64 *e);

#endif
