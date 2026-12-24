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
extern ps5_u32 ps5_pmap_lock_word, ps5_pmap_pml4, ps5_pmap_active;
#define PS5_GROUP_BYTES ps5_group_bytes
#define PS5_SLOT_BYTES ps5_slot_bytes
#define PS5_PMAP_LOCK_WORD ps5_pmap_lock_word
#define PS5_PMAP_PML4 ps5_pmap_pml4
#define PS5_PMAP_ACTIVE ps5_pmap_active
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
    void *kernel_pmap;
    void (*invalidate_cache)(void);                                              /* global write-back + invalidate of every CPU cache (0x8e3140); NULL in tests that do not model it */
    int (*read_user)(void *pmap, ps5_u64 va, ps5_u64 *value); /* G0: fault-safe user read */
    /* Same-CPU invlpg of [sva, eva) when `pmap` is the address space loaded on THIS CPU (CR3 frame == the pmap's PML4 frame); returns 1 when it was current and the pages were flushed, 0 when not (nothing done).  Never a remote
     * broadcast.  NULL in tests that do not model it. */
    int (*invalidate_local)(void *pmap, ps5_u64 sva, ps5_u64 eva);
    int (*change_attr)(ps5_u64 va, ps5_u64 size, int mode);                      /* Sony's pmap_change_attr (0x8e2940): the kernel pmap's memory type of [va, va + size), demoting leaves; 0 or an errno.  NULL in tests that do not model it */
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

/* the op that issued an ps5_ownpt.c invalidate: ps5_own_map, ps5_own_set (+ set_2m), ps5_own_unmap, prot_range; everything else (rollback, table frees, leaf drops outside those, release, evict) is OTHER */
enum { PS5_INVAL_MAP, PS5_INVAL_SLOTS, PS5_INVAL_UNMAP, PS5_INVAL_PROT, PS5_INVAL_OTHER, PS5_INVAL_KINDS };
/* what a PTE rewrite did to a translation a CPU may hold (the strongest of a call's slots, order CLEAR > FRAME > NARROW > WIDEN > DONLY):
 *   WIDEN   same frame and attributes, access only gained (RO -> RW, NX cleared);   NARROW  access lost, or lost and gained (RW -> RO, NX set);
 *   FRAME   another frame or other attribute bits (the translation is simply different);   DONLY  only the Dirty/Accessed bits differ;   CLEAR  a present entry removed;
 *   OTHER   no PTE of an op (fresh RAMMAP install, table free flush, rollback, release, evict, leaf drop).
 * Only WIDEN and DONLY are ever answered without the all-CPU shootdown (ps5_own_set): an x86 TLB entry that is narrower than the PTE costs one spurious fault (Intel SDM 3A 4.10.4.3) or, on AMD, nothing
 * (APM vol 2 5.5.3 "Invalidation of Table Entry Upgrades": hardware re-reads the table entry). */
enum { PS5_CHG_WIDEN, PS5_CHG_NARROW, PS5_CHG_FRAME, PS5_CHG_DONLY, PS5_CHG_CLEAR, PS5_CHG_OTHER, PS5_CHG_KINDS };
/* pm_active (the CPUs that run the pmap; offset ps5.off.pmap.pm_active, read in pmap_invalidate_range) bucketed by popcount: <=1, 2-3, 4-7, 8-11, 12+ */
enum { PS5_FAN_1, PS5_FAN_2_3, PS5_FAN_4_7, PS5_FAN_8_11, PS5_FAN_12P, PS5_FAN_BUCKETS };

struct ps5_mm_stats {
    ps5_u32 enters, removes, refused;
    ps5_u32 pte_edits;          /* 4 KiB PTEs rewritten by mm_pte.c */
    ps5_u32 invalidates;        /* pmap_invalidate_4k / _page calls (mm_pte.c, ps5_kmap.c and every ps5_ownpt.c inval()) */
    /* ps5_ownpt.c inval() only: one call per kind; pages = translations really rewritten/cleared; span = pages of the ranges handed to invalidate_range (a 512 GiB release or a huge unmap spans billions); TSC cycles spent inside the call */
    ps5_u32 inval_kind[PS5_INVAL_KINDS];
    ps5_u64 inval_pages, inval_span, inval_max_span, inval_cycles, inval_max_cycles;
    /* the same calls by the number of CPUs in pm_active when the call started (fan-out: one IPI per CPU but this one) and by what the rewrite did to the translation */
    ps5_u64 inval_fan_calls[PS5_FAN_BUCKETS], inval_fan_cyc[PS5_FAN_BUCKETS], inval_fan_max[PS5_FAN_BUCKETS];
    ps5_u64 inval_chg_calls[PS5_CHG_KINDS], inval_chg_cyc[PS5_CHG_KINDS];
    /* ps5_own_set decisions that needed no broadcast, by kind (WIDEN, DONLY), and the local invlpg passes done instead (the pmap was current here) */
    ps5_u64 inval_skip[PS5_CHG_KINDS], inval_local;
};
void ps5_mm_stats(struct ps5_mm_stats *out);
void ps5_mm_stat_edit(unsigned pte_edits, unsigned invalidates);    /* mm_pte.c */
/* ps5_ownpt.c inval(): in-memory counters only, no printing.  fan = popcount(pm_active) read before the call. */
void ps5_mm_stat_inval(unsigned kind, unsigned chg, unsigned fan, ps5_u64 pages, ps5_u64 span, ps5_u64 cycles);
/* ps5_ownpt.c: a rewrite that needed no broadcast (chg WIDEN or DONLY); local = a same-CPU invlpg was done. */
void ps5_mm_stat_inval_skip(unsigned chg, int local);

#endif
