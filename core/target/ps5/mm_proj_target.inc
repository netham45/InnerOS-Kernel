/*
 * mm_proj_target.inc - the PS5 native projector (docs/PS5_PORT_PLAN.md 5, WP-M2/M3).  Included INSIDE core/mm/mm_proj.c (one translation unit with its
 * statics: struct lkl_vmproj, `st`, shortage_injected(), range_ok(), E_*) when core/target/ps5 is on the include path; one_op() then routes every
 * operation here because LKL_TARGET_PMAP_GRANULE (16 KiB) exceeds the 4 KiB projection unit.  The FreeBSD targets never see this file.
 *
 * The native mapping unit is the 16 KiB granule the Sony pmap maps with one descriptor: four 4 KiB PTEs of one physically contiguous, 16 KiB-aligned owner.
 * Linux keeps 4 KiB PTEs (the usermode quartet invariant, kernel/mm/lkl_quartet.c): every present Linux PTE of an aligned user granule maps frame
 * owner + slot, and this file mirrors exactly those slots natively:
 *
 *   MAP     address and physical_offset 16 KiB aligned, length 16384.  `reserved` carries the four slot accesses, nibble i = slot i (R 1, W 2, X 4; 0 = hole);
 *           reserved == 0 means every slot gets `prot`.  The granule is entered with the READ-only 16 KiB descriptor (so an in-between window never exposes
 *           more than reads of the owner frames) and then each slot is set to its exact access by direct PTE editing (mm_pte.c).  A granule already mapped to
 *           the same owner is only edited; one mapped to another owner is removed first.
 *   UNMAP   any 4 KiB range.  Whole granules go through pmap_remove (aligned bounds: an unaligned end overruns on this kernel); a partial granule only turns the
 *           covered slots into holes, and a granule left without an accessible slot is removed so its page-table accounting and resident count stay exact.
 *   PROTECT any 4 KiB range: access &= prot per slot (never an upgrade), no READ => hole; a granule left without an accessible slot is removed.
 *
 *   MAP_SLOTS is the exceptional case where Linux has independent frames in a
 *             granule (for example Wine's shared KUSER_SHARED_DATA followed by
 *             a private page). Sony installs an accounted, non-present
 *             scaffold; under the same pmap lock the core replaces its marker
 *             and four frames with exact Linux PTEs before exposing any slot.
 *             Linux still owns faulting, revocation, and page lifetimes.
 *
 * Sony's pmap_enter panics on an empty pool: exhausted private reserves back off into guest reclaim/OOM, never into domain 0.
 */
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_ram.h"
#include "ps5_ptpool.h"
#include "ps5_adapt.h"
#include "ps5_fw.h"

#define MM_PROJ_GRANULE LKL_TARGET_PMAP_GRANULE
/* The 2 MiB leaf capability is reported to Linux only by a build whose guest kernel has THP projection (LKL_PS5_MAP2M): an older kernel rejects a granule it does not know. */
#ifdef LKL_PS5_MAP2M
#define MM_PROJ_ATTACH_GRANULE (MM_PROJ_GRANULE | LKL_MM_GRANULE_F_2M)
#endif

#define G_BYTES ((lkl_u64)LKL_TARGET_PMAP_GRANULE)
#define G_MASK  (G_BYTES - 1)
#define G_SLOTS ((unsigned)(LKL_TARGET_PMAP_GRANULE / PAGE_SZ))

static void granule_remove_all(struct lkl_vmproj *vp);

/* ---- registry of attached vmprojs and the private page-table pool (docs/PS5_PT_CAPACITY_DESIGN.md L0) --------------------------------------------------
 * While the reserve is installed (ps5_ptres_*, ps5_ptpool.h) each attached pmap's pool-domain byte (pmap+0x280) points at the reserve's domain, so the PT-level pages of the guest's address spaces come
 * from donated memory instead of Sony's fixed pool.  The registry lets lkl_mm_ptres_quiesce() find every live pmap when the reserve goes away: it points them back at domain 0 and removes all their native
 * entries (the guest is stopped), which returns every reserve page to the record. Quiesce can run without the CPU lease, so entries carry a busy count that final projector destruction waits for.
 */
#define MM_PROJ_TARGET_HOOKS 1
#define PTX_MAX 4096u
/* Domain-0 upper tables are guarded against the *actual* Sony pool below.
 * A fixed aggregate quota cannot represent a workload with many pmaps:
 * it refused BL4 mappings with almost 2,000 pool pages still free. */
/* Sum of every pmap's upper charge: the domain-0 pages the guest's native projections hold, for the
 * ptpool stats line (what else drains Sony's pool is the remainder). */
static ps5_u32 ptx_upper_total;
ps5_u32 ps5_ptx_upper_total(void);
ps5_u32 ps5_ptx_upper_total(void)
{
    return __atomic_load_n(&ptx_upper_total, __ATOMIC_RELAXED);
}
static void ptx_upper_claim(struct lkl_vmproj *vp, ps5_u32 n)
{
    vp->upper_charged += n;
    __atomic_add_fetch(&ptx_upper_total, n, __ATOMIC_RELAXED);
}
static void ptx_upper_unclaim(struct lkl_vmproj *vp, ps5_u32 n)
{
    vp->upper_charged -= n;
    __atomic_sub_fetch(&ptx_upper_total, n, __ATOMIC_RELAXED);
}

