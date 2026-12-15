/*
 * mm_proj_target.inc - the PS5 native projector (docs/PS5_OWNED_PAGE_TABLES.md).  Included INSIDE core/mm/mm_proj.c (one translation unit with its statics: struct lkl_vmproj, `st`, shortage_injected(), range_ok(),
 * E_*) when core/target/ps5 is on the include path; one_op() then routes every operation here because LKL_TARGET_PMAP_GRANULE (16 KiB) exceeds the 4 KiB projection unit.  The FreeBSD targets never see this file.
 *
 * The native mapping is exactly Linux's: every present Linux PTE becomes one 4 KiB PTE of the endpoint's user pmap, in page tables THE CORE OWNS (ps5_ownpt.h): the user half of an endpoint's vmspace is only a
 * placeholder VM entry that Sony never populates, so each 512 GiB slot the guest touches gets a PML4E that points at a PDP page of ours, and everything below it (PD, PT) is ours too, taken from the page-table reserve
 * (ps5_ptpool.h).  Sony's pmap_enter / pmap_remove / pmap_protect, its 16 KiB groups, its page-table pool and its wire counts are never involved; the guest's frames need no common owner, no alignment and no
 * descriptor, so a granule may mix any RAM frames and hostshm window pages.  The 16 KiB granule is only the unit of the Linux quartet kernel's projection ABI (a 4 KiB kernel needs no change here: every operation is
 * a list of 4 KiB pages).
 *
 *   MAP        address and physical_offset 16 KiB aligned, length 16384.  `reserved` carries the four slot accesses, nibble i = slot i (R 1, W 2, X 4; 0 = hole); reserved == 0 means every slot gets `prot`.  Each
 *              accessible slot's frame is resolved on its own (guest RAM frame, or a hostshm window slot) and set; a slot already mapped is REPLACED (frame and access), a hole clears it.
 *   MAP_SLOTS  the same with four independent guest physical offsets (~0 = hole).
 *   MAP2M      one 2 MiB leaf PDE of ours (2 MiB aligned address, a physically contiguous 2 MiB aligned run of 512 frames).
 *   UNMAP      any 4 KiB range: the PTEs go, a page table left empty is unlinked, invalidated on every CPU and freed.
 *   PROTECT    any 4 KiB range: access &= prot per PTE (never an upgrade), no READ => the PTE goes.
 *   release    every owned PML4E of the pmap is restored to empty and every CPU invalidated BEFORE Sony can walk the placeholder range (vmspace destruction / pmap release).
 *
 * Page-table pressure: a table page that the reserve cannot give evicts a whole 1 GiB window (a PDPE and its tables) of this or another guest pmap; the guest refaults what it needs.  A reserve that stays empty
 * answers -EAGAIN into the bounded guest retry and global/memcg OOM selection.
 */
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_ownpt.h"
#include "ps5_ptpool.h"
#include "ps5_adapt.h"
#include "ps5_fw.h"

#define MM_PROJ_GRANULE LKL_TARGET_PMAP_GRANULE
/* The 2 MiB leaf capability is reported to Linux only by a build whose guest kernel has THP projection (LKL_PS5_MAP2M): an older kernel rejects a granule it does not know. */
#ifdef LKL_PS5_MAP2M
#define MM_PROJ_ATTACH_GRANULE (MM_PROJ_GRANULE | LKL_MM_GRANULE_F_2M)
#endif
#define MM_PROJ_RESIDENT(vp) (ps5_own_as_resident((vp)->pmap))

#define G_BYTES ((lkl_u64)LKL_TARGET_PMAP_GRANULE)
#define G_MASK  (G_BYTES - 1)
#define G_SLOTS ((unsigned)(LKL_TARGET_PMAP_GRANULE / PAGE_SZ))

/* ---- registry of attached vmprojs --------------------------------------------------------------------------------------------------------------------------------------------------------------------
 * lkl_mm_ptres_quiesce() finds every live pmap when the reserve goes away and releases its owned tables (the guest is stopped); the same registry lets page-table pressure evict a window of another guest.
 * Quiesce can run without the CPU lease, so entries carry a busy count that final projector destruction waits for.
 */
