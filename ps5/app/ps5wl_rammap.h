/*
 * ps5wl_rammap.h - the user-space half of the zero-staging virgl backing (docs/PS5_ZERO_STAGING_BACKING.md): prove LKL_CTL_RAMMAP works in the calling process (gpud, the process that
 * runs the vtest server) and map ONE resource's guest-RAM runs at attach, unmap them at detach, inside a hard per-process budget.
 *
 * The core maps guest RAM into this process at 4 KiB granularity through page tables it owns (docs/PS5_OWNED_PAGE_TABLES.md): a run of the guest's backing costs exactly its 4 KiB pages, whatever the
 * layout (no 16 KiB rounding, no coalescing of neighbours, no owner-contiguity rule), and the budget below counts those REAL bytes.
 *
 * THE ARENA.  Every mapping of every resource is placed back to back inside ONE arena of PS5WL_RAMMAP_WINDOWS 1 GiB-aligned windows (first fit, 4 KiB pages; a call never straddles two windows).  The
 * arena's address range is RESERVED once (ops->reserve: a reservation nothing else can take) and the process never touches a page of a window that RAMMAP did not map.  Beside the windows
 * it keeps an ANCHOR (ops->anchor: an ordinary touched page of its own in the same 512 GiB): Sony frees a PDP page whose own entries have all gone, and the core refuses a window that has no live neighbour in
 * its PDP page.  A window is opened with LKL_RAMMAP_WINDOW_OPEN the first time a call needs it: just before, its GiB of the reservation is given back (ops->release) and the CORE inserts its own vm entry over
 * it (object-less, protection NONE: a fault on it fails cleanly, mprotect / madvise / fork cannot reach Sony's pmap through it, and nobody else can take the range), then points the PDPE at page tables it owns.
 * The core closes every window's tables at HALT but keeps the entry (re-opening is a plain OPEN) and drops it at process exit.  The process must NEVER munmap or mremap a window's range while the core holds it.
 *
 * Contract of the ctl call: `ctl(op, args)` returns 0 or -errno (ps5wl_core_ctl, syscall 210); it must be called by the process whose pmap gets the mapping.  Nothing here creates a
 * thread or a process, or writes a guest byte with a value of its own (the self-test writes only through atomic read-modify-writes of 0).
 */
#ifndef PS5WL_RAMMAP_H
#define PS5WL_RAMMAP_H

#include "lkl_core_abi.h"

#define PS5WL_RAMMAP_MAX_BYTES      LKL_RAMMAP_MAX_BYTES /* per process: REAL bytes mapped at any time (= the core's PS5_RAM_EXPORT_MAX_BYTES) */
#define PS5WL_RAMMAP_MAX_LIVE_MAPS  32000u              /* RAMMAP calls (mappings) alive at once; the core has 32768 slots */
#define PS5WL_RAMMAP_CALL_SEGS      LKL_RAMMAP_MAX_SEGS /* segments per RAMMAP call */
#define PS5WL_RAMMAP_MAX_RUNS       (PS5WL_RAMMAP_MAX_BYTES / 4096u) /* 4 KiB guest pages in a maximum-sized resource; also GPU_BACKING_MAX */
#define PS5WL_RAMMAP_WINDOWS        2u                  /* 1 GiB windows of the arena (the byte budget bounds the memory, the second window absorbs fragmentation) */
#define PS5WL_RAMMAP_WINDOW_BYTES   LKL_RAMMAP_WINDOW_BYTES
#define PS5WL_RAMMAP_ARENA_BYTES    (PS5WL_RAMMAP_WINDOWS * PS5WL_RAMMAP_WINDOW_BYTES)
#define PS5WL_RAMMAP_RESERVE_BYTES  (PS5WL_RAMMAP_ARENA_BYTES + PS5WL_RAMMAP_WINDOW_BYTES)   /* the windows and, after them, a GiB that holds the anchor */
#define PS5WL_RAMMAP_ANCHOR_BYTES   0x4000ull           /* the anchor: one 16 KiB ordinary mapping at the start of the GiB after the windows */
#define PS5WL_RAMMAP_PAGES          (PS5WL_RAMMAP_ARENA_BYTES / 0x1000ull)
#define PS5WL_RAMMAP_WINDOW_PAGES   (PS5WL_RAMMAP_WINDOW_BYTES / 0x1000ull)