static void ptx_upper_release(struct lkl_vmproj *vp)
{
    __atomic_sub_fetch(&ptx_upper_total, vp->upper_charged, __ATOMIC_RELAXED);
    vp->upper_charged = 0;
}
static void ptx_upper_reconcile(struct lkl_vmproj *vp, lkl_u64 va, lkl_u64 bytes, ps5_u32 before)
{
    ps5_u32 after = ps5_pt_upper_present(vp->pmap, va, bytes);

    if (before > after) {
        ps5_u32 released = before - after;
        if (released > vp->upper_charged)
            released = vp->upper_charged;
        ptx_upper_unclaim(vp, released);
    }
}
/* Sony may allocate one upper table before an enter fails. Refund only those
 * still absent; retain charges for any table the failing enter left behind. */
static void ptx_upper_failed(struct lkl_vmproj *vp, lkl_u64 va, lkl_u64 bytes, int leaf, ps5_u32 claimed)
{
    ps5_u32 missing;

    (void)ps5_pt_need_split(vp->pmap, va, bytes, leaf, &missing);
    ptx_upper_unclaim(vp, missing < claimed ? missing : claimed);
}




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
/* Called under vp->lock. ps5_pte_read takes only Sony's pmap mutex;
 * neither the registry mutex nor a mutating pmap operation is involved.
 */
static int target_audit_next(struct lkl_vmproj *vp, lkl_u64 start, lkl_u64 end,
                             lkl_u64 *address, lkl_u64 *pa, lkl_u32 *prot)
{
    lkl_u64 va = start & ~(PAGE_SZ - 1);

    while (va < end) {
        lkl_u64 window_end, run = ps5_pde_next_run(vp->pmap, va, end, &window_end);
        lkl_u64 pde;

        if (run == PS5_WINDOW_NONE)
            break;
        if (va < run)
            va = run;
        if (ps5_pde_probe(vp->pmap, va, &pde) != 0)
            return -E_NOSYS; /* A foreign 1 GiB leaf has no slot walk. */
        if (pde & PS5_PTE_PS) {
            *address = va;
            *pa = (pde & PS5_PTE_FRAME) + (va & (PS5_WINDOW_BYTES - 1));
            *prot = ps5_pte_access(pde);
            if (*prot)
                return 0;
            va += PAGE_SZ;
            continue;
        }
        while (va < end && va < window_end) {
            lkl_u64 pte[4];
            unsigned slot = (unsigned)((va / PAGE_SZ) % G_SLOTS);

            if (ps5_pte_read(vp->pmap, va & ~(G_BYTES - 1), pte, NULL) == 0) {
                *prot = ps5_pte_access(pte[slot]);
                if (*prot) {
                    *address = va;
                    *pa = pte[slot] & PS5_PTE_FRAME;
                    return 0;
                }
            }
            va += PAGE_SZ;
        }
    }
    return -E_NOENT;
}
#endif
static void ptx_set_domain(char *pmap, unsigned domain)
{
    if (pmap != NULL)
        __atomic_store_n((volatile unsigned char *)(pmap + PS5_PMAP_DOMAIN), (unsigned char)domain, __ATOMIC_RELAXED);
}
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
        vp->ptx_registered = 1;
        if (slot == ptx_n)
            ptx_n++;
    } else {
        ptx_overflow++;
    }
    ptx_unlock();
#else
    int registered = 0;

    ptx_lock();
    if (ptx_find(vp) < 0) {
        if (ptx_n < PTX_MAX) {
            ptx_tab[ptx_n].vp = vp;
            ptx_tab[ptx_n].busy = 0;
            ptx_n++;
            registered = 1;
        } else {
            ptx_overflow++;
        }
    }
    ptx_unlock();
    if (registered && ps5_ptres_active())
        ptx_set_domain(vp->pmap, PS5_PT_EXT_DOMAIN);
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
            ptx_upper_release(vp);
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
            ptx_upper_release(vp);
            return;
        }
        ptx_unlock();
        (void)lkl_host_wait_ms(&ptx_word, 0, 1);
    }
}
/* Native mappings are disposable projections of Linux page tables. Evict
 * whole 1 GiB windows under genuine PT pressure so Sony can return their
 * PD pages (and an empty PDP), avoiding the window currently being mapped. */
static int ptx_reclaim_mm(struct lkl_vmproj *vp, lkl_u64 avoid, int reserve)
{
    lkl_u64 cursor = vp->reclaim_cursor, end, window;
    unsigned pass;

    for (pass = 0; pass < 2; pass++) {
        while (cursor < USER_MAX) {
            lkl_u64 run = ps5_pde_next_run(vp->pmap, cursor, USER_MAX, &end);
            ps5_u32 before, after, reserve_before;

            if (run == PS5_WINDOW_NONE)
                break;
            window = run & ~((1ull << 30) - 1);
            cursor = window + (1ull << 30);
            if (window == avoid)
                continue;
            before = ps5_pt_upper_present(vp->pmap, window, 1ull << 30);
            reserve_before = reserve ? ps5_ptres_free() : 0;
            if (ps5_mm_remove(vp->pmap, window, cursor))
                continue;
            after = ps5_pt_upper_present(vp->pmap, window, 1ull << 30);
            ptx_upper_reconcile(vp, window, 1ull << 30, before);
            vp->reclaim_cursor = cursor == USER_MAX ? 0 : cursor;
            if (reserve ? ps5_ptres_free() > reserve_before : after < before)
                return 1;
        }
        cursor = 0;
    }
    return 0;
}

