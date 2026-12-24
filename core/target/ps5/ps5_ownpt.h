/*
 * ps5_ownpt.h - page tables the core owns, installed under a user pmap of Sony's (docs/PS5_RAMMAP_PMAP_ANALYSIS.md, docs/PS5_OWNED_PAGE_TABLES.md).  Owner: Ps5Mem.  Position independent, no libc.
 *
 * Sony's pmap maps 16 KiB groups.  The core maps 4 KiB frames, so it never asks Sony's pmap_enter / pmap_remove for them: it hangs a subtree of its OWN tables under one entry of a Sony page table and edits
 * the 4 KiB PTEs of that subtree directly.
 *
 *   anchor level 3 (a WINDOW): the entry is the PDPE of one 1 GiB-aligned GiB of the process.  The PDP page (and its PML4E) are Sony's and must already exist; the PDPE must be EMPTY.  The core writes a PDPE that
 *       points at a page directory it owns.  Everything below (page directory, page tables) is the core's.  The caller keeps the VM entry of that GiB, untouched, for the window's whole life, so nothing else of the
 *       process can take the VA.  At least one OTHER entry of the PDP page must be live (an anchor kept by the caller): Sony frees a PDP page whose own entries have all gone.
 *   anchor level 4 (a SUBTREE): the entry is a PML4E of a pmap Sony has not populated at all (the placeholder-only endpoint vmspaces): the core owns the PDP page too.
 *
 * Tables come from the page-table reserve (ps5_ptpool.h: ps5_ptres_page_get), never from Sony's pool; Sony's allocator, wire counts, pv lists and pmap_remove never see them.  The price is a hard rule: the anchor
 * must be restored (entry back to empty, invalidated on every CPU) BEFORE Sony's pmap_remove can walk the range or the pmap can be released.  ps5_own_release is that restore.
 *
 * Locking: every operation takes the pmap's own mutex (the word at pmap+0x18, recursive, the lock Sony's pmap_enter / pmap_remove / pmap_protect take): the PDPE edit, the PTE edits and the
 * invalidations are all made under it, so Sony cannot walk the range concurrently.  Order: [caller's own lock] -> pmap mutex -> the reserve record's mutex (the allocator's order).  Operations on ONE
 * struct ps5_own are serialised by the caller (RAMMAP: its xlock; the projector: the vmproj mutex).
 *
 * Results are positive errno values: 22 EINVAL, 2 ENOENT (no PDP page / no anchor live beside the window), 17 EEXIST (anchor entry not empty / PTE already present / a 2 MiB leaf in the way), 12 ENOMEM (the reserve
 * has no page to give), 19 ENODEV (the anchor entry changed or vanished under us: the subtree is orphaned, nothing is written through it any more).
 */
#ifndef PS5_OWNPT_H
#define PS5_OWNPT_H

#include "ps5_abi.h"

#define PS5_OWN_WINDOW_BYTES (1ull << 30)
#define PS5_OWN_SLOT_BYTES   (512ull << 30)
#define PS5_OWN_PAGE_BYTES   4096ull

struct ps5_own {
    void *pmap;                  /* 0 = unused */
    ps5_u64 base;                /* first VA the anchor covers */
    ps5_u64 span;                /* bytes it covers: PS5_OWN_WINDOW_BYTES or PS5_OWN_SLOT_BYTES */
    unsigned level;              /* the anchor entry's level: 3 = PDPE, 4 = PML4E */
    ps5_u64 pml4e;               /* level 3: the PML4E that leads to the PDP page (its frame is the identity of that page) */
    ps5_u64 parent_pa;           /* level 3: the PDP page that holds the anchor entry */
    ps5_u64 value;               /* the anchor entry as written */
    ps5_u64 top_pa;              /* the table the anchor points at (page directory / PDP page): the first page the core owns */
    ps5_u32 pages;               /* table pages held, the top one included */
    ps5_u32 lost;                /* the anchor entry is no longer ours: never written through again */
    ps5_u64 ptes;                /* live 4 KiB PTEs */
};

/* Hang a fresh table under the empty anchor entry for [va, va + span) of `pmap` (level 3: va 1 GiB aligned; level 4: 512 GiB aligned).  `o` is filled on success.
 * 22 bad arguments, 2 the PML4E / PDP page does not exist or no other entry of the PDP page is live (level 3), 17 the anchor entry is not empty, 12 no table page, 95 no live Sony entry has been learned to copy the flag bits from. */
int ps5_own_install(struct ps5_own *o, void *pmap, ps5_u64 va, unsigned level);
/* Map n frames: the 4 KiB page va + 4096*i -> pa[i] (4 KiB aligned physical addresses), protection `prot` (PS5_ACC_R is required; W and X optional), write-back, user, unmanaged.  All or nothing: 17 when any
 * PTE of the range is already present, 12 when a table page cannot be had, 22 for a range outside the anchor, 19 when the anchor is lost. */