#define MM_PROJ_TARGET_HOOKS 1
#define PTX_MAX 4096u
#define PTX_TRIES 32

static void granule_remove_all(struct lkl_vmproj *vp);

static struct { struct lkl_vmproj *vp; lkl_u32 busy; } ptx_tab[PTX_MAX];
static unsigned ptx_n;
static lkl_u32 ptx_overflow, ptx_word;
static void *ptx_mutex;
static lkl_u32 ptx_initializing;

/* Prepare outside Linux's projection_lock: mutex_alloc uses M_WAITOK. */
static void ptx_prepare(void)
{
    void *lock = __atomic_load_n(&ptx_mutex, __ATOMIC_ACQUIRE);

    if (!lock) {
        if (!__atomic_exchange_n(&ptx_initializing, 1, __ATOMIC_ACQUIRE)) {
            lock = OPS->mutex_alloc(0);
            if (!lock)
                __builtin_trap(); /* A missing lock cannot permit an attach. */
            __atomic_store_n(&ptx_mutex, lock, __ATOMIC_RELEASE);
            __atomic_store_n(&ptx_initializing, 0, __ATOMIC_RELEASE);
            lkl_host_wake(&ptx_initializing);
        } else {
            while (!(lock = __atomic_load_n(&ptx_mutex, __ATOMIC_ACQUIRE)))
                (void)lkl_host_wait_ms(&ptx_initializing, 1, 1);
        }
    }
}

static void ptx_lock(void)
{
    OPS->mutex_lock(ptx_mutex);
}
static void ptx_unlock(void)
{
    OPS->mutex_unlock(ptx_mutex);
}
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
/* Called under vp->lock. The walk takes only the pmap's own mutex and mutates nothing. */
static int target_audit_next(struct lkl_vmproj *vp, lkl_u64 start, lkl_u64 end,
                             lkl_u64 *address, lkl_u64 *pa, lkl_u32 *prot)
{
    unsigned p = 0;

    if (ps5_own_as_next(vp->pmap, start, end, address, pa, &p) != 0)
        return -E_NOENT;
    *prot = p;
    return 0;
}
#endif
static int ptx_find(struct lkl_vmproj *vp)
{
    unsigned i;

    for (i = 0; i < ptx_n; i++)
        if (ptx_tab[i].vp == vp)
            return (int)i;
    return -1;
}

static void
target_vp_attached(struct lkl_vmproj *vp)
{
#ifdef LKL_SMP
    unsigned slot;

    /* Only attach creates membership, while holding vp->lock. Stable
     * indices let quiesce walk even when a preceding vmproj is released. */
    ptx_lock();
    for (slot = 0; slot < ptx_n && ptx_tab[slot].vp; slot++)
        ;
    if (slot < PTX_MAX) {
        ptx_tab[slot].vp = vp;
        ptx_tab[slot].busy = 0;
        if (slot == ptx_n)
            ptx_n++;
    } else {
        ptx_overflow++;
    }
    ptx_unlock();
#else
    ptx_lock();
    if (ptx_find(vp) < 0) {
        if (ptx_n < PTX_MAX) {
            ptx_tab[ptx_n].vp = vp;
            ptx_tab[ptx_n].busy = 0;
            ptx_n++;
        } else {
            ptx_overflow++;
        }
    }
    ptx_unlock();
#endif
}

static void
target_vp_destroying(struct lkl_vmproj *vp)
{
    for (;;) {
        int i;

        ptx_lock();
        i = ptx_find(vp);
        if (i < 0) {
            ptx_unlock();
            return;
        }
        if (ptx_tab[i].busy == 0) {
#ifdef LKL_SMP
            ptx_tab[i].vp = NULL;
            while (ptx_n && !ptx_tab[ptx_n - 1].vp)
                ptx_n--;
#else
            ptx_tab[i] = ptx_tab[--ptx_n];
#endif
            ptx_unlock();
            return;
        }
        ptx_unlock();
        (void)lkl_host_wait_ms(&ptx_word, 0, 1);
    }
}

