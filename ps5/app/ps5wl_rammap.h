/*
 * ps5wl_rammap.h - the user-space half of the zero-staging virgl backing (docs/PS5_ZERO_STAGING_BACKING.md): prove LKL_CTL_RAMMAP works in the calling process (gpud, the process that
 * runs the vtest server) and map ONE resource's guest-RAM runs at attach, unmap them at detach, inside a hard per-process budget.
 *
 * Why bounded.  RAMMAP maps guest RAM with 4 KiB PTEs into the CALLER's pmap: every touched 2 MiB window of that pmap costs one page-table page from Sony's pool (~3000 free, an empty
 * list is a kernel panic).  The core refuses with ENOMEM below its floor and above its own byte cap (1 GiB), but the app has no view of the pool, so it keeps a budget of its own.
 * PACKED VA: the guest's backing is scattered over all of guest RAM, but its VIRTUAL image need not be: every RAMMAP call of every resource is placed back to back inside ONE dense
 * ARENA (first fit, 16 KiB granules), so the page-table cost is the arena's touched footprint (live bytes / 2 MiB, ~192 pages for 384 MiB) and 2000 tiny resources cost a few MiB, not
 * 2000 windows.  The budget counts touched 2 MiB arena windows (PS5WL_RAMMAP_MAX_PT_PAGES), mapped bytes (PS5WL_RAMMAP_MAX_BYTES) and live mappings.  A resource that does not fit is
 * refused with -ENOMEM / -E2BIG before any call and the caller (the vtest server) answers ATTACH_RUNS with an error: the core then fails THAT resource (VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY);
 * there is NO staging copy on the PS5 route.
 *
 * Contract of the ctl call: `ctl(op, args)` returns 0 or -errno (ps5wl_core_ctl, syscall 210); it must be called by the process whose pmap gets the mapping.  Nothing here creates a
 * thread or a process, or writes a guest byte with a value of its own (the self-test writes only through atomic read-modify-writes of 0).
 */
#ifndef PS5WL_RAMMAP_H
#define PS5WL_RAMMAP_H

#include "lkl_core_abi.h"

#define PS5WL_RAMMAP_MAX_BYTES      (1ull << 30)        /* per process: mapped bytes at any time (= the core's PS5_RAM_EXPORT_MAX_BYTES) */
#define PS5WL_RAMMAP_MAX_LIVE_MAPS  32000u              /* RAMMAP calls (mappings) alive at once; the core has 32768 slots (4096 before hwgl13y: g44 Superposition hit 4000 live resources, 309 MB, at resource id 7157) */
#define PS5WL_RAMMAP_CALL_SEGS      LKL_RAMMAP_MAX_SEGS /* 16 KiB-group segments per RAMMAP call */
#define PS5WL_RAMMAP_MAX_SEGS       8192u               /* segments of one resource: more means a scattered backing -> -E2BIG */
#define PS5WL_RAMMAP_MAX_RUNS       32768u              /* = GPU_BACKING_MAX of the core */
#define PS5WL_RAMMAP_ARENA_BYTES    (2ull << 30)        /* the VA arena all windows are packed into (virtual only; nothing is reserved until a call maps) */
#define PS5WL_RAMMAP_GRANULES       (PS5WL_RAMMAP_ARENA_BYTES / 0x4000ull)
#define PS5WL_RAMMAP_WINDOWS        (PS5WL_RAMMAP_ARENA_BYTES / 0x200000ull)
#define PS5WL_RAMMAP_MAX_PT_PAGES   512u                /* touched 2 MiB arena windows at once = page-table pages of the caller's pmap */

struct ps5wl_rammap_ops {
    int (*ctl)(unsigned op, void *args);                              /* ps5wl_core_ctl */
    unsigned long long (*pick_va)(unsigned long long bytes);          /* a 16 KiB-aligned, currently UNMAPPED range of `bytes`, or 0; NULL = ps5wl_rammap_pick_va_mmap */
    void (*log)(const char *fmt, ...);                                /* "ps5wl rammap: ..." lines (may be NULL) */
};