#ifdef LKL_SMP
int host_op_mutex_trylock(struct lkl_mutex *m);
#endif
static unsigned ptx_reclaim_next;       /* round-robin start: every pmap gives windows in turn, not always the first one */
static int ptx_reclaim_others(struct lkl_vmproj *current, int reserve)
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
        if (i >= ptx_n || !(other = ptx_tab[i].vp) || other == current ||
            !other->upper_charged) {
            ptx_unlock();
            continue;
        }
        ptx_tab[i].busy++;
        ptx_unlock();
        if (host_op_mutex_trylock(other->lock)) {
            if (other->state == ST_ATTACHED && other->pmap)
                reclaimed = ptx_reclaim_mm(other, USER_MAX, reserve);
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
    (void)reserve;
#endif
    return 0;
}

static int ptx_reclaim(struct lkl_vmproj *current, lkl_u64 va, int reserve)
{
    if (ptx_reclaim_mm(current, va & ~((1ull << 30) - 1), reserve))
        return 1;
    return ptx_reclaim_others(current, reserve);
}

/* Kernel-VA growth (host thread stacks, shared-memory windows) draws on the same domain-0 pool as
 * the guest's native upper tables: before such a claim is refused, evict another guest window. */
int ps5_ptx_reclaim_any(void);
int ps5_ptx_reclaim_any(void)
{
    return ptx_reclaim_others(NULL, 0);
}

static int ptx_reserve_claim(struct lkl_vmproj *vp, ps5_u32 pt, lkl_u64 va)
{
    if (!pt)
        return 1;
#ifdef LKL_SMP
    if (ps5_ptres_claim(pt))
        return 1;
    return ptx_reclaim(vp, va, 1) && ps5_ptres_claim(pt);
#else
    if (ps5_ptres_room(pt))
        return 1;
    return ptx_reclaim(vp, va, 1) && ps5_ptres_room(pt);
#endif
}

/* Domain-0 upper tables (PD/PDP) cannot come from the private reserve.  Another process's windows go first (the faulting
 * process is the one about to use its own again), up to PTX_UPPER_TRIES evictions before the guest is told to retry; and
 * while the pool is below PTX_UPPER_SOFT a granted claim also evicts one idle window elsewhere, so a burst (a game
 * starting) finds headroom instead of the floor.  Path of Exile 2 was OOM-killed with the guest holding ~1300 of them. */
#define PTX_UPPER_TRIES 32
#define PTX_UPPER_SOFT  1400u
static int ptx_upper_reclaim(struct lkl_vmproj *vp, lkl_u64 va)
{
    return ptx_reclaim_others(vp, 0) || ptx_reclaim_mm(vp, va & ~((1ull << 30) - 1), 0);
}
static int ptx_pool_claim(struct lkl_vmproj *vp, ps5_u32 upper, lkl_u64 va)
{
    int tries;

#ifdef LKL_SMP
    if (!ps5_ptpool_claim(upper)) {
#else
    if (!ps5_ptpool_allow(upper)) {
#endif
        if (upper && ps5_ptpool_last_free() < PTX_UPPER_SOFT)
            (void)ptx_reclaim_others(vp, 0);
        return 0;
    }
    for (tries = 0; upper && tries < PTX_UPPER_TRIES; tries++) {
        if (!ptx_upper_reclaim(vp, va))
            break;
#ifdef LKL_SMP
        if (!ps5_ptpool_claim(upper))
#else
        if (!ps5_ptpool_allow(upper))
#endif
            return 0;
    }
    return 12;
}

/* Point every registered pmap back at Sony's pool and remove all their native entries (their reserve pages return to the record).  The caller has stopped the guest.  Returns the number of pmaps visited. */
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
            ptx_set_domain(vp->pmap, 0);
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

/* One granule left without an accessible slot: take it out of the pmap (resident/page-table accounting).  Called with vp->lock held. */
static void
granule_drop_if_empty(struct lkl_vmproj *vp, lkl_u64 group, unsigned accessible)
{
    if (accessible == 0)
        (void)ps5_mm_remove(vp->pmap, group, group + G_BYTES);
}

/* slots [from, to) of the granule at `group`, as a mask */
static unsigned
slot_mask(lkl_u64 group, lkl_u64 from, lkl_u64 to)
{
    unsigned m = 0, i;

    for (i = 0; i < G_SLOTS; i++) {
        lkl_u64 s = group + (lkl_u64)i * PAGE_SZ;

        if (s >= from && s + PAGE_SZ <= to)
            m |= 1u << i;
    }
    return m;
}

/* ---- 2 MiB leaves (docs/PS5_PT_CAPACITY_DESIGN.md L1) ------------------------------------------------------------------------------------------------------
 * MAP2M installs ONE native leaf through Sony's physical-range mapper (unmanaged, no vm_page, parent PD wire count and 128 resident accounted by Sony) into an ABSENT PDE.  Everything that touches part of a
 * leaf drops the WHOLE leaf first (pmap_remove of the full 2 MiB range is clean; a partial range or a pmap_enter into a leaf would demote inside Sony, which takes a pool page and panics when the pool is empty):
 * the native pmap is a cache of Linux's page tables, the next fault re-projects whatever Linux has then (a 2 MiB leaf again, or 16 KiB groups once Linux split the huge page).
 */
#define LEAF_BYTES  PS5_WINDOW_BYTES
#define LEAF_SLOTS  (LEAF_BYTES / PAGE_SZ)
static struct leaf_counter_slot {
    lkl_u32 n[4];
    char pad[64];
} __attribute__((aligned(64))) leaf_cnt[LKL_MM_COUNTER_CPUS + 1];
#define LEAF_ADD(k, amount) do { unsigned cpu_ = lkl_mm_counter_slot(); \
    lkl_mm_counter_add32(&leaf_cnt[cpu_].n[k], cpu_, (amount)); } while (0)
