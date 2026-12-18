/*
 * ps5_ram.h - guest RAM from DONATED physical memory (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md).  Owner: Ps5Mem.  Position independent, no libc.
 *
 * The foreground app allocates direct memory through the normal API, maps it into ITS OWN address space and donates the virtual extents; the core
 * walks the donor's pmap, accepts only memory it can prove is plain, unmanaged, write-back, writable, 16 KiB-aligned physical memory that the kernel's own
 * page allocator does not own, records the physical runs, and from then on BOOT takes the guest's RAM from them (host_mem.c through the
 * lkl_target_ram_* hooks below) instead of from the page allocator.  The runs are mapped into the core's KVA arena with the physical-range mapper
 * (0x8f2d80, 2 MiB leaves where aligned: a 12 GiB arena must not cost 6144 page-table pages from Sony's fixed pool) and into endpoint pmaps, frame by frame, through page tables the core owns
 * (ps5_ownpt.h, mm_proj_target.inc); no vm_page exists for donated memory and none is needed.
 *
 * Lifetime (user ruling 2026-11-20): the guest lives and dies with the donor app.  HALT releases the arena mappings (lkl_target_ram_give_back) and
 * the table is emptied by LKL_RAM_RETURN or by the core's process-exit handler (ps5_exit.c), always BEFORE the kernel frees the app's direct memory.
 */
#ifndef PS5_RAM_H
#define PS5_RAM_H

#include "ps5_abi.h"
#include "lkl_core_abi.h"

#define PS5_RAM_MAX_RUNS    256u    /* a self-donation of 64 MiB in 1 MiB chunks used 64; 12 GiB in 2-256 MiB direct-memory runs needs far fewer */
#define PS5_RAM_MAX_EXTENTS 16u

/* donation flags (internal): the ctl op strips everything but 0 */
#define PS5_RAM_F_OWN_PAGES 0x1u   /* test only: accept physical pages inside the kernel's own page-allocator ranges (the console self-test donates pages it allocated itself) */
#define PS5_RAM_F_DMAP      0x4u   /* LKL_RAM_F_DMAP */
#define PS5_RAM_F_KLEAVES   0x8u   /* LKL_RAM_F_KLEAVES */   /* test only: accept physical pages inside the kernel's own page-allocator ranges (the console self-test donates pages it allocated itself) */

/* results (positive errno values as the rest of the target code: 22 EINVAL, 12 ENOMEM, 16 EBUSY, 14 EFAULT, 1 EPERM, 27 EFBIG, 17 EEXIST, 95 EOPNOTSUPP) */
struct ps5_ram_extent {
    ps5_u64 va;
    ps5_u64 len;
    ps5_u64 sdk_offset;
    ps5_u64 sdk_valid;
};

struct ps5_ram_run {
    ps5_u64 pa;
    ps5_u64 bytes;
};

struct ps5_ram_stats {
    ps5_u32 donations, refused, returns;
    ps5_u32 maps, unmaps;
    ps5_u32 nruns;
    ps5_u64 total, taken;
    ps5_u32 last_refusal;       /* PS5_RAM_WHY_* of the most recent refusal */
    ps5_u64 last_refusal_va;
};

#define PS5_RAM_WHY_NONE        0
#define PS5_RAM_WHY_ARGS        1   /* alignment, length, count, user range */
#define PS5_RAM_WHY_NOT_MAPPED  2   /* no page-table path / PTE not present */
#define PS5_RAM_WHY_NOT_PLAIN   3   /* not writable, managed (0x400), not 16 KiB-contiguous or not 16 KiB-aligned physical memory */
#define PS5_RAM_WHY_CACHE       4   /* PWT/PCD/PAT set: not a write-back mapping */
#define PS5_RAM_WHY_KERNEL_RAM  5   /* overlaps a range the kernel's page allocator owns */
#define PS5_RAM_WHY_OVERLAP     6   /* overlaps an earlier donation */
#define PS5_RAM_WHY_FULL        7   /* more than PS5_RAM_MAX_RUNS runs */
#define PS5_RAM_WHY_BUSY        8   /* RAM is in use by a booted guest */
#define PS5_RAM_WHY_NOT_CONTROLLER 9 /* a pool export by a process that is not the bound controller */
#define PS5_RAM_WHY_POOLS_FULL  10  /* more than LKL_DMEMPOOL_MAX_POOLS pools / LKL_DMEMPOOL_MAX_BYTES bytes */