/* A 16 KiB-aligned unmapped range found with mmap(PROT_NONE) and handed straight back (nothing stays reserved).  0 on failure. */
unsigned long long ps5wl_rammap_pick_va_mmap(unsigned long long bytes);

/* ---- the start-up self-test ---------------------------------------------------------------------------------------------------------------------------- */
struct ps5wl_rammap_selftest {
    int ok;                         /* 1 = passed, nothing stays mapped */
    int step;                       /* the step that failed (0 = none): 1 args/pick, 2 map-16K-ro, 3 read, 4 unmap, 5 map-16K-rw, 6 rmw, 7 alias, 8 unmap-alias */
    int leaked_maps;                /* mappings of this test whose UNMAP failed twice (they may still exist: 16 KiB each, uncharged); the caller must not advertise (ok = 0 then) */
    int err;                        /* -errno of the failing ctl call, or -EIO for a failed check */
    unsigned long long us_total;
};

/*
 * ONE 16 KiB segment only (never more): read-only map at frame offset 0, read every word, unmap; read-write map, atomic fetch-or(0) on the first and last word, a second view of the same
 * frame elsewhere, both views must read the same word (a changing guest word is retried up to 8 times), unmap both.  Each step logs `ps5wl rammap: step N ... rc=... us`.  On the first
 * failure everything this call mapped is unmapped, ok = 0, and the return value is -errno / -EIO: the caller then does NOT answer GET_PARAM(0x10A1) with valid=1.  ram_bytes must be a
 * nonzero multiple of 16 KiB.
 */
int ps5wl_rammap_selftest(const struct ps5wl_rammap_ops *ops, unsigned long long ram_bytes, struct ps5wl_rammap_selftest *t);

/* ---- per-resource windows ---------------------------------------------------------------------------------------------------------------------------- */
struct ps5wl_run {
    unsigned long long off;         /* frame offset: guest address - lkl_host_ram_base() */
    unsigned long long len;
};

#define PS5WL_RAMMAP_MAX_STUCK 16u                      /* mappings whose UNMAP failed that are still tracked (and retried) */
struct ps5wl_rammap_stuck {         /* a mapping that could not be unmapped: it may still alias guest pages, so its VA and its budget charge are KEPT until an unmap succeeds */
    unsigned long long va, bytes;
};

struct ps5wl_rammap_budget {        /* the process-wide totals; zero-initialise once */
    unsigned long long bytes;       /* mapped now (includes every stuck / lost mapping: nothing is given back for a mapping that may still exist) */
    unsigned maps;                  /* live RAMMAP mappings now (same rule) */
    unsigned nstuck;
    struct ps5wl_rammap_stuck stuck[PS5WL_RAMMAP_MAX_STUCK];
    unsigned long long lost_bytes;  /* failed unmaps that did not fit the stuck table: untracked forever, charged forever */
    unsigned lost_maps;
    int poisoned;                   /* a mapping was lost: attach fails closed (-EIO) from now on (the guest's resources are refused) */
    unsigned long long arena;       /* base of the VA arena (0 = not picked yet) */
    unsigned pt_pages;              /* touched 2 MiB arena windows now */
    unsigned long arena_low;        /* lower bound of the first free arena granule (every granule below is busy or blocked): first-fit scans start here */
    unsigned char busy[PS5WL_RAMMAP_GRANULES / 8u];      /* 16 KiB granules of the arena holding a (possibly stuck) mapping */
    unsigned char blocked[PS5WL_RAMMAP_GRANULES / 8u];   /* granules found occupied by something else (a RAMMAP call there failed -EEXIST): never used again */
    unsigned short win[PS5WL_RAMMAP_WINDOWS];            /* live mappings touching each 2 MiB window */
};

struct ps5wl_rammap_call {
    unsigned long long va, bytes;
};

struct ps5wl_rammap_res {           /* what one attached resource holds (zero-initialise; filled by attach, consumed by detach) */
    unsigned ncalls;
    struct ps5wl_rammap_call *call; /* malloc'd by attach, freed when detach unmapped everything */
    unsigned long long bytes;
    int live;
};