#ifdef LKL_SMP
int host_op_mutex_trylock(struct lkl_mutex *m);
static unsigned ptx_reclaim_next;       /* round-robin start: every pmap gives windows in turn, not always the first one */
#endif

/* Evict one window of ANOTHER attached guest pmap (a pmap whose projector lock is busy is skipped). */
static int ptx_reclaim_others(struct lkl_vmproj *current)
{
#ifdef LKL_SMP
    unsigned i, k, n, start;

    ptx_lock();
    n = ptx_n;
    ptx_unlock();
    start = n ? __atomic_fetch_add(&ptx_reclaim_next, 1, __ATOMIC_RELAXED) % n : 0;
    for (k = 0; k < n; k++) {
        struct lkl_vmproj *other;
        int reclaimed = 0;

        i = (start + k) % n;
        ptx_lock();
        if (i >= ptx_n || !(other = ptx_tab[i].vp) || other == current) {
            ptx_unlock();
            continue;
        }
        ptx_tab[i].busy++;
        ptx_unlock();
        if (host_op_mutex_trylock(other->lock)) {
            if (other->state == ST_ATTACHED && other->pmap)
                reclaimed = (int)ps5_own_as_evict(other->pmap, ~0ull, &other->reclaim_cursor);
            OPS->mutex_unlock(other->lock);
        }
        ptx_lock();
        ptx_tab[i].busy--;
        ptx_unlock();
        if (reclaimed)
            return 1;
    }
#else
    (void)current;
#endif
    return 0;
}

/* The reserve is short: give back a window of this pmap (not the one being mapped) or another's.  1 = something was freed. */
static int ptx_reclaim(struct lkl_vmproj *vp, lkl_u64 va)
{
    return (int)ps5_own_as_evict(vp->pmap, va, &vp->reclaim_cursor) || ptx_reclaim_others(vp);
}

/* Release every owned table of every registered pmap (the guest is stopped).  Returns the number of pmaps visited. */
int lkl_mm_ptres_quiesce(void);
int
lkl_mm_ptres_quiesce(void)
{
    unsigned i = 0, visited = 0;

    ptx_prepare();

    for (;;) {
        struct lkl_vmproj *vp;
#ifndef LKL_SMP
        int j;
#endif

        ptx_lock();
        if (i >= ptx_n) {
            ptx_unlock();
            break;
        }
        vp = ptx_tab[i].vp;
#ifdef LKL_SMP
        if (!vp) {
            ptx_unlock();
            i++;
            continue;
        }
#endif
        ptx_tab[i].busy++;
        ptx_unlock();
        OPS->mutex_lock(vp->lock);
        if (vp->state == ST_ATTACHED && vp->pmap != NULL) {
            granule_remove_all(vp);
            visited++;
        }
        OPS->mutex_unlock(vp->lock);
        ptx_lock();
#ifdef LKL_SMP
        ptx_tab[i].busy--;            /* release cannot remove an entry during a pin */
#else
        j = ptx_find(vp);
        if (j >= 0)
            ptx_tab[j].busy--;
#endif
        ptx_unlock();
        i++;
    }
    return (int)visited;
}

static int
granule_range_ok(lkl_u64 address, lkl_u64 length)
{
    return (address & (PAGE_SZ - 1)) == 0 && (length & (PAGE_SZ - 1)) == 0 && length != 0 && address + length > address && address + length <= USER_MAX;
}

/* ---- 2 MiB leaves ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
 * MAP2M installs ONE leaf PDE of ours.  Everything that touches part of a leaf drops the WHOLE leaf first (ps5_ownpt.c): the native pmap is a cache of Linux's page tables, the next fault re-projects whatever Linux
 * has then (a 2 MiB leaf again, or 4 KiB pages once Linux split the huge page).
 */