/* Bind the kernel image base (domain structs for the ownership check).  Tests bind a scripted image. */
void ps5_ram_bind(ps5_u64 text_base);

/* Donate the user extents of the process whose pmap is `pmap` (the caller's own).  All-or-nothing.  0 or a positive errno; *total_out (optional) = donated bytes after the call. */
int ps5_ram_donate(void *pmap, const struct ps5_ram_extent *ext, unsigned count, unsigned flags, ps5_u64 *total_out);
/* The private page-table reserve (ps5_ptpool.h) of a guest that is stopped: 0 when none is registered (any more), 16 while pages are still in use (the reserve stays registered: retry). */
int ps5_ram_ptres_release(void);
/* Forget every donated run.  16 (EBUSY) while a guest holds the RAM. */
int ps5_ram_return(void);
void ps5_ram_stats_get(struct ps5_ram_stats *out);
const struct ps5_ram_run *ps5_ram_runs(unsigned *n);

/* Pure: is [pa, pa+bytes) inside a range the page allocator owns (any valid domain)?  1 = yes. */
int ps5_ram_kernel_owns(ps5_u64 pa, ps5_u64 bytes);

/* Resolve recorded metadata for a reserved 16 KiB guest group. Not a lend or GPU grant. */
int ps5_ram_sdk_lookup(ps5_u64 guest_off, ps5_u64 *sdk_offset, ps5_u64 *pa);
/* Balloon ownership: frame_index is relative to lkl_ram_frame, in 4 KiB units.
 * Four adjacent frames form one indivisible SDK-mappable 16 KiB group.
 * The owner bitmap is allocated at guest RAM claim, before Linux starts: page()
 * cannot fail an inflate for lack of memory after a successful check().
 * Deflation while lent returns EBUSY; the virtqueue must wait until PUT. */
int ps5_ram_balloon_available(void); /* SDK-backed guest RAM claimed and tracker allocated */
int ps5_ram_balloon_check(ps5_u64 frame_index, int inflate);
int ps5_ram_balloon_page(ps5_u64 frame_index, int inflate);
int ps5_ram_balloon_get(ps5_u64 requested_off, ps5_u64 *guest_off, ps5_u64 *epoch,
                        ps5_u64 *sdk_offset, ps5_u64 *pa);
int ps5_ram_balloon_put(ps5_u64 guest_off, ps5_u64 epoch);
/* Runs: `groups` consecutive 16 KiB groups (one donated run: contiguous in physical memory and in the SDK's offsets) lent / returned as one unit under one epoch. */
int ps5_ram_balloon_get_run(ps5_u64 groups, ps5_u64 *guest_off, ps5_u64 *epoch, ps5_u64 *sdk_offset, ps5_u64 *pa);
int ps5_ram_balloon_put_run(ps5_u64 guest_off, ps5_u64 groups, ps5_u64 epoch);
void ps5_ram_balloon_runs(ps5_u64 *longest, ps5_u64 *ready);
/* HALT stops new GETs before device teardown; persists across EBUSY retries. */
void ps5_ram_balloon_quiesce_begin(void);
ps5_u64 ps5_ram_balloon_reclaim_off(void); /* UINT64_MAX when none */
unsigned ps5_ram_balloon_lent_count(void);
/* Smallest balloon size (4 KiB pages) a shrink may ask the guest for without it reaching a lent page (core/dev/balloon_track.h). */
ps5_u64 ps5_ram_balloon_floor(unsigned batch);
int ps5_ram_balloon_bound(void *td);