void lkl_mm_leaf_counts(lkl_u32 out[4]);
void
lkl_mm_leaf_counts(lkl_u32 out[4])
{
    for (unsigned k = 0; k < 4; k++) {
        out[k] = 0;
        for (unsigned cpu = 0; cpu <= LKL_MM_COUNTER_CPUS; cpu++)
            out[k] += __atomic_load_n(&leaf_cnt[cpu].n[k], __ATOMIC_RELAXED);
    }
}

/* drop the leaf of the window at `w` (2 MiB aligned) if there is one */
static void
drop_leaf_at(struct lkl_vmproj *vp, lkl_u64 w)
{
    ps5_u64 e;

    if (ps5_pde_probe(vp->pmap, w, &e) == 0 && (e & PS5_PTE_SEEN) != 0 && (e & PS5_PTE_PS) != 0) {
        (void)ps5_mm_remove(vp->pmap, w, w + LEAF_BYTES);
        LEAF_ADD(2, 1);
    }
}

static int
leaf_map(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    const lkl_u64 va = o->address, idx = o->physical_offset / PAGE_SZ;
    const unsigned prot = o->prot;
    lkl_u64 pa0;
    ps5_u32 upper;
    ps5_u64 e;
    unsigned i;

    if ((va & (LEAF_BYTES - 1)) != 0 || (o->physical_offset & (LEAF_BYTES - 1)) != 0 || o->length != LEAF_BYTES || o->reserved != 0 || (prot & ~7u) != 0 || (prot & LKL_MM_PROT_READ) == 0 ||
        va + LEAF_BYTES > USER_MAX)
        return -E_INVAL;
    if (lkl_ram_frame == NULL || idx + LEAF_SLOTS > lkl_ram_nframes)
        return -E_RANGE;
    pa0 = lkl_ram_frame[idx].pa;
    if ((pa0 & (LEAF_BYTES - 1)) != 0)
        goto ineligible;
    for (i = 0; i < LEAF_SLOTS; i++)                                      /* one physically contiguous, 2 MiB aligned run of DONATED frames (no vm_page): what the mapper can express */
        if (lkl_ram_frame[idx + i].page != 0 || lkl_ram_frame[idx + i].pa != pa0 + (lkl_u64)i * PAGE_SZ)
            goto ineligible;
    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return -E_NODEV;
    }
    if (shortage_injected()) {
        shortage_note();
        return -E_AGAIN;
    }
    if (ps5_pde_probe(vp->pmap, va, &e) == 0 && (e & PS5_PTE_SEEN) != 0) {
        /* a PT page of 16 KiB groups (or an older leaf) is in the way: clear the whole window (Sony frees its PT page), then the PDE must be absent */
        (void)ps5_mm_remove(vp->pmap, va, va + LEAF_BYTES);
        LEAF_ADD(3, 1);
        if (ps5_pde_probe(vp->pmap, va, &e) == 0 && (e & PS5_PTE_SEEN) != 0)
            goto ineligible;
    }
    (void)ps5_pt_need_split(vp->pmap, va, LEAF_BYTES, 1, &upper);
    if (!ps5_ptres_active()) {
        ps5_ptres_exhausted();
        shortage_note();
        return -E_AGAIN;
    }
    ptx_upper_claim(vp, upper);
    if (ptx_pool_claim(vp, upper, va)) {
        ptx_upper_unclaim(vp, upper);
        if (upper)
            ps5_ptpool_upper_refused();
        shortage_note();
        return -E_AGAIN;
    }
    ptx_set_domain(vp->pmap, PS5_PT_EXT_DOMAIN);
    {
        int err = ps5_mm_map_pa(vp->pmap, va, LEAF_BYTES, pa0, prot, PS5_MEMATTR_WB);
#ifdef LKL_SMP
        ps5_ptpool_drop(upper);
#endif
        if (err) {
            ptx_upper_failed(vp, va, LEAF_BYTES, 1, upper);
            return -E_NOMEM;
        }
    }
    if (ps5_pde_probe(vp->pmap, va, &e) != 0 || (e & PS5_PTE_SEEN) == 0 || (e & PS5_PTE_PS) == 0 || (e & PS5_PTE_U) == 0 || (e & ps5_leaf_2m_frame) != pa0 ||
        ((e & PS5_PTE_RW) != 0) != ((prot & LKL_MM_PROT_WRITE) != 0) || ((e & PS5_PTE_NX) == 0) != ((prot & LKL_MM_PROT_EXEC) != 0)) {
        (void)ps5_mm_remove(vp->pmap, va, va + LEAF_BYTES);              /* not the entry we asked for: never leave it mapped */
        ptx_upper_failed(vp, va, LEAF_BYTES, 1, upper);
        goto ineligible;
    }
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

/* Why a granule MAP was refused with ERANGE (g24 m3bk: vkcube died with SIGBUS cause -5 after `LKL projection MAP refused: error -34 prot 0x3`): 1 no frame table, 2 a window slot did not resolve (a = lkl_win_pa error,
 * b = slot, c = physical_offset), 3 beyond RAM but no window (idx + 4 > nframes), 4 the four RAM frames do not share one descriptor (a = slot), 5 the first frame is not 16 KiB aligned (a = pa),
 * 6 the four frames are not physically consecutive (a = slot, b = pa[slot], c = pa[0]).  Counted; the first 6 and then every power of two are written to the ring. */
extern int lkl_printf(const char *fmt, ...) __attribute__((visibility("hidden")));
static lkl_u32 rng_n[8];