#define LEAF_BYTES  (2ull << 20)
#define LEAF_SLOTS  (LEAF_BYTES / PAGE_SZ)
static struct leaf_counter_slot {
    lkl_u32 n[2];                       /* 0 installed, 1 refused ineligible */
    char pad[64];
} __attribute__((aligned(64))) leaf_cnt[LKL_MM_COUNTER_CPUS + 1];
#define LEAF_ADD(k, amount) do { unsigned cpu_ = lkl_mm_counter_slot(); \
    lkl_mm_counter_add32(&leaf_cnt[cpu_].n[k], cpu_, (amount)); } while (0)
void lkl_mm_leaf_counts(lkl_u32 out[2]);
void
lkl_mm_leaf_counts(lkl_u32 out[2])
{
    for (unsigned k = 0; k < 2; k++) {
        out[k] = 0;
        for (unsigned cpu = 0; cpu <= LKL_MM_COUNTER_CPUS; cpu++)
            out[k] += __atomic_load_n(&leaf_cnt[cpu].n[k], __ATOMIC_RELAXED);
    }
}

/* Why a MAP was refused with ERANGE (g24 m3bk: vkcube died with SIGBUS cause -5 after `LKL projection MAP refused: error -34 prot 0x3`): 1 no frame table, 2 a window slot did not resolve (a = lkl_win_pa error, b = slot,
 * c = physical_offset).  Counted; the first 6 and then every power of two are written to the ring. */
extern int lkl_printf(const char *fmt, ...) __attribute__((visibility("hidden")));
static lkl_u32 rng_n[4];
static lkl_u32 refused_n[2];

/* The owned tables refused a mapping for a reason that is not a shortage: the first of each kind is written to the ring (17 = a slot Sony populated, 95 = no live Sony entry has been learned to copy the flag bits of
 * our tables from: the controller's DONATE / BIND / RAMMAP teach it, ps5_ownpt.h; 19 = the owned tables were lost). */
static int
native_refused(int e)
{
    if (__atomic_fetch_add(&refused_n[e == 95], 1, __ATOMIC_RELAXED) == 0)
        lkl_printf("ps5: projector: owned page tables refused a mapping, errno %d%s\n", e, e == 95 ? " (no live Sony page-table entry learned yet)" : e == 17 ? " (the 512 GiB slot is Sony's)" : "");
    return -E_NOMEM;
}

static int
range_refused(unsigned why, const struct lkl_mm_projection *o, lkl_u64 a, lkl_u64 b, lkl_u64 c)
{
    const lkl_u32 n = __atomic_add_fetch(&rng_n[why], 1, __ATOMIC_RELAXED);

    if (n <= 6 || (n & (n - 1)) == 0)
        lkl_printf("ps5: map refused ERANGE why=%u #%u addr=%llx off=%llx prot=%x res=%x a=%llx b=%llx c=%llx\n", why, n, (unsigned long long)o->address, (unsigned long long)o->physical_offset,
                   (unsigned)o->prot, (unsigned)o->reserved, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
    return -E_RANGE;
}

/* The page-table reserve could not give a page: evict windows (this pmap's first, then the others') until the operation fits or nothing is left to evict.  Returns the final result of `try`. */
#define WITH_RECLAIM(vp, va, result, expr) do { \
    unsigned tries_; \
    (result) = (expr); \
    for (tries_ = 0; (result) == E_NOMEM && tries_ < PTX_TRIES && ptx_reclaim((vp), (va)); tries_++) \
        (result) = (expr); \
} while (0)

/* The physical address of the 4 KiB page at LKL physical offset `off`: a guest RAM frame, or a page of a hostshm window (a FreeBSD shared-memory object the core maps; Linux only emits such an offset for a live window
 * file).  A window slot that is unknown, retired or revoked, a write to a read-only object or any execute is refused (the task gets SIGBUS), never fatal.  0, or a refusal reason (1 no frame table, 2 window). */
static int
frame_pa(lkl_u64 off, unsigned acc, lkl_u64 *pa, int *werr)
{
    if (lkl_ram_frame == NULL)
        return 1;
    if (off / PAGE_SZ < lkl_ram_nframes) {
        *pa = lkl_ram_frame[off / PAGE_SZ].pa;
        return 0;
    }
    *werr = lkl_win_pa(lkl_host_ram_base() + off, acc, pa);
    return *werr != 0 ? 2 : 0;
}