/* ---- exports: guest RAM frames mapped into the CALLER's own address space at 4 KiB granularity, through page tables the core owns (LKL_CTL_RAMMAP; ps5_ownpt.h, docs/PS5_OWNED_PAGE_TABLES.md) ---------------- */
#define PS5_RAM_MAX_EXPORTS 32768u   /* one slot per RAMMAP call (a 40-byte record in a static table + a 4-byte hash bucket per 2 slots: 1.4 MiB of blob bss); 2x GPU_RES_MAX, so every live resource can hold two calls.  Every slot operation is O(1) */
/* Hard cap on the REAL bytes of guest RAM mapped into the controller's address space at once (the sum of the 4 KiB pages of every live call): a map beyond it is E_NOMEM.  The page-table cost is the reserve's, one table
 * page per touched 2 MiB of a window plus the window's page directory; the reserve's own slack (ps5_ptres_claim) still applies on top. */
#define PS5_RAM_EXPORT_MAX_BYTES LKL_RAMMAP_MAX_BYTES
extern ps5_u64 ps5_ram_export_cap;      /* = PS5_RAM_EXPORT_MAX_BYTES; a variable only so the host test can lower it */
struct ps5_ram_seg {
    ps5_u64 frame_off;      /* byte offset into guest RAM (the projector's physical_offset space), 4 KiB aligned */
    ps5_u64 len;            /* a nonzero multiple of 4 KiB */
};
/* Open a window: the 1 GiB at `va` (1 GiB aligned) of `pmap`, whose PDPE becomes ours (ps5_own_install).  `vm` is the owning vmspace, reference-counted by the caller for the window's life (given back by ps5_ram_window_close /
 * ps5_ram_revoke_exports through the kernel import vmspace_free, AFTER the PDPE is restored).  0 or a positive errno (22 args, 6 ENXIO no guest RAM, 17 already open or the PDPE is not empty, 2 no PDP page / no anchor
 * beside the window, 12 no table page / no free window slot, 16 busy). */
int ps5_ram_window_open(void *pmap, void *vm, ps5_u64 va);
/* Restore the PDPE, invalidate it on every CPU, free the window's tables and every mapping slot inside it.  0, or 2 (no such window). */
int ps5_ram_window_close(void *pmap, ps5_u64 va);
/* Map the segments back to back at `va` (4 KiB aligned) inside one open window of `pmap` (read-only, or R|W with prot 3).  All or nothing.  0 or a positive errno (22 args, 2 no open window holds the range, 17 a page of it
 * is mapped, 12 slot table / byte budget / page tables full, 16 busy, 6 ENXIO no RAM). */
int ps5_ram_export_map(void *pmap, ps5_u64 va, const struct ps5_ram_seg *seg, unsigned n, unsigned prot);
/* Remove the mapping made at va in that pmap (whole).  0, or 22 (none there). */
int ps5_ram_export_unmap(void *pmap, ps5_u64 va);
/* Close every window (idempotent): HALT (host_mem release), RETURN, the page-table reserve's removal and the process-exit handler: strictly before the reserve, the guest's RAM or the process's address space goes. */
void ps5_ram_revoke_exports(void);
void ps5_ram_quiesce_skip(int on);       /* the controller is exiting (the process-exit handler): HALT's RAMMAP barrier must not wait for it */
void ps5_ram_quiesce_reset(void);        /* host tests / re-init: forget the armed process */
void ps5_ram_export_totals(ps5_u64 *bytes, unsigned *n);
void ps5_ram_window_totals(unsigned *windows, unsigned *pt_pages);
void ps5_ram_export_ops(ps5_u64 *maps, ps5_u64 *forgets);   /* cumulative RAMMAP exports mapped / forgotten (lock-free, for the vitals line) */
/* RAMMAP / dmem / balloon gauges (metrics R1).  balloon_held_unlent = pages the guest's balloon holds that no GPU loan covers (partly inflated groups are never lent). */
struct ps5_ram_gauges {
    ps5_u64 map_bytes, map_hw_bytes, refused_nomem, refused_busy, win_opens, win_closes, dmem_bytes;
    ps5_u32 map_slots, map_hw_slots, windows, dmem_pools, dmem_slots;
    ps5_u32 balloon_inflated, balloon_lent_pages, balloon_held_unlent;
};
void ps5_ram_gauges_get(struct ps5_ram_gauges *g);
int ps5_ram_exports_live(void);          /* number of live RAMMAP mappings (the device's lkl_host_ram_exports_live) */

