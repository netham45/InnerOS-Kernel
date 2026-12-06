/*
 * lkl_mm.h - the core side of native projection (plan 2.2 frame lookup, 4.2).
 *
 * Linux (kernel/arch/lkl/kernel/ext_user/mm_kernel.inc) owns the authoritative
 * mm, the per-mm projector list, its serialization (projection_lock) and the
 * fan-out: for every revocation it calls ops->project() once per attached
 * opaque, for a MAP only on the faulting thread group's opaque.  This module is
 * what ONE opaque does.  Opaque = struct lkl_vmproj, one per FreeBSD vmspace
 * (one per Linux thread group endpoint); the core's endpoint code creates it.
 *
 *   attach   takes a vmspace reference, reports the projection granule (4 KiB; 16 KiB on the PS5, see below)
 *   project  MAP    pmap_enter(vmspace pmap, va, lkl_ram_frame[off>>12].page, prot)
 *            UNMAP  pmap_remove(va, va+len)
 *            PROTECT pmap_protect(va, va+len, prot)   (prot = what remains allowed)
 *   release  removes every native entry (terminal); destroy drops the vmspace reference
 *
 * Native entries are always direct 4 KiB PTEs with exactly Linux's R/W/X; a
 * write mapping exists only if Linux sent WRITE (it does so only on a write fault
 * of a writable, dirty PTE).  Errors are negative Linux errnos; Linux turns any
 * error into DEAD (lkl_host_dead), never FreeBSD panic.
 *
 * Freestanding; native mutexes can wait, but MAP never waits for memory.
 */
#ifndef LKL_MM_H
#define LKL_MM_H

#include "lkl_core_abi.h"

/* ---- mirror of struct lkl_ext_user_projection (asm/ext_user.h) ----------------- */
#define LKL_MM_PROJECT_MAP      1u
#define LKL_MM_PROJECT_UNMAP    2u
#define LKL_MM_PROJECT_PROTECT  3u
#define LKL_MM_PROJECT_PARK     4u      /* deleted: rejected */
#define LKL_MM_PROJECT_MAP2M    5u      /* PS5 only: one 2 MiB leaf (docs/PS5_PT_CAPACITY_DESIGN.md L1): address and physical_offset 2 MiB aligned, length 2 MiB, prot uniform R/W/X, reserved = 0.  Not accepted on a target that did not report LKL_MM_GRANULE_F_2M. */
#define LKL_MM_GRANULE_F_2M     (1ull << 32)    /* ORed into the granule reply of attach: this projector accepts MAP2M (Linux masks it off) */
#define LKL_MM_PROJECT_MAP_SLOTS 6u      /* complete 16 KiB group, four independent 4 KiB guest physical offsets; see lkl_mm_projection_slots */
#define LKL_MM_E_LEAF_INELIGIBLE 31             /* EMLINK: MAP2M refused for a PHYSICAL reason (PA run not 2 MiB aligned/contiguous, not donated RAM, the window could not be cleared); nothing installed, resend as 16 KiB groups */

#define LKL_MM_PROT_READ        1u      /* == LKL_EXT_USER_PROT_* == VM_PROT_READ/WRITE/EXECUTE */
#define LKL_MM_PROT_WRITE       2u
#define LKL_MM_PROT_EXEC        4u

/*
 * Granule projection (a target whose native granule exceeds 4 KiB; today the PS5, LKL_TARGET_PMAP_GRANULE 16384, docs/PS5_PORT_PLAN.md 5):
 *   attach reports the granule (Linux accepts 16384 only with CONFIG_LKL_EXT_USER_QUARTET);
 *   MAP     address and physical_offset granule-aligned, length = granule; `reserved` = the slot accesses, nibble i (bits 4i..4i+2) = slot i
 *           (R 1, W 2, X 4, 0 = hole: no user access), reserved == 0 = every slot gets `prot`.  The four frames must be one owner (one descriptor);
 *   UNMAP / PROTECT take any 4 KiB-aligned range and change only the covered slots (per-slot hardware protection, core/target/ps5/mm_pte.c).
 */
#define LKL_MM_SLOT_NIBBLE(a0, a1, a2, a3) \
    ((lkl_u32)(((a0) & 7u) | (((a1) & 7u) << 4) | (((a2) & 7u) << 8) | (((a3) & 7u) << 12)))
#define LKL_MM_SLOT_ACCESS(reserved, i)    (((reserved) >> (4u * (i))) & 7u)

