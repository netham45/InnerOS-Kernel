/*
 * ps5wl_donate.h - the foreground app's side of the RAM donation (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md 1-2, 8-10; Ps5Mem).  The app allocates direct memory with the normal API (so the budget
 * accounting stays true), maps it into ITS OWN address space and donates {VA, length, original SDK allocation offset} to the core (LKL_CTL_RAM / DONATE
 * through syscall 210). The core records PA and SDK offset separately. The app unmaps its own view (no second cacheable alias; unmapping does not free
 * direct memory), and after the guest is halted takes the memory back (RAM_RETURN) and releases it.
 * Every platform call goes through a small ops table, so ordering, rollback and accounting are host-tested with a fake allocator and core
 * (tests/ps5_app_donate_host.c); the app binds the real sceKernel* entries.
 *
 * Contract for ps5wl's session code (the same library is meant to be reused): call alloc -> donate -> [BOOT ... HALT] -> give_back; any failure returns a negative errno with every
 * allocation of this donation already released (nothing leaks); the only state is struct ps5wl_donation.  Never call release/give_back while a guest still runs on the memory.
 */
#ifndef PS5WL_DONATE_H
#define PS5WL_DONATE_H

#include <stddef.h>
#include <stdint.h>

#define PS5WL_DONATE_MAX_EXTENTS 16u            /* = LKL_RAM_MAX_EXTENTS */
#define PS5WL_DONATE_MAX_RUNS 256u               /* core's cumulative physical-run table */
#define PS5WL_DMEM_TYPE_CPU      12             /* direct memory type 12: ordinary write-back CPU memory (dmem type table 0x15010d8 -> pmap memattr 6) */
#define PS5WL_PROT_CPU_RW        0x03
#define PS5WL_DMEM_ALIGN         (2ull << 20)   /* 2 MiB: the core maps 2 MiB leaves wherever the physical run and the arena are 2 MiB congruent */

struct ps5wl_dmem_ops {
    int (*alloc)(size_t len, size_t align, int64_t *phys);            /* sceKernelAllocateDirectMemory(0, pool, len, align, TYPE_CPU, &phys): 0 or an SCE error (non-zero) */
    int (*map)(void **va, size_t len, int64_t phys, size_t align);    /* sceKernelMapDirectMemory(va (in: NULL), len, CPU_RW, 0, phys, align) */
    int (*unmap)(void *va, size_t len);                               /* sceKernelMunmap */
    int (*release)(int64_t phys, size_t len);                         /* sceKernelReleaseDirectMemory */
    int (*ctl)(unsigned op, void *args);                              /* syscall 210: 0 or -errno */
    void (*log)(const char *fmt, ...);
    /* Windowed mode only: reserve over the caller's prior mapping at *va,
     * then map new direct memory into that OWNED reservation at exactly *va.
     * A fixed map must never target an unreserved or failed-reservation VA. */
    int (*reserve)(void **va, size_t len, size_t align);
    int (*map_fixed)(void **va, size_t len, int64_t phys, size_t align);
};

struct ps5wl_donation {
    unsigned n;
    struct { void *va; size_t len; int64_t phys; } ext[PS5WL_DONATE_MAX_RUNS];
    unsigned mapped;                    /* extents still mapped in this process (bit i) */
    unsigned allocated;                 /* extents still allocated (bit i) */
    int donated;                        /* the core holds the table */
    uint64_t total;
    unsigned windowed;                  /* extents are allocated but not mapped at alloc time */
    void *window_va;
    size_t window_len;
    unsigned window_owned;              /* mapped or reserved; unmap on release */
};

/* Allocate and map ceil(mib / extent_mib) extents of extent_mib MiB (the last
 * one smaller).  mib 32..4096, extent_mib 2..1024, at most 16 extents.
 * Whole GiB extents request 1 GiB physical alignment for the core's
 * guest-lifetime write-back DMAP switch. 0 or -errno; partial allocations
 * and mappings are released on error. */
int ps5wl_donation_alloc(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d, unsigned mib, unsigned extent_mib);
/* Allocate unmapped direct-memory extents, up to the core's 256-run bound.
 * DONATE then maps each extent into one reusable reserved VA window, appends
 * it to the core table, and replaces the view with a reservation before the
 * next extent. Requires ops->reserve and ops->map_fixed. */
int ps5wl_donation_alloc_window(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d,
                               unsigned mib, unsigned extent_mib);
/* LKL_CTL_RAM DONATE of every extent, then unmap this process's views.  0, or -errno from the core (the refusal reason is logged); on failure everything is released and `d` is empty. */
int ps5wl_donation_donate(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d);
/* LKL_RAM_F_KLEAVES (0x4): kernel arena 2 MiB write-back leaves for small
 * donations. LKL_RAM_F_DMAP (0x2): whole physically GiB-aligned GiB runs;
 * the core switches the UC DMAP's 1 GiB leaves WB for the guest's lifetime
 * and restores their prior attribute before returning physical memory.
 * The bare UC DMAP must never be used as guest RAM without that switch. */
int ps5wl_donation_donate_ex(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d, unsigned flags);
/* One staged arena step of the core's self-test on the donated memory (LKL_RAM_ARENA_*; the donation must be in place, no guest).  0 or -errno (the core's errno). */
int ps5wl_donation_arena_step(const struct ps5wl_dmem_ops *ops, unsigned step);
/* After HALT: LKL_CTL_RAM RETURN, QUERY must show an empty table.  0, or -errno (-EBUSY while the core still holds the RAM: nothing is released then). */
int ps5wl_donation_return(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d);
/* Release the donation's own direct-memory extents (after return, or before
 * donating); logs extents/bytes successfully released, not a process-global
 * pool delta polluted by other concurrently live direct allocations.
 * Returns -EIO on the first failed release while attempting all extents. */
int ps5wl_donation_release(const struct ps5wl_dmem_ops *ops, struct ps5wl_donation *d);

#endif