/* The common tail of MAP and MAP_SLOTS: set the four slots of the granule at `va` (frames pa[], accesses acc[]). */
static int
project_slots(struct lkl_vmproj *vp, lkl_u64 va, const lkl_u64 pa[G_SLOTS], const unsigned char acc[G_SLOTS], unsigned any_w)
{
    int e;

    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return -E_NODEV;
    }
    if (shortage_injected()) {
        shortage_note();
        return -E_AGAIN;
    }
    WITH_RECLAIM(vp, va, e, ps5_own_as_set(vp->pmap, va, pa, acc, G_SLOTS));
    if (e == E_NOMEM) {
        ps5_ptres_exhausted();
        shortage_note();
        return -E_AGAIN;
    }
    if (e != 0)
        return native_refused(e);                                /* the slot is not ours (Sony populated it), no Sony entry to copy flag bits from, or the owned tables were lost: -ENOMEM */
    if (any_w)
        STAT_ADD(map_rw, 1);
    else
        STAT_ADD(map_ro, 1);
    return 0;
}

static int
granule_map(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    unsigned char acc[G_SLOTS];
    lkl_u64 pa[G_SLOTS];
    unsigned i, any_w = 0, accessible = 0;

    if ((o->address & G_MASK) != 0 || o->length != G_BYTES || (o->physical_offset & (PAGE_SZ - 1)) != 0 || o->address + o->length > USER_MAX)
        return -E_INVAL;
    for (i = 0; i < G_SLOTS; i++) {
        unsigned n = o->reserved == 0 ? o->prot : (o->reserved >> (4 * i)) & 0xf;

        if ((n & ~7u) != 0 || (n != 0 && (n & LKL_MM_PROT_READ) == 0))
            return -E_INVAL;                                     /* x86 has no write-only/exec-only mapping */
        acc[i] = (unsigned char)n;
        any_w |= n & LKL_MM_PROT_WRITE;
        if (n)
            accessible = 1;
    }
    if (!accessible)
        return -E_INVAL;                                         /* an empty MAP is a Linux-side bug: refuse, never map nothing */
    for (i = 0; i < G_SLOTS; i++) {
        int werr = 0, why;

        pa[i] = 0;
        if (acc[i] == 0)
            continue;                                            /* a hole: nothing to resolve, nothing mapped */
        why = frame_pa(o->physical_offset + (lkl_u64)i * PAGE_SZ, acc[i], &pa[i], &werr);
        if (why == 1)
            return range_refused(1, o, 0, 0, 0);
        if (why == 2)
            return range_refused(2, o, (lkl_u64)(long long)werr, i, o->physical_offset);
    }
    return project_slots(vp, o->address, pa, acc, any_w);
}

/* The granule whose four Linux pages need not be neighbours (Wine's shared KUSER_SHARED_DATA followed by a private page, a hostshm page next to a RAM page): four independent offsets, each resolved alone. */
static int
granule_map_slots(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    const struct lkl_mm_projection_slots *slots = (const struct lkl_mm_projection_slots *)o;
    unsigned char acc[G_SLOTS];
    lkl_u64 pa[G_SLOTS];
    unsigned i, any_w = 0, accessible = 0;

    if ((o->address & G_MASK) != 0 || o->length != G_BYTES || o->address + G_BYTES > USER_MAX || o->reserved == 0)
        return -E_INVAL;
    for (i = 0; i < G_SLOTS; i++) {
        const unsigned n = (o->reserved >> (4 * i)) & 0xfu;
        const lkl_u64 off = slots->offsets[i];

        if ((n & ~7u) != 0 || (n != 0 && !(n & LKL_MM_PROT_READ)) || (n != 0 && (off == ~(lkl_u64)0 || (off & (PAGE_SZ - 1)))))
            return -E_INVAL;
        acc[i] = (unsigned char)n;
        pa[i] = 0;
        any_w |= n & LKL_MM_PROT_WRITE;
        if (n != 0) {
            int werr = 0, why = frame_pa(off, n, &pa[i], &werr);

            if (why == 1)
                return range_refused(1, o, 0, 0, 0);
            if (why == 2)
                return range_refused(2, o, (lkl_u64)(long long)werr, i, off);
            accessible = 1;
        }
    }
    if (!accessible)
        return -E_INVAL;
    return project_slots(vp, o->address, pa, acc, any_w);
}