/* ---- F5: what must be true after a donor's death (or any HALT) --------------------------------------------------------------------------------------- */
/* After the exit handler's HALT: revoke exports, forget the donation table (when HALT succeeded) and free self-donated pages, then audit. */
void ps5_ram_exit_cleanup(int halt_errno);
/* End the parking of the RAMMAP windows' vm entries and vmspace references that a HALT leaves in place (so the caller's VA is never free between two boots): process exit and FINI. */
void ps5_ram_drop_parked(void);
/* ps5_exit.c registers who counts as BOUND (the process whose process_exit handler is registered); NULL = nobody: LKL_RAM_F_DMAP donations are refused (errno 13). */
void ps5_ram_set_bound_check(int (*is_bound)(void *proc));
/* Read-only audit, one ring line: no RAM taken, no live export, every kernel arena region the donation ever mapped is gone from the kernel pmap, no projector attached.  Returns the problem count. */
int ps5_ram_audit(void);
/* Tests: replace the "is va mapped in this pmap" probe; the hook that frees a self-donor's pages. */
void ps5_ram_set_probe(int (*present)(void *pmap, ps5_u64 va));
void ps5_ram_set_donor_free(void (*fn)(void));

/* ---- direct-memory POOLS (LKL_CTL_DMEMPOOL, docs/PS5_DMEM_BLOB_POOL.md): physical runs of the controller's own direct memory that guest host-visible blobs may be backed by ------------------------- */
/* Export [va, va+len) of the caller's pmap as a pool (the donation's walk: plain, write-back, 16 KiB-aligned, not kernel RAM; no overlap with the donation or another pool).  `proc` = the caller's process: it must be the
 * BOUND controller.  0 or a positive errno; *handle (nonzero) and *nruns are set on success. */
int ps5_dmem_export(void *pmap, void *proc, ps5_u64 va, ps5_u64 len, ps5_u64 *handle, unsigned *nruns);
/* Forget a pool: 22 stale handle format, 2 ENOENT stale/unknown, 1 EPERM another process, 16 EBUSY while a window slot maps it. */
int ps5_dmem_release(void *proc, ps5_u64 handle);
int ps5_dmem_range_check(void *proc, ps5_u64 handle, ps5_u64 off, ps5_u64 len);
void ps5_dmem_totals(ps5_u64 *bytes, unsigned *pools, unsigned *slots);
/* Window side (core/bridge/window.c through lkl_target_dmem_pool_*): a slot over [off, off + len) of the pool (live, owner still the bound controller, 16 KiB-aligned `off`, inside the pool) takes / gives back a reference; resolve a
 * pool offset (4 KiB granular, inside the pool) to its physical address. */
int lkl_target_dmem_pool_ref(ps5_u64 handle, ps5_u64 off, ps5_u64 len);
void lkl_target_dmem_pool_unref(ps5_u64 handle);
int lkl_target_dmem_pool_pa(ps5_u64 handle, ps5_u64 off, ps5_u64 *pa);
/* HALT / exit: drop every pool (slots still referencing one are counted in the ring line: their resolution fails from now on).  Idempotent. */
void ps5_dmem_drop_all(void);

#endif