int ps5_own_map(struct ps5_own *o, ps5_u64 va, const ps5_u64 *pa, unsigned n, unsigned prot);
/* ps5_own_map of one 2 MiB leaf PDE (va, pa 2 MiB aligned): no page table, so a large RAM export costs the reserve nothing below its window's PD.  17 when anything of the 2 MiB is mapped already. */
int ps5_own_map_2m(struct ps5_own *o, ps5_u64 va, ps5_u64 pa, unsigned prot);
/* Clear every present PTE of [va, va + bytes); a table left empty is unlinked, invalidated on every CPU and given back.  Returns the number of PTEs cleared. */
ps5_u64 ps5_own_unmap(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes);
/* Set the protection of every present PTE in [va, va + bytes) to `prot` (R required): never creates a mapping.  Returns the number of PTEs changed, or a negative errno. */
int ps5_own_protect(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, unsigned prot);
/* Table pages a map of [va, va + bytes) would still have to take from the reserve (the caller's guard). */
ps5_u32 ps5_own_pt_need(const struct ps5_own *o, ps5_u64 va, ps5_u64 bytes);
/* The PTE of the 4 KiB page at va (0, or 2 ENOENT when there is none). */
int ps5_own_read(struct ps5_own *o, ps5_u64 va, ps5_u64 *pte);
/* Put the anchor entry back to empty (when it is still ours), invalidate the whole range on every CPU, then give every table page back that is still ours (a page Sony freed itself is never touched).  Always frees what it can; returns 19 when the anchor had been lost or a table that is not ours hung under it, else 0. */
int ps5_own_release(struct ps5_own *o);

/* ---- the projector's operations ---- */
/* Set n consecutive 4 KiB pages: page i -> pa[i] with access acc[i] (R|W|X bits, plus PS5_ACC_A: the entry starts with its accessed bit set; 0 = no mapping: an existing entry of that page is cleared).  An existing entry
 * with the same frame and access is left alone (the accessed and dirty bits the CPU set included); any other is REPLACED (frame, protection; the same frame keeps its accessed bit) and the change invalidated
 * on every CPU; a first install needs none.  A page whose 2 MiB window holds a leaf drops that leaf whole first.  12 when the reserve cannot give a table page, 19 when the anchor is lost. */
int ps5_own_set(struct ps5_own *o, ps5_u64 va, const ps5_u64 *pa, const unsigned char *acc, unsigned n);
/* One 2 MiB leaf PDE (va, pa 2 MiB aligned; prot with READ, PS5_ACC_A as for ps5_own_set): the same leaf with the same access is left alone; any other leaf or page table of the window goes first. */
int ps5_own_set_2m(struct ps5_own *o, ps5_u64 va, ps5_u64 pa, unsigned prot);
/* For every present entry of [va, va + bytes): access &= allowed (never an upgrade); no READ left clears it; a leaf in the range is dropped whole.  Returns the entries changed or a negative errno. */
int ps5_own_restrict(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, unsigned allowed);

/* An OWNED ADDRESS SPACE: the user half of a pmap Sony never populates (an endpoint's placeholder-only vmspace).  Each 512 GiB slot with something in it has a PML4E that points at a PDP page of ours (anchor level 4);
 * the tables carry their own bookkeeping, so there is no per-process state: everything is found from the PML4.  A slot whose PML4E is Sony's is never touched (17). */
int ps5_own_as_set(void *pmap, ps5_u64 va, const ps5_u64 *pa, const unsigned char *acc, unsigned n);     /* the pages must lie in one 512 GiB slot */
int ps5_own_as_set_2m(void *pmap, ps5_u64 va, ps5_u64 pa, unsigned prot);
ps5_u64 ps5_own_as_unmap(void *pmap, ps5_u64 va, ps5_u64 bytes);                                          /* PTEs cleared (a leaf counts 512) */
ps5_u64 ps5_own_as_restrict(void *pmap, ps5_u64 va, ps5_u64 bytes, unsigned allowed);                      /* entries changed */

/* ONE INVALIDATE PER PROJECTOR BATCH.  The projector's UNMAP / PROTECT ops of one mm_project call (up to 128) used to each shoot down every CPU of the pmap, one serial round under Sony's global IPI mutex per op, and one more
 * per op that freed a page table.  Through a batch the ops edit the tables at once but only RECORD what has to be invalidated; ps5_ibatch_flush() then issues it (see ps5_own_unmap_b) and returns the unlinked table pages.
 * Safety rules, all kept:
 *   - the pmap lock is taken by the first op and held until ps5_ibatch_flush(): every invalidate is still made under it, and nothing of Sony's can walk the range meanwhile;
 *   - a table page unlinked by an op is NOT given back before the invalidate (it stays in the batch, allocated and zero-filled of translations);
 *   - a stale translation of a cleared / narrowed PTE can live until the flush only; the caller (mm_project) flushes before it returns and Linux reuses a frame only after the project call returned;
 *   - anything that INSTALLS (MAP, MAP2M, set) must call ps5_ibatch_flush first: a fresh install is made without an invalidate, which is only sound when no older translation of the VA is still cached.
 * Recorded ranges are merged; at the flush ONE invalidate covers their hull when that is cheaper than one round per range (a round costs about PS5_IBATCH_ROUND_PAGES page-invalidations; a hull of PS5_IBATCH_FULL_PAGES or
 * more is a full flush of the pmap on Sony's side), else one per range (at most PS5_IBATCH_RANGES). */