static int
range_refused(unsigned why, const struct lkl_mm_projection *o, lkl_u64 a, lkl_u64 b, lkl_u64 c)
{
    const lkl_u32 n = __atomic_add_fetch(&rng_n[why], 1, __ATOMIC_RELAXED);

    if (n <= 6 || (n & (n - 1)) == 0)
        lkl_printf("ps5: map refused ERANGE why=%u #%u addr=%llx off=%llx prot=%x res=%x a=%llx b=%llx c=%llx\n", why, n, (unsigned long long)o->address, (unsigned long long)o->physical_offset,
                   (unsigned)o->prot, (unsigned)o->reserved, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
    return -E_RANGE;
}

static int
granule_map(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    unsigned char acc[G_SLOTS];
    unsigned i, any_w = 0, accessible = 0, owner_ok = 0, window = 0;
    lkl_u64 idx, pa4[G_SLOTS];
    void *page;
    int e;

    if ((o->address & G_MASK) != 0 || o->length != G_BYTES || (o->physical_offset & G_MASK) != 0 || o->address + o->length > USER_MAX)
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
    idx = o->physical_offset / PAGE_SZ;
    if (lkl_ram_frame == NULL)
        return range_refused(1, o, 0, 0, 0);
    if (idx >= lkl_ram_nframes) {
        /* Beyond guest RAM: a window (a FreeBSD shared-memory object mapped by the core, hostshm).  Linux only emits such an offset for a live window file; the slot's pages are resolved
         * by PHYSICAL address (lkl_win_pa: the same lookup, checks and lifetime as lkl_win_page, no vm_page needed) and must form one 16 KiB-aligned owner like RAM does. */
        /* A window slot is exactly as long as its object (4 KiB granular): a blob / object whose size is not a multiple of 16 KiB leaves slots of its last granule outside every window (g24 m3bk/m3bm:
         * vkcube's small host-visible buffers died with SIGBUS cause -5 after `MAP refused error -34`).  A slot Linux gives no access (a hole: a page that is not mapped, or beyond the object) is
         * never read or written through the owner, so it needs no resolution: the owner is derived from the slots that DO resolve, which must be physically consecutive and 16 KiB aligned like
         * RAM, and an accessible slot that does not resolve still refuses the MAP. */
        unsigned resolved = 0, first = G_SLOTS;

        for (i = 0; i < G_SLOTS; i++) {
            const int we = lkl_win_pa(lkl_host_ram_base() + o->physical_offset + (lkl_u64)i * PAGE_SZ, acc[i] ? acc[i] : LKL_MM_PROT_READ, &pa4[i]);

            if (we == 0) {
                resolved |= 1u << i;
                if (first == G_SLOTS)
                    first = i;
            } else if (acc[i] != 0) {
                return range_refused(2, o, (lkl_u64)(long long)we, i, o->physical_offset);
            }
        }
        if (first == G_SLOTS)
            return range_refused(2, o, (lkl_u64)-19, 0, o->physical_offset);      /* no slot of the granule resolves at all */
        {
            const lkl_u64 base = pa4[first] - (lkl_u64)first * PAGE_SZ;

            for (i = 0; i < G_SLOTS; i++) {
                if ((resolved & (1u << i)) != 0 && pa4[i] != base + (lkl_u64)i * PAGE_SZ)
                    return range_refused(6, o, i, pa4[i], base);
                pa4[i] = base + (lkl_u64)i * PAGE_SZ;                              /* a hole keeps the owner's frame (hole encoding: user access cleared) */
            }
        }
        page = 0;
        window = 1;
    } else {
        if (idx + G_SLOTS > lkl_ram_nframes)
            return range_refused(3, o, idx, lkl_ram_nframes, 0);     /* shared-memory windows are not 16 KiB owners unless they are a window slot (above) */
        page = lkl_ram_frame[idx].page;
        for (i = 1; i < G_SLOTS; i++)
            if (lkl_ram_frame[idx + i].page != page)
                return range_refused(4, o, i, idx, 0);               /* the owner invariant: one descriptor for the four frames (a "single" 4 KiB-built group is refused) */
        for (i = 0; i < G_SLOTS; i++)
            pa4[i] = lkl_ram_frame[idx + i].pa;
    }
    if (page == 0) {                                                 /* donated RAM or a window: no vm_page; the owner invariant is physical (16 KiB-aligned, four consecutive frames) */
        if ((pa4[0] & (G_BYTES - 1)) != 0)
            return range_refused(5, o, pa4[0], window, 0);
        for (i = 1; i < G_SLOTS; i++)
            if (pa4[i] != pa4[0] + (lkl_u64)i * PAGE_SZ)
                return range_refused(6, o, i, pa4[i], pa4[0]);
    }
    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return -E_NODEV;
    }
    if (shortage_injected()) {
        shortage_note();
        return -E_AGAIN;
    }
    e = ps5_pte_set_if_frames(vp->pmap, o->address, pa4, acc);
    if (e >= 0) {
        owner_ok = 1;             /* already installed and edited under one pmap lock */
    } else if (e == -E_EXIST) {
        if (ps5_mm_remove(vp->pmap, o->address, o->address + G_BYTES) != 0)
            return -E_INVAL;
    } else if (e == -E_2BIG) {
        drop_leaf_at(vp, o->address & ~(LEAF_BYTES - 1));
    } else if (e != -E_NOENT) {
        return e;
    }
    if (!owner_ok) {
        /* PT pages are exclusively private. Missing upper tables belong to Sony's
         * domain 0; neither shortage permits changing a guest pmap to domain 0. */
        ps5_u32 upper, pt = ps5_pt_need_split(vp->pmap, o->address, G_BYTES, 0, &upper);
#ifdef LKL_SMP
        if (!vp->ptx_registered || !ps5_ptres_active() || !ptx_reserve_claim(vp, pt, o->address)) {
            ps5_ptres_exhausted();
            shortage_note();
            return -E_AGAIN;
        }
        ptx_upper_claim(vp, upper);
        if (ptx_pool_claim(vp, upper, o->address)) {
            ps5_ptres_drop(pt);
            ptx_upper_unclaim(vp, upper);
            if (upper)
                ps5_ptpool_upper_refused();
            shortage_note();
            return -E_AGAIN;
        }
        ptx_set_domain(vp->pmap, PS5_PT_EXT_DOMAIN);
        e = page != 0 ? ps5_mm_enter(vp->pmap, o->address, page, LKL_MM_PROT_READ, 0) :
            ps5_ram_enter_pa(vp->pmap, o->address, pa4[0], LKL_MM_PROT_READ, 0);
        ps5_ptpool_drop(upper);
        ps5_ptres_drop(pt);
        if (e != 0) {
            ptx_upper_failed(vp, o->address, G_BYTES, 0, upper);
            return -E_NOMEM;
        }
#else
        if (!ps5_ptres_active() || !ptx_reserve_claim(vp, pt, o->address)) {
            ps5_ptres_exhausted();
            shortage_note();
            return -E_AGAIN;
        }
        ptx_upper_claim(vp, upper);
        ptx_set_domain(vp->pmap, PS5_PT_EXT_DOMAIN);
        if (ptx_pool_claim(vp, upper, o->address)) {
            ptx_upper_unclaim(vp, upper);
            if (upper)
                ps5_ptpool_upper_refused();
            shortage_note();
            return -E_AGAIN;
        }
        e = page != 0 ? ps5_mm_enter(vp->pmap, o->address, page, LKL_MM_PROT_READ, 0) :
            ps5_ram_enter_pa(vp->pmap, o->address, pa4[0], LKL_MM_PROT_READ, 0);
        if (e != 0) {
            ptx_upper_failed(vp, o->address, G_BYTES, 0, upper);
            return -E_NOMEM;
        }
#endif
    }
    if (!owner_ok && ps5_pte_set(vp->pmap, o->address, 0xf, acc, NULL) < 0)
        return -E_NOMEM;                                         /* the granule vanished under us: the vmspace is going away */
    if (any_w)
        STAT_ADD(map_rw, 1);
    else
        STAT_ADD(map_ro, 1);
    (void)window;
    return 0;
}