struct ps5wl_rammap_ops {
    int (*ctl)(unsigned op, void *args);                              /* ps5wl_core_ctl */
    /* A RESERVED range of `bytes` whose start is `align` aligned (the VM entry the process keeps for life: nothing else can take it), or 0.  NULL = ps5wl_rammap_reserve_mmap. */
    unsigned long long (*reserve)(unsigned long long bytes, unsigned long long align);
    /* Make [va, va + bytes) (inside the reservation, never inside a window) an ordinary, touched mapping of the process: 0 or -errno.  NULL = ps5wl_rammap_anchor_mmap. */
    int (*anchor)(unsigned long long va, unsigned long long bytes);
    /* Give up the reservation of [va, va + bytes) (one window's GiB) just before that window's first WINDOW_OPEN: the core then inserts its own vm entry (object-less, protection NONE) over the range, which proves
     * nothing else holds it and keeps everyone else away; 0 or -errno.  NULL = ps5wl_rammap_release_munmap. */
    int (*release)(unsigned long long va, unsigned long long bytes);
    void (*log)(const char *fmt, ...);                                /* "ps5wl rammap: ..." lines (may be NULL) */
};

/* The host / default implementations: mmap(PROT_NONE) trimmed to the alignment and kept; MAP_FIXED read-write anonymous memory over the range, written once; munmap of the range. */
unsigned long long ps5wl_rammap_reserve_mmap(unsigned long long bytes, unsigned long long align);
int ps5wl_rammap_anchor_mmap(unsigned long long va, unsigned long long bytes);
int ps5wl_rammap_release_munmap(unsigned long long va, unsigned long long bytes);

struct ps5wl_run {
    unsigned long long off;         /* frame offset: guest address - lkl_host_ram_base() */
    unsigned long long len;
};

struct ps5wl_rammap_budget {        /* the process-wide state; zero-initialise once */
    unsigned long long bytes;       /* REAL bytes mapped now, including retained rollback windows */
    unsigned maps;                  /* live RAMMAP mappings now (same rule) */
    unsigned long long arena;       /* base of the reserved arena (0 = not reserved yet); the anchor GiB stays the process's for life, the window GiBs are handed to the core (see win_released) */
    unsigned anchored;              /* the anchor mapping exists */
    unsigned win_open;              /* bit w: window w is open in the core now */
    unsigned win_bad;               /* bit w: window w was refused by the core (its range was taken or its PDPE was not empty): never tried again */
    unsigned win_released;          /* bit w: the reservation of window w was given up for the core's own vm entry (once; the core keeps that entry across HALT, so the range is never free between two boots) */
    unsigned long arena_low;        /* lower bound of the first free page of the arena (every page below is busy): first-fit scans start here */
    unsigned char busy[PS5WL_RAMMAP_PAGES / 8u];      /* 4 KiB pages of the arena holding a (possibly stuck) mapping */
};

/* ---- the start-up self-test ---------------------------------------------------------------------------------------------------------------------------- */
struct ps5wl_rammap_selftest {
    int ok;                         /* 1 = passed, nothing stays mapped */
    int step;                       /* the step that failed (0 = none): 1 args/arena, 2 open window, 3 map two scattered pages ro, 4 read, 5 unmap, 6 map rw, 7 rmw, 8 alias, 9 unmap-alias */
    int leaked_maps;                /* mappings of this test whose UNMAP failed twice (they may still exist: 4 KiB each, uncharged); the caller must not advertise (ok = 0 then) */
    int err;                        /* -errno of the failing ctl call, or -EIO for a failed check */
    unsigned long long us_total;
};

/*
 * Reserve the arena + anchor and open window 0 if that has not happened yet, then ONE call of TWO scattered 4 KiB pages (frame offset 0 and the last page of guest RAM): read-only map, read every word of both,
 * unmap; read-write map, atomic fetch-or(0) on the first and last word of each page, a second view of the first page elsewhere, both views must read the same word (a changing guest word is retried up to
 * 8 times), unmap both.  Each step logs `ps5wl rammap: step N ... rc=... us`.  On the first failure everything this call mapped is unmapped, ok = 0, and the return value is -errno / -EIO: the caller then does NOT
 * answer GET_PARAM(0x10A1) with valid=1.  ram_bytes must be a nonzero multiple of 4 KiB (at least 8 KiB).  `b` must be zero-initialised once and is shared with the per-resource calls below.
 */