/*
 * Map the runs of ONE resource: the runs are rounded out to 16 KiB groups, runs that touch or overlap (in order) share a segment, segments are mapped read-write in calls of at most PS5WL_RAMMAP_CALL_SEGS, each call at the first free
 * VA of the arena.  iov[i] (nruns entries, caller-owned) = the address of run i's first byte.  Everything is checked BEFORE the first call: runs (len != 0, off + len <= ram_bytes,
 * overflow-safe, nruns <= PS5WL_RAMMAP_MAX_RUNS), segments <= PS5WL_RAMMAP_MAX_SEGS (-E2BIG), mapped bytes + b->bytes <= PS5WL_RAMMAP_MAX_BYTES and live maps + calls <=
 * PS5WL_RAMMAP_MAX_LIVE_MAPS (-ENOMEM); arena space / page-table pages are checked per call (-ENOMEM, everything undone).  All or nothing: a failing call unmaps the calls already made.  The budget is charged on success only.
 */
int ps5wl_rammap_attach(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, unsigned long long ram_bytes, const struct ps5wl_run *runs, unsigned nruns,
                        struct ps5wl_rammap_res *res, void **iov);

/* Unmap everything the resource holds (every call, whole) and give the budget back; a no-op when !res->live.  Returns the first UNMAP error (the rest are still attempted).
 * FAIL CLOSED: a call whose UNMAP failed is NOT forgotten: it stays in `res` (live stays 1, ncalls/bytes/call_va describe only the calls still mapped) and its budget charge stays, so
 * the caller can retry; a nonzero return means the guest pages may still be mapped: the caller must NOT answer the guest's DETACH/UNREF as done (or must quarantine the resource).
 * An attach that fails half way and cannot unmap what it mapped moves those mappings into b->stuck (charged, retried by every later attach / detach / ps5wl_rammap_reap). */
int ps5wl_rammap_detach(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, struct ps5wl_rammap_res *res);

/* AFTER a CONFIRMED guest HALT (the HALT ctl returned errno 0): the core has removed every RAMMAP mapping of the process (docs/PS5_ZERO_STAGING_BACKING.md: HALT and process exit remove every
 * mapping first), so the VAs the library still tracks are stale: NO ctl call may touch them (an UNMAP would be -ENOENT or, worse, hit a VA reused since).  These two calls drop the bookkeeping
 * only: ps5wl_rammap_forget_after_halt(res) clears one resource's record (live = 0, no ctl call, no budget change), ps5wl_rammap_budget_reset_after_halt(b) zeroes the whole budget including
 * the stuck / lost / poisoned state.  Call them ONLY after HALT succeeded; if HALT failed or is unknown, keep using detach (which unmaps for real and fails closed). */
void ps5wl_rammap_forget_after_halt(struct ps5wl_rammap_res *res);
void ps5wl_rammap_budget_reset_after_halt(struct ps5wl_rammap_budget *b);

/* The HALT barrier (LKL_RAMMAP_QUIESCE_*, docs/PS5_ZERO_STAGING_BACKING.md): arm once after the self-test passed; poll ps5wl_rammap_quiesce_state() (bit LKL_RAMMAP_Q_REQUESTED = HALT waits for this
 * process); when requested: stop accepting transfers/attaches, drain the workers, ps5wl_rammap_detach every resource, then ps5wl_rammap_quiesce_done() (the core accepts it only with NO live mapping left)
 * or ps5wl_rammap_quiesce_fail().  All return 0 / -errno of the ctl call; the state functions store the LKL_RAMMAP_Q_* bits in *state. */
int ps5wl_rammap_quiesce_arm(const struct ps5wl_rammap_ops *ops);
int ps5wl_rammap_quiesce_state(const struct ps5wl_rammap_ops *ops, unsigned *state);
int ps5wl_rammap_quiesce_done(const struct ps5wl_rammap_ops *ops);
int ps5wl_rammap_quiesce_fail(const struct ps5wl_rammap_ops *ops);

/* Retry every stuck mapping; returns how many are still stuck.  Called by attach and detach too. */
unsigned ps5wl_rammap_reap(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b);

#endif