struct lkl_mm_projection {
    lkl_u32 kind;
    lkl_u32 prot;
    lkl_u32 flags;
    lkl_u32 reserved;
    lkl_u64 address;
    lkl_u64 length;
    lkl_u64 physical_offset;            /* MAP only: byte offset into LKL RAM */
    lkl_u64 mm_id;
};
_Static_assert(sizeof(struct lkl_mm_projection) == 48, "mirror of struct lkl_ext_user_projection");
/* A single checked MAP_SLOTS transaction.  Inaccessible slots have offset
 * UINT64_MAX; the header's reserved nibbles give the exact Linux PTE access. */
struct lkl_mm_projection_slots {
    struct lkl_mm_projection op;
    lkl_u64 offsets[4];
};
_Static_assert(sizeof(struct lkl_mm_projection_slots) == 80, "mirror of struct lkl_ext_user_projection_slots");

/* ---- ops table registered with Linux (4 slots, mirrored by ext_user.h) ---- */
struct lkl_mm_ops {
    int (*attach)(void *opaque, lkl_u64 mm_id, lkl_s32 pid, lkl_s32 tid, lkl_u64 *granule);
    int (*project)(void *opaque, const struct lkl_mm_projection *ops, lkl_u32 count);
    int (*release)(void *opaque, lkl_u64 mm_id);
    int (*project_checked)(void *opaque, const struct lkl_mm_projection *ops,
                           lkl_u32 count, const lkl_u64 *seq, lkl_u64 expected);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
    lkl_u32 size;
    int (*audit_next)(void *opaque, lkl_u64 start, lkl_u64 end,
                      lkl_u64 *address, lkl_u64 *native_pa,
                      lkl_u32 *native_prot);
    int (*audit_frame)(lkl_u64 physical_offset, lkl_u64 *native_pa);
#endif
};
extern const struct lkl_mm_ops lkl_mm_ops;

/* BOOT: register lkl_mm_ops with Linux (lkl_ext_user_register_projection_ops). */
int lkl_mm_register(void);

/* ---- per-vmspace object ------------------------------------------------------------ */
struct lkl_vmproj;
/* proc = the endpoint's struct proc * (the vmspace is looked up, referenced, at attach).
 * NULL on ENOMEM. */
struct lkl_vmproj *lkl_mm_vmproj_create(void *proc);
/* Frees the object and drops its native vmspace reference; LKL_EBUSY while attached.
 * Linux releases the native mappings either through the mm
 * notifier (ops->release) or, when the endpoint's vmspace is retired while sibling
 * threads of a shared mm live on (exec/exit of a CLONE_VM/vfork child), through
 * lkl_ext_user_detach_vmspace(mm_id, opaque) - call that first, outside BSD proc/map
 * locks, then destroy. */
int lkl_mm_vmproj_destroy(struct lkl_vmproj *vp);
/* Native resident pages of the vmspace (pmap pm_stats.resident_count); 0 when not attached. */
lkl_u64 lkl_mm_vmproj_resident(struct lkl_vmproj *vp);
/* Attached state / mm identity (diagnostics). */
lkl_u32 lkl_mm_vmproj_state(const struct lkl_vmproj *vp);     /* 0 new, 1 attached, 2 released */
lkl_u64 lkl_mm_vmproj_mm_id(const struct lkl_vmproj *vp);

/* ---- counters (SNAPSHOT) -------------------------------------------------------------- */
struct lkl_mm_stats {
    lkl_u64 vmproj_live;                /* created, not destroyed */
    lkl_u64 attached;                   /* currently attached */
    lkl_u64 attaches, releases;
    lkl_u64 map_ro, map_rw;             /* MAP installs by resulting write permission */
    lkl_u64 unmap_calls, unmap_pages;
    lkl_u64 protect_calls;
    lkl_u64 stale_ops;                  /* UNMAP/PROTECT/MAP arriving after release */
    lkl_u64 errors;                     /* ops rejected or failed */
    lkl_u64 map_shortage;               /* MAPs refused with -EAGAIN: the host had no page for pmap_enter (PMAP_ENTER_NOSLEEP) */
    lkl_u64 map_backoff_naps;           /* 5 ms naps faulting threads took outside the lease while the shortage window was open */
    lkl_u64 op_n[3], op_tsc[3], op_max[3];   /* per-op timers (MAP, UNMAP, PROTECT; only where LKL_TARGET_STATS_PERIOD_NS != 0): calls, TSC cycles inside one_op, longest single op */
};
void lkl_mm_stats(struct lkl_mm_stats *out);
/* A thread about to enter Linux for a user page fault (no lease held): nap while a MAP was refused for lack of host memory a moment ago.  Returns the naps taken. */
unsigned lkl_mm_shortage_backoff(void);
/* LKL_CORE_TEST only: the next @n MAPs find the host out of pages (test-lease 0 0 256+n). */
void lkl_mm_test_shortage(lkl_u32 n);

#endif