int ps5wl_rammap_selftest(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, unsigned long long ram_bytes, struct ps5wl_rammap_selftest *t);

/* ---- per-resource windows ---------------------------------------------------------------------------------------------------------------------------- */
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
 * Map the runs of ONE resource: every run is widened to the 4 KiB pages it touches (runs that touch or overlap, in order, share a segment), the segments are mapped read-write in calls of at most
 * PS5WL_RAMMAP_CALL_SEGS, each call at the first free place of the arena.  iov[i] (nruns entries, caller-owned) = the address of run i's first byte.  Everything is checked BEFORE the first call: runs (len != 0,
 * off + len <= ram_bytes, overflow-safe, nruns <= max(2, ceil(backing bytes / 4 KiB)) <= PS5WL_RAMMAP_MAX_RUNS, backing bytes <= 1 GiB), the REAL bytes (the sum of the 4 KiB pages) + b->bytes <=
 * PS5WL_RAMMAP_MAX_BYTES and live maps + calls <= PS5WL_RAMMAP_MAX_LIVE_MAPS (-ENOMEM).  The segment table is allocated to the validated run count; each ctl call still has at most 64 segments.  Arena space
 * is found per call.  On failure, only calls whose rollback UNMAP fails stay charged and in `res` (live=1).  No returned iov is usable on failure.
 */
int ps5wl_rammap_attach(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, unsigned long long ram_bytes, const struct ps5wl_run *runs, unsigned nruns,
                        struct ps5wl_rammap_res *res, void **iov);

/* Unmap everything the resource holds (every call, whole) and give the budget back; a no-op when !res->live.  Returns the first UNMAP error (the rest are still attempted).
 * FAIL CLOSED: a call whose UNMAP failed is NOT forgotten: it stays in `res` (live stays 1, ncalls/bytes/call_va describe only the calls still mapped) and its budget charge stays, so
 * the caller can retry; a nonzero return means the guest pages may still be mapped. A failed attach can leave the same per-resource release obligation.  The windows stay open for reuse. */
int ps5wl_rammap_detach(const struct ps5wl_rammap_ops *ops, struct ps5wl_rammap_budget *b, struct ps5wl_rammap_res *res);

/* AFTER a CONFIRMED guest HALT (the HALT ctl returned errno 0): the core has closed every window and removed every RAMMAP mapping of the process (docs/PS5_ZERO_STAGING_BACKING.md: HALT and process exit
 * close every window first), so the VAs the library still tracks are stale: NO ctl call may touch them (an UNMAP would be -ENOENT or, worse, hit a VA reused since).  These two calls drop the bookkeeping
 * only: ps5wl_rammap_forget_after_halt(res) clears one resource's record (live = 0, no ctl call, no budget change), ps5wl_rammap_budget_reset_after_halt(b) forgets the mappings and the open windows but KEEPS the
 * reserved arena and its anchor (a reservation is never given back; the next boot opens its windows again).
 * Call them ONLY after HALT succeeded; if HALT failed or is unknown, keep using detach (which unmaps for real and fails closed). */
void ps5wl_rammap_forget_after_halt(struct ps5wl_rammap_res *res);
void ps5wl_rammap_budget_reset_after_halt(struct ps5wl_rammap_budget *b);

/* The HALT barrier (LKL_RAMMAP_QUIESCE_*, docs/PS5_ZERO_STAGING_BACKING.md): arm once after the self-test passed; poll ps5wl_rammap_quiesce_state() (bit LKL_RAMMAP_Q_REQUESTED = HALT waits for this
 * process); when requested: stop accepting transfers/attaches, drain the workers, ps5wl_rammap_detach every resource, then ps5wl_rammap_quiesce_done() (the core accepts it only with NO live mapping left)
 * or ps5wl_rammap_quiesce_fail().  All return 0 / -errno of the ctl call; the state functions store the LKL_RAMMAP_Q_* bits in *state. */
int ps5wl_rammap_quiesce_arm(const struct ps5wl_rammap_ops *ops);
int ps5wl_rammap_quiesce_state(const struct ps5wl_rammap_ops *ops, unsigned *state);
int ps5wl_rammap_quiesce_done(const struct ps5wl_rammap_ops *ops);
int ps5wl_rammap_quiesce_fail(const struct ps5wl_rammap_ops *ops);

#endif