/* The only projector path whose four Linux pages need not have one physical
 * owner.  A dark Sony entry allocates and accounts the PT and the group; the
 * four user mappings are installed directly before the entry becomes live.
 * Replacing a live frame first removes its whole group, so no CPU can observe
 * a partially rewritten, accessible descriptor. */
/* The outer pmap lock remains held across Sony's recursive pmap_enter and
 * the exact-frame edit. The firmware's dark protection keeps all four
 * scaffold PTEs non-present, and vp->lock serializes projector faults. */
static int
granule_enter_slots(void *pmap, lkl_u64 va, void *desc,
                    const ps5_u64 pa[4], const unsigned char acc[4])
{
    int e;

    ps5_pte_group_lock(pmap);
    e = ps5_mm_enter_dark(pmap, va, desc);
    if (!e) {
        e = ps5_pte_set_frames(pmap, va, pa, acc);
        if (e < 0)
            (void)ps5_mm_remove(pmap, va, va + G_BYTES);
        else
            e = 0;
    }
    ps5_pte_group_unlock(pmap);
    return e;
}

enum {
    SLOTS_BAD_HEADER = 1, SLOTS_BAD_ACCESS, SLOTS_NO_ACCESS,
    SLOTS_NO_FRAME, SLOTS_RELEASED, SLOTS_SHORTAGE,
    SLOTS_REMOVE, SLOTS_SCAFFOLD, SLOTS_PTPOOL,
    SLOTS_ENTER, SLOTS_SET_FRAMES, SLOTS_BAD_DISPATCH,
};
static lkl_u32 slots_refusal_n[SLOTS_BAD_DISPATCH + 1];
static const char *const slots_reason[SLOTS_BAD_DISPATCH + 1] = {
    [SLOTS_BAD_HEADER] = "header", [SLOTS_BAD_ACCESS] = "access-or-offset",
    [SLOTS_NO_ACCESS] = "empty-access", [SLOTS_NO_FRAME] = "window-frame",
    [SLOTS_RELEASED] = "released", [SLOTS_SHORTAGE] = "shortage-injected",
    [SLOTS_REMOVE] = "remove", [SLOTS_SCAFFOLD] = "scratch-descriptor",
    [SLOTS_PTPOOL] = "page-table-pool", [SLOTS_ENTER] = "enter",
    [SLOTS_SET_FRAMES] = "set-frames", [SLOTS_BAD_DISPATCH] = "mm-id-or-prot",
};

/* Fault-service failures are reported only here, never on a successful MAP.
 * Include the complete wire operation so a bad nibble, offset or prior
 * native mapping can be distinguished from another source of -EINVAL. */
static int
slots_refused(unsigned why, int error, const struct lkl_mm_projection_slots *group,
              unsigned slot, int remove_rc)
{
    const struct lkl_mm_projection *o = &group->op;
    const lkl_u32 n = __atomic_add_fetch(&slots_refusal_n[why], 1, __ATOMIC_RELAXED);

    if (n <= 6 || (n & (n - 1)) == 0)
        lkl_printf("ps5: MAP_SLOTS refused check=%s why=%u #%u error=%d addr=%llx len=%llx prot=%x access=%x slot=%u offsets=%llx,%llx,%llx,%llx remove_rc=%d\n",
                   slots_reason[why], why, n, error, (unsigned long long)o->address,
                   (unsigned long long)o->length, (unsigned)o->prot,
                   (unsigned)o->reserved, slot,
                   (unsigned long long)group->offsets[0],
                   (unsigned long long)group->offsets[1],
                   (unsigned long long)group->offsets[2],
                   (unsigned long long)group->offsets[3], remove_rc);
    return error;
}

