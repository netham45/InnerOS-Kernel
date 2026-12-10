/*
 * ps5_ram.h - guest RAM from DONATED physical memory (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md).  Owner: Ps5Mem.  Position independent, no libc.
 *
 * The foreground app allocates direct memory through the normal API, maps it into ITS OWN address space and donates the virtual extents; the core
 * walks the donor's pmap, accepts only memory it can prove is plain, unmanaged, write-back, writable, 16 KiB-aligned physical memory that the kernel's own
 * page allocator does not own, records the physical runs, and from then on BOOT takes the guest's RAM from them (host_mem.c through the
 * lkl_target_ram_* hooks below) instead of from the page allocator.  The runs are mapped into the core's KVA arena with the physical-range mapper
 * (0x8f2d80, 2 MiB leaves where aligned: a 12 GiB arena must not cost 6144 page-table pages from Sony's fixed pool) and into endpoint pmaps with a
 * scratch vm_page descriptor (mm_proj_target.inc); no vm_page exists for donated memory.
 *
 * Lifetime (user ruling 2026-11-20): the guest lives and dies with the donor app.  HALT releases the arena mappings (lkl_target_ram_give_back) and
 * the table is emptied by LKL_RAM_RETURN or by the core's process-exit handler (ps5_exit.c), always BEFORE the kernel frees the app's direct memory.
 */
#ifndef PS5_RAM_H
#define PS5_RAM_H

#include "ps5_abi.h"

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

/* The scratch descriptor for pmap_enter: a copy of a real, unmanaged domain-0 descriptor with +0x30 = pa, on the CALLER's stack (`out` = 0x78 bytes).  0, or 12 if no template could be made. */
#define PS5_DESC_BYTES 256u /* storage capacity, not a firmware descriptor size */
ps5_u32 ps5_ram_desc_bytes(void);
int ps5_ram_scratch_desc(void *out, ps5_u64 pa);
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
/* HALT stops new GETs before device teardown; persists across EBUSY retries. */
void ps5_ram_balloon_quiesce_begin(void);
ps5_u64 ps5_ram_balloon_reclaim_off(void); /* UINT64_MAX when none */
unsigned ps5_ram_balloon_lent_count(void);
int ps5_ram_balloon_bound(void *td);
/* pmap_enter of the 16 KiB group at physical `pa` into a user pmap through the scratch descriptor (same prot semantics as ps5_mm_enter). */
int ps5_ram_enter_pa(void *pmap, ps5_u64 va, ps5_u64 pa, ps5_u32 prot, ps5_u32 flags);

/* ---- exports: guest RAM frames mapped into the CALLER's own address space (LKL_CTL_RAMMAP) -------------------------------------------------------- */
#define PS5_RAM_MAX_EXPORTS 32768u   /* one slot per RAMMAP call (a 40-byte record in a static table + a 4-byte hash bucket per 2 slots: 1.4 MiB of blob bss); 2x GPU_RES_MAX, so every live resource can hold two calls.  Every slot operation is O(1) */
/* Hard cap on the bytes of guest RAM mapped into the controller's address space at once (all exports together): a map beyond it is E_NOMEM.  Each 2 MiB of a densely packed window costs one page-table
 * page (the guest's backing is packed back to back by the exporter), so this bounds the page-table cost to 512 pages; the pool's own floor (ps5_ptpool_check) still applies on top. */
#define PS5_RAM_EXPORT_MAX_BYTES (1ull << 30)
extern ps5_u64 ps5_ram_export_cap;      /* = PS5_RAM_EXPORT_MAX_BYTES; a variable only so the host test can lower it */
struct ps5_ram_seg {
    ps5_u64 frame_off;      /* byte offset into guest RAM (the projector's physical_offset space) */
    ps5_u64 len;
};
/* Map the segments back to back at `va` in `pmap` (read-only, or R|W with prot 3).  `vm` is the owning vmspace, reference-counted by the caller for the mapping's life (given back
 * by ps5_ram_export_unmap / ps5_ram_revoke_exports through the kernel import vmspace_free).  All or nothing.  0 or a positive errno (22 args / frames not owner-shaped, 17 va already
 * mapped, 12 table full, 16 busy, 6 ENXIO no RAM). */
int ps5_ram_export_map(void *pmap, void *vm, ps5_u64 va, const struct ps5_ram_seg *seg, unsigned n, unsigned prot, int donated);   /* donated: seg offsets are into the DONATED runs (no-guest fixture) */
/* Remove the mapping made at va in that pmap (whole).  0, or 22 (none there). */
int ps5_ram_export_unmap(void *pmap, ps5_u64 va);
/* Remove every live export (idempotent): HALT (host_mem release) and the process-exit handler. */
void ps5_ram_revoke_exports(void);
void ps5_ram_quiesce_skip(int on);       /* the controller is exiting (the process-exit handler): HALT's RAMMAP barrier must not wait for it */
void ps5_ram_quiesce_reset(void);        /* host tests / re-init: forget the armed process */
void ps5_ram_export_totals(ps5_u64 *bytes, unsigned *n);
int ps5_ram_exports_live(void);          /* number of live RAMMAP windows (the device's lkl_host_ram_exports_live) */

/* ---- F5: what must be true after a donor's death (or any HALT) --------------------------------------------------------------------------------------- */
/* After the exit handler's HALT: revoke exports, forget the donation table (when HALT succeeded) and free self-donated pages, then audit. */
void ps5_ram_exit_cleanup(int halt_errno);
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