#define PS5_IBATCH_RANGES       4
#define PS5_IBATCH_FREE         64
#define PS5_IBATCH_ROUND_PAGES  256ull
#define PS5_IBATCH_FULL_PAGES   4096ull
#define PS5_IBATCH_FULL_COST    1024ull
struct ps5_ibatch {
    void *pmap;                         /* the pmap of the recorded work; its lock is held while `held` */
    int held;
    unsigned nrange, chgset, kind, nfree;
    ps5_u64 touched;                    /* translations rewritten or cleared (statistics) */
    ps5_u64 lo[PS5_IBATCH_RANGES], hi[PS5_IBATCH_RANGES];
    ps5_u64 fpa[PS5_IBATCH_FREE];       /* unlinked table pages waiting for the invalidate */
};
void ps5_ibatch_init(struct ps5_ibatch *b);                                                                 /* no pending work, lock not held */
unsigned ps5_ibatch_flush(struct ps5_ibatch *b);                                                            /* invalidate what was recorded, free the queued tables, drop the pmap lock; no-op when idle.  Returns the table pages given back (an op's ps5_own::pages counts them) */
ps5_u64 ps5_own_unmap_b(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, struct ps5_ibatch *b);                /* ps5_own_unmap, invalidate deferred to ps5_ibatch_flush */
int ps5_own_restrict_b(struct ps5_own *o, ps5_u64 va, ps5_u64 bytes, unsigned allowed, struct ps5_ibatch *b); /* ps5_own_restrict, likewise */
ps5_u64 ps5_own_as_unmap_b(void *pmap, ps5_u64 va, ps5_u64 bytes, struct ps5_ibatch *b);
ps5_u64 ps5_own_as_restrict_b(void *pmap, ps5_u64 va, ps5_u64 bytes, unsigned allowed, struct ps5_ibatch *b);
/* Restore every owned PML4E of the user half to empty, invalidate, free every table: strictly before Sony's pmap_remove can walk the range or the pmap is released.  Returns the slots released. */
unsigned ps5_own_as_release(void *pmap);
/* Drop one populated 1 GiB window (a PDPE and everything under it) of some slot, not the one holding `avoid` (a GiB-aligned or any address; ~0 = none), starting after *cursor: the guest refaults what it needs
 * (page-table pressure).  1 = a window went. */
unsigned ps5_own_as_evict(void *pmap, ps5_u64 avoid, ps5_u64 *cursor);
/* The first mapped 4 KiB page at or after `start` below `end` (audit): 0 and its VA, frame and access, or 2 (none). */
int ps5_own_as_next(void *pmap, ps5_u64 start, ps5_u64 end, ps5_u64 *va, ps5_u64 *pa, unsigned *prot);
/* Accessed bit (memory-design 3.6.1): read and clear the accessed bit of every leaf entry (4 KiB or 2 MiB) of [va, va + bytes) in the owned slots of pmap.  1 = one was set.
 * LOCK-FREE (the caller holds a Linux PTE spinlock): only reserve pages are followed and the only store is an atomic AND of the accessed bit, so a concurrent edit or table
 * free costs at most one wrong age.  Nothing is invalidated (x86 Linux skips that flush too). */
int ps5_own_as_young(void *pmap, ps5_u64 va, ps5_u64 bytes);
/* Native 4 KiB pages mapped in the owned address space (a leaf counts 512). */
ps5_u64 ps5_own_as_resident(void *pmap);
/* The PML4E of the 512 GiB slot of va goes back to empty (invalidated, its PDP page freed) when nothing is mapped below it any more: a pmap that Sony will tear down must not keep an empty subtree of ours.  1 = released. */
unsigned ps5_own_as_trim(void *pmap, ps5_u64 va);
/* The state of the 512 GiB slot of va in the user half: PS5_OWN_SLOT_EMPTY (Sony's empty PML4E), _OURS (a PDP page of the reserve), _FOREIGN (anything else: Sony populated it, nothing of ours may be written there); a negative errno for a bad pmap. */
#define PS5_OWN_SLOT_EMPTY   0
#define PS5_OWN_SLOT_OURS    1
#define PS5_OWN_SLOT_FOREIGN 2
int ps5_own_as_slot(void *pmap, ps5_u64 va);

/* The flag bits of the PML4E / PDPE / PDE we hang tables in are COPIED from live Sony entries (a user, non-leaf, executable-table entry that is not ours), never hard-coded.  Learn them from a pmap that has user mappings
 * (the controller's, a window's siblings, the target itself): the donor / RAMMAP ctl callers and the exit bind do.  Until a level has been seen an install of that level answers 95 (EOPNOTSUPP). */
void ps5_own_learn(void *pmap);
void ps5_own_template_clear(void);

#endif