static int
granule_map_slots(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    const struct lkl_mm_projection_slots *slots =
        (const struct lkl_mm_projection_slots *)o;
    const lkl_u64 va = o->address;
    ps5_u64 pa[4], old[4], scaffold = 0;
    unsigned char acc[4];
    unsigned i, first = 4, any_w = 0, same = 0;
    ps5_u32 upper, pt;
    int e;

    if ((va & G_MASK) || o->length != G_BYTES ||
        va + G_BYTES > USER_MAX || o->reserved == 0)
        return slots_refused(SLOTS_BAD_HEADER, -E_INVAL, slots, 4, -1);
    for (i = 0; i < 4; i++) {
        const unsigned n = (o->reserved >> (4 * i)) & 0xfu;
        const lkl_u64 off = slots->offsets[i];

        if ((n & ~7u) || (n && !(n & LKL_MM_PROT_READ)) ||
            (n && (off == ~(lkl_u64)0 || (off & (PAGE_SZ - 1)))))
            return slots_refused(SLOTS_BAD_ACCESS, -E_INVAL, slots, i, -1);
        acc[i] = (unsigned char)n;
        any_w |= n & LKL_MM_PROT_WRITE;
        if (!n)
            continue;
        if (lkl_ram_frame && off / PAGE_SZ < lkl_ram_nframes)
            pa[i] = lkl_ram_frame[off / PAGE_SZ].pa;
        else if (lkl_win_pa(lkl_host_ram_base() + off, n, &pa[i]))
            return slots_refused(SLOTS_NO_FRAME, -E_RANGE, slots, i, -1);
        if (first == 4)
            first = i;
    }
    if (first == 4)
        return slots_refused(SLOTS_NO_ACCESS, -E_INVAL, slots, 4, -1);
    scaffold = pa[first] & ~G_MASK;
    for (i = 0; i < 4; i++)
        if (!acc[i])
            pa[i] = scaffold + (lkl_u64)i * PAGE_SZ;
    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return slots_refused(SLOTS_RELEASED, -E_NODEV, slots, 4, -1);
    }
    if (shortage_injected()) {
        shortage_note();
        return slots_refused(SLOTS_SHORTAGE, -E_AGAIN, slots, 4, -1);
    }
    if (ps5_pte_read(vp->pmap, va, old, NULL) == 0) {
        const ps5_u64 managed = ps5_fw(PS5_FW_PS5_CONST_PTE_MANAGED);

        same = 1;
        for (i = 0; i < 4; i++)
            if ((old[i] & PS5_PTE_FRAME) != pa[i] ||
                (old[i] & managed)) /* no PV may describe independent frames */
                same = 0;
        if (!same) {
            const int remove_rc = ps5_mm_remove(vp->pmap, va, va + G_BYTES);

            if (remove_rc)
                return slots_refused(SLOTS_REMOVE, -E_INVAL, slots, 4, remove_rc);
        }
    } else {
        drop_leaf_at(vp, va & ~(LEAF_BYTES - 1));
    }
    if (!same) {
        char desc[PS5_DESC_BYTES] __attribute__((aligned(8)));

        if (ps5_ram_scratch_desc(desc, scaffold))
            return slots_refused(SLOTS_SCAFFOLD, -E_NOMEM, slots, 4, -1);
        pt = ps5_pt_need_split(vp->pmap, va, G_BYTES, 0, &upper);
        /* Only upper-level pages come from domain 0. */
#ifdef LKL_SMP
        if (!vp->ptx_registered || !ps5_ptres_active() || !ptx_reserve_claim(vp, pt, va)) {
            ps5_ptres_exhausted();
            shortage_note();
            return slots_refused(SLOTS_PTPOOL, -E_AGAIN, slots, 4, -1);
        }
        ptx_upper_claim(vp, upper);
        if (ptx_pool_claim(vp, upper, va)) {
            ps5_ptres_drop(pt);
            ptx_upper_unclaim(vp, upper);
            if (upper)
                ps5_ptpool_upper_refused();
            shortage_note();
            return slots_refused(SLOTS_PTPOOL, -E_AGAIN, slots, 4, -1);
        }
        ptx_set_domain(vp->pmap, PS5_PT_EXT_DOMAIN);
        e = granule_enter_slots(vp->pmap, va, desc, pa, acc);
        ps5_ptpool_drop(upper);
        ps5_ptres_drop(pt);
#else
        if (!ps5_ptres_active() || !ptx_reserve_claim(vp, pt, va)) {
            ps5_ptres_exhausted();
            shortage_note();
            return slots_refused(SLOTS_PTPOOL, -E_AGAIN, slots, 4, -1);
        }
        ptx_upper_claim(vp, upper);
        ptx_set_domain(vp->pmap, PS5_PT_EXT_DOMAIN);
        if (ptx_pool_claim(vp, upper, va)) {
            ptx_upper_unclaim(vp, upper);
            if (upper)
                ps5_ptpool_upper_refused();
            shortage_note();
            return slots_refused(SLOTS_PTPOOL, -E_AGAIN, slots, 4, -1);
        }
        e = granule_enter_slots(vp->pmap, va, desc, pa, acc);
#endif
        if (e) {
            ptx_upper_failed(vp, va, G_BYTES, 0, upper);
            return slots_refused(SLOTS_ENTER, -E_NOMEM, slots, 4, -1);
        }
    }
    if (same) {
        /* Another projector can replace this pmap group after our read:
         * never let a stale MAP_SLOTS rewrite its new owner's frames. */
        e = ps5_pte_set_if_frames_unmanaged(vp->pmap, va, pa, acc);
        if (e == -E_EXIST || e == -E_NOENT || e == -E_2BIG)
            return slots_refused(SLOTS_SET_FRAMES, -E_AGAIN, slots, 4, -1);
        if (e < 0)
            return slots_refused(SLOTS_SET_FRAMES, e, slots, 4, -1);
    }
    if (any_w)
        STAT_ADD(map_rw, 1);
    else
        STAT_ADD(map_ro, 1);
    return 0;
}

