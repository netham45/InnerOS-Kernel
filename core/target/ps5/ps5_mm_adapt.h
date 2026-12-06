/*
 * ps5_mm_adapt.h - the Sony 10.60 user-pmap entries the native projector (core/mm/mm_proj.c + mm_proj_target.inc) uses, bound once from the
 * loader's text/data bases (docs/PS5_PORT_PLAN.md 5.4, WP-M2/M3).  Owner: Ps5Mem.  Position independent, no libc, no kernel call except through
 * `struct ps5_mm_raw`; the host tests bind a scripted model of the same entries (tests/core_mm_ps5_host.c).
 *
 * Facts (docs/PS5_RESEARCH_ANSWERS.md 2, ~/ps5_kernel/research/B1_pmap.md Q6/Q7, own disassembly of kernel_1060.bin):
 *   pmap_enter(pmap, va, m, prot, flags, psind)   0x8e78f0  maps the 16 KiB descriptor m (PA at +0x30) as FOUR 4 KiB PTEs at va & ~0x3fff; returns 0;
 *                                                  a missing page-table page is taken from a preallocated pool and PANICS when the pool is empty
 *                                                  (0x8f7460), so PMAP_ENTER_NOSLEEP does not exist on this kernel: `flags` bit 1 = write access only.
 *   pmap_remove(pmap, sva, eva)                   0x8e47e0  whole 16 KiB groups; the leaf loop ends on cursor == eva, so BOTH bounds must be 16 KiB
 *                                                  aligned.  Group presence: the loop tests PTE0 != 0, the one-group fast path (eva == sva+0x4000)
 *                                                  tests PTE0 & 0x0050000000000001 (V | b52 | b54): PTE0 must keep V set while anything of the group is mapped.
 *                                                  The leaf helper 0x8e5910 xchg-clears the four PTEs, ORs their flags, dec pm_stats.resident_count (ONE per group)
 *                                                  and dereferences the old PTE0's PA only for a managed (0x400) PTE.
 *   pmap_invalidate_4k(pmap, va)                  0x8e2a40  one 4 KiB leaf; pmap_invalidate_page 0x8e2ba0 = the four leaves of a group.
 *   pmap lock word at pmap+0x18 (struct mtx 0x20), root PML4 pointer at pmap+0x20 (a kernel VA), page tables read through the DMAP:
 *   DMAP_BASE = 0xffff800000000000 | (u32)[0x39b1194] << 39 | (s32)[0x39b1198] << 30 (data raw offsets, bound with the DATA base).
 */
#ifndef PS5_MM_ADAPT_H
#define PS5_MM_ADAPT_H

#include "ps5_abi.h"

/* Firmware-owned geometry and pmap layout are captured at bind. */
extern ps5_u64 ps5_group_bytes, ps5_slot_bytes;
extern ps5_u32 ps5_pmap_lock_word, ps5_pmap_pml4;
#define PS5_GROUP_BYTES ps5_group_bytes
#define PS5_SLOT_BYTES ps5_slot_bytes
#define PS5_PMAP_LOCK_WORD ps5_pmap_lock_word
#define PS5_PMAP_PML4 ps5_pmap_pml4
extern ps5_u32 ps5_memattr_wb;
#define PS5_MEMATTR_WB ps5_memattr_wb

struct ps5_mm_raw {
    int  (*pmap_enter)(void *pmap, ps5_u64 va, void *m, ps5_u32 prot, ps5_u32 flags, ps5_u32 psind);
    void (*pmap_remove)(void *pmap, ps5_u64 sva, ps5_u64 eva);
    void (*invalidate_4k)(void *pmap, ps5_u64 va);
    void (*invalidate_page)(void *pmap, ps5_u64 va);
    void (*invalidate_range)(void *pmap, ps5_u64 sva, ps5_u64 eva);
    void (*mtx_lock)(void *lock_word, int opts, const char *file, int line);     /* __mtx_lock_flags (the table's raw mtx_lock_flags_) */
    void (*mtx_unlock)(void *lock_word, int opts, const char *file, int line);   /* __mtx_unlock_flags */
    void *(*dmap)(ps5_u64 pa);                                                   /* physical address -> DMAP virtual address */
    void (*pmap_map_pa)(void *pmap, ps5_u64 sva, ps5_u64 eva, ps5_u64 pa, ps5_u32 prot, ps5_u32 memattr);
    void *kernel_pmap;
    void (*invalidate_cache)(void);                                              /* global write-back + invalidate of every CPU cache (0x8e3140); NULL in tests that do not model it */
    int (*read_user)(void *pmap, ps5_u64 va, ps5_u64 *value); /* G0: fault-safe user read */
};

struct lkl_kimports;
/* Bind the entries: base + raw offsets, the lock functions from the already bound kimports (their raw 10.60 entries), the DMAP formula over the two data dwords. */
void ps5_mm_bind(const struct ps5_bases *b, const struct lkl_kimports *imp);
/* Tests bind scripted entries instead. */
void ps5_mm_bind_raw(const struct ps5_mm_raw *raw);
const struct ps5_mm_raw *ps5_mm_raw_get(void);

/* pmap_enter wrapper: va must be 16 KiB aligned and prot a plain R/W/X mask.  0, or a positive errno (22 = refused before any kernel call, 12 = the kernel returned nonzero). */
int ps5_mm_enter(void *pmap, ps5_u64 va, void *descriptor, ps5_u32 prot, ps5_u32 flags);
/* Probe-only: pass prot=0 to Sony without relaxing the production enter contract. */
int ps5_mm_enter_dark(void *pmap, ps5_u64 va, void *descriptor);
/* pmap_remove wrapper over whole groups: both bounds 16 KiB aligned (else 22 and NOTHING is called: an unaligned end overruns past eva on this kernel). */
int ps5_mm_remove(void *pmap, ps5_u64 sva, ps5_u64 eva);
/* Physical-range mapper wrapper (no vm_page): sva and pa 16 KiB aligned, length a multiple of 16 KiB, prot R|W|X mask with READ, memattr < 8.  0, or 22 (refused before any kernel call). */
int ps5_mm_map_pa(void *pmap, ps5_u64 sva, ps5_u64 bytes, ps5_u64 pa, ps5_u32 prot, ps5_u32 memattr);

struct ps5_mm_stats {
    ps5_u32 enters, removes, refused;
    ps5_u32 pte_edits;          /* 4 KiB PTEs rewritten by mm_pte.c */
    ps5_u32 invalidates;        /* pmap_invalidate_4k / _page calls */
};
void ps5_mm_stats(struct ps5_mm_stats *out);
void ps5_mm_stat_edit(unsigned pte_edits, unsigned invalidates);    /* mm_pte.c */

#endif