static int
leaf_map(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    const lkl_u64 va = o->address, idx = o->physical_offset / PAGE_SZ;
    const unsigned prot = o->prot;
    lkl_u64 pa0;
    unsigned i;
    int e;

    if ((va & (LEAF_BYTES - 1)) != 0 || (o->physical_offset & (LEAF_BYTES - 1)) != 0 || o->length != LEAF_BYTES || o->reserved != 0 || (prot & ~7u) != 0 || (prot & LKL_MM_PROT_READ) == 0 ||
        va + LEAF_BYTES > USER_MAX)
        return -E_INVAL;
    if (lkl_ram_frame == NULL || idx + LEAF_SLOTS > lkl_ram_nframes)
        return -E_RANGE;
    pa0 = lkl_ram_frame[idx].pa;
    if ((pa0 & (LEAF_BYTES - 1)) != 0)
        goto ineligible;
    for (i = 0; i < LEAF_SLOTS; i++)                                      /* one physically contiguous, 2 MiB aligned run of frames: what a leaf can express */
        if (lkl_ram_frame[idx + i].pa != pa0 + (lkl_u64)i * PAGE_SZ)
            goto ineligible;
    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return -E_NODEV;
    }
    if (shortage_injected()) {
        shortage_note();
        return -E_AGAIN;
    }
    WITH_RECLAIM(vp, va, e, ps5_own_as_set_2m(vp->pmap, va, pa0, prot));
    if (e == E_NOMEM) {
        ps5_ptres_exhausted();
        shortage_note();
        return -E_AGAIN;
    }
    if (e != 0)
        return native_refused(e);
    LEAF_ADD(0, 1);
    if (prot & LKL_MM_PROT_WRITE)
        STAT_ADD(map_rw, 1);
    else
        STAT_ADD(map_ro, 1);
    return 0;
ineligible:
    LEAF_ADD(1, 1);
    return -LKL_MM_E_LEAF_INELIGIBLE;
}

static int
granule_unmap(struct lkl_vmproj *vp, lkl_u64 address, lkl_u64 length)
{
    if (!granule_range_ok(address, length))
        return -E_INVAL;
    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return 0;
    }
    (void)ps5_own_as_unmap(vp->pmap, address, length);           /* only what is mapped costs anything: a never-projected range walks no table */
    STAT_ADD(unmap_calls, 1);
    STAT_ADD(unmap_pages, length / PAGE_SZ);
    return 0;
}

static int
granule_protect(struct lkl_vmproj *vp, lkl_u64 address, lkl_u64 length, lkl_u32 prot)
{
    unsigned allowed = (prot & LKL_MM_PROT_READ) ? prot : 0;

    if (!granule_range_ok(address, length))
        return -E_INVAL;
    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return 0;
    }
    (void)ps5_own_as_restrict(vp->pmap, address, length, allowed);
    STAT_ADD(protect_calls, 1);
    return 0;
}

static int
granule_op(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    if (o->mm_id != vp->mm_id || (o->prot & ~7u) != 0)
        return -E_INVAL;
    switch (o->kind) {
    case LKL_MM_PROJECT_MAP:
        return granule_map(vp, o);
    case LKL_MM_PROJECT_MAP_SLOTS:
        return granule_map_slots(vp, o);
    case LKL_MM_PROJECT_MAP2M:
        return leaf_map(vp, o);
    case LKL_MM_PROJECT_UNMAP:
        return granule_unmap(vp, o->address, o->length);
    case LKL_MM_PROJECT_PROTECT:
        return granule_protect(vp, o->address, o->length, o->prot);
    default:
        return -E_INVAL;
    }
}

static void
granule_remove_all(struct lkl_vmproj *vp)
{
    (void)ps5_own_as_release(vp->pmap);
}