static int
granule_unmap(struct lkl_vmproj *vp, lkl_u64 address, lkl_u64 length)
{
    lkl_u64 end = address + length, a = address, group;
    ps5_u32 upper_before;
    unsigned accessible;

    if (!granule_range_ok(address, length))
        return -E_INVAL;
    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return 0;
    }
    upper_before = vp->upper_charged ? ps5_pt_upper_present(vp->pmap, address, length) : 0;
    {   /* the windows at the two ends of the range that it covers only in part: their leaf (if any) goes whole; windows it covers entirely are removed cleanly by pmap_remove below */
        const lkl_u64 w0 = address & ~(LEAF_BYTES - 1), w1 = (end - 1) & ~(LEAF_BYTES - 1);

        if (address != w0 || end < w0 + LEAF_BYTES)
            drop_leaf_at(vp, w0);
        if (w1 != w0 && end < w1 + LEAF_BYTES)
            drop_leaf_at(vp, w1);
    }
    group = a & ~G_MASK;
    if (group != a || end < group + G_BYTES) {                   /* a partial head granule (which may also hold the tail) */
        unsigned mask = slot_mask(group, a, end < group + G_BYTES ? end : group + G_BYTES);

        if (ps5_pte_restrict(vp->pmap, group, mask, 0, &accessible) >= 0)
            granule_drop_if_empty(vp, group, accessible);
        a = group + G_BYTES;
    }
    if (a < end && (end & G_MASK) != 0) {                        /* a partial tail granule */
        group = end & ~G_MASK;
        if (ps5_pte_restrict(vp->pmap, group, slot_mask(group, group, end), 0, &accessible) >= 0)
            granule_drop_if_empty(vp, group, accessible);
        end = group;
    }
    while (a < end) {                                            /* whole granules, only where a page-table window is present: a never-projected range costs no pmap call at all */
        lkl_u64 run_end, w = ps5_pde_next_run(vp->pmap, a, end, &run_end), lo, hi;

        if (w == PS5_WINDOW_NONE)
            break;
        lo = w > a ? w : a;
        hi = run_end < end ? run_end : end;
        (void)ps5_mm_remove(vp->pmap, lo, hi);
        a = hi;
        if (run_end >= end)
            break;
    }
    if (upper_before)
        ptx_upper_reconcile(vp, address, length, upper_before);
    STAT_ADD(unmap_calls, 1);
    STAT_ADD(unmap_pages, length / PAGE_SZ);
    return 0;
}

static int
granule_protect(struct lkl_vmproj *vp, lkl_u64 address, lkl_u64 length, lkl_u32 prot)
{
    lkl_u64 end = address + length, group;
    ps5_u32 upper_before;
    unsigned allowed = (prot & LKL_MM_PROT_READ) ? prot : 0;

    if (!granule_range_ok(address, length))
        return -E_INVAL;
    if (vp->state == ST_RELEASED) {
        STAT_ADD(stale_ops, 1);
        return 0;
    }
    upper_before = vp->upper_charged ? ps5_pt_upper_present(vp->pmap, address, length) : 0;
    LEAF_ADD(2, ps5_pde_drop_leaves(vp->pmap, address & ~(LEAF_BYTES - 1), (end + LEAF_BYTES - 1) & ~(LEAF_BYTES - 1)));   /* a PROTECT touching a leaf drops it whole */
    for (group = address & ~G_MASK; group < end;) {              /* only the groups inside present page-table windows: a PROTECT over a mostly-empty range walks nothing there */
        lkl_u64 run_end, w = ps5_pde_next_run(vp->pmap, group, end, &run_end), g, stop;

        if (w == PS5_WINDOW_NONE)
            break;
        g = w > group ? w : group;
        stop = run_end < end ? run_end : end;
        for (; g < stop; g += G_BYTES) {
            unsigned mask = slot_mask(g, address, end), accessible;

            if (mask != 0 && ps5_pte_restrict(vp->pmap, g, mask, allowed, &accessible) >= 0)
                granule_drop_if_empty(vp, g, accessible);
        }
        group = stop;
    }
    if (upper_before)
        ptx_upper_reconcile(vp, address, length, upper_before);
    STAT_ADD(protect_calls, 1);
    return 0;
}

static int
granule_op(struct lkl_vmproj *vp, const struct lkl_mm_projection *o)
{
    if (o->mm_id != vp->mm_id || (o->prot & ~7u) != 0)
        return o->kind == LKL_MM_PROJECT_MAP_SLOTS
            ? slots_refused(SLOTS_BAD_DISPATCH, -E_INVAL,
                            (const struct lkl_mm_projection_slots *)o, 4, -1)
            : -E_INVAL;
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
    (void)ps5_mm_remove(vp->pmap, 0, USER_MAX);
}
