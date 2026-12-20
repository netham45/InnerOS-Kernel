/*
 * ps5_kmap.c - see ps5_kmap.h.  Position independent, no libc; every kernel call goes through ps5_mm_raw_get().
 */
#include "ps5_kmap.h"
#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "lkl_host.h"

#define E_NOENT 2
#define E_EXIST 17
#define E_INVAL 22

typedef ps5_u64 __attribute__((may_alias)) u64a;

#define KMAP_DIRTY   0x40ull                                    /* x86 PTE bit 6 */
#define KMAP_LEAF_2M (2ull << 20)
#define IDX(va, lvl) (((va) >> (12 + 9 * ((lvl) - 1))) & 0x1ffull)

static ps5_u64 ld(volatile ps5_u64 *p)
{
    return __atomic_load_n((volatile u64a *)p, __ATOMIC_ACQUIRE);
}

static volatile ps5_u64 *tbl(ps5_u64 pa)
{
    return (volatile ps5_u64 *)ps5_mm_raw_get()->dmap(pa);
}

static void kpmap_lock(void *kpmap)
{
    ps5_mm_raw_get()->mtx_lock((char *)kpmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
}

static void kpmap_unlock(void *kpmap)
{
    ps5_mm_raw_get()->mtx_unlock((char *)kpmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
}

volatile ps5_u64 *ps5_kmap_pde(ps5_u64 kva)
{
    void *kpmap = ps5_mm_raw_get()->kernel_pmap;
    volatile ps5_u64 *pml4, *pdp, *pd;
    ps5_u64 e;

    pml4 = *(volatile ps5_u64 *const *)((char *)kpmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return 0;
    e = ld(&pml4[IDX(kva, 4)]);
    if ((e & PS5_PTE_SEEN) == 0)
        return 0;
    pdp = tbl(e & PS5_PTE_FRAME);
    e = ld(&pdp[IDX(kva, 3)]);
    if ((e & PS5_PTE_SEEN) == 0 || (e & PS5_PTE_PS))
        return 0;
    pd = tbl(e & PS5_PTE_FRAME);
    return &pd[IDX(kva, 2)];
}

int ps5_kmap_mapped(ps5_u64 kva)
{
    void *kpmap = ps5_mm_raw_get()->kernel_pmap;
    volatile ps5_u64 *pml4, *t;
    ps5_u64 e;

    pml4 = *(volatile ps5_u64 *const *)((char *)kpmap + PS5_PMAP_PML4);
    if (pml4 == 0)
        return 0;
    e = ld(&pml4[IDX(kva, 4)]);
    if ((e & PS5_PTE_V) == 0)
        return 0;
    t = tbl(e & PS5_PTE_FRAME);
    e = ld(&t[IDX(kva, 3)]);
    if ((e & PS5_PTE_V) == 0)
        return 0;
    if (e & PS5_PTE_PS)
        return 1;                                    /* 1 GiB leaf */
    t = tbl(e & PS5_PTE_FRAME);
    e = ld(&t[IDX(kva, 2)]);
    if ((e & PS5_PTE_V) == 0)
        return 0;
    if (e & PS5_PTE_PS)
        return 1;                                    /* 2 MiB leaf */
    t = tbl(e & PS5_PTE_FRAME);
    return (ld(&t[IDX(kva, 1)]) & PS5_PTE_V) != 0;
}

/* The PTE of the 4 KiB page at kva (kernel pmap lock held), or 0 when no page-table page stands behind it (empty PDE, a leaf, no PDP / PD). */
static volatile ps5_u64 *pte_of(ps5_u64 kva)
{
    volatile ps5_u64 *pde = ps5_kmap_pde(kva);
    ps5_u64 e;

    if (pde == 0)
        return 0;
    e = ld(pde);
    if ((e & PS5_PTE_V) == 0 || (e & PS5_PTE_PS) != 0)
        return 0;
    return &tbl(e & PS5_PTE_FRAME)[IDX(kva, 1)];
}

static ps5_u64 kernel_pte(ps5_u64 pa)
{
    return (pa & PS5_PTE_FRAME) | PS5_PTE_V | PS5_PTE_RW | PS5_PTE_ACCESSED | KMAP_DIRTY | PS5_PTE_NX;       /* write-back (no PWT/PCD/PAT), supervisor, unmanaged (no software bits) */
}

static int range_ok(ps5_u64 kva, ps5_u64 bytes)
{
    return (kva & (PS5_KMAP_PAGE - 1)) == 0 && bytes != 0 && (bytes & (PS5_KMAP_PAGE - 1)) == 0 && kva + bytes > kva;
}

int ps5_kmap_map(ps5_u64 kva, const ps5_u64 *pa, unsigned n)
{
    void *kpmap = ps5_mm_raw_get()->kernel_pmap;
    unsigned i;
    int e = 0;

    if (n == 0 || pa == 0 || !range_ok(kva, (ps5_u64)n * PS5_KMAP_PAGE))
        return E_INVAL;
    for (i = 0; i < n; i++)
        if ((pa[i] & (PS5_KMAP_PAGE - 1)) != 0 || (pa[i] & ~PS5_PTE_FRAME) != 0)
            return E_INVAL;
    kpmap_lock(kpmap);
    for (i = 0; i < n && e == 0; i++) {
        volatile ps5_u64 *pte = pte_of(kva + (ps5_u64)i * PS5_KMAP_PAGE);

        if (pte == 0)
            e = E_NOENT;
        else if (ld(pte) != 0)
            e = E_EXIST;
    }
    if (e == 0) {
        for (i = 0; i < n; i++)
            __atomic_store_n((volatile u64a *)pte_of(kva + (ps5_u64)i * PS5_KMAP_PAGE), kernel_pte(pa[i]), __ATOMIC_RELEASE);
        ps5_mm_stat_edit(n, 0);
    }
    kpmap_unlock(kpmap);
    return e;
}

/* Counters of the kmap unmap path (the 15 s stats lines "kmap-unmap" and "kmap-flush").  Every Linux pte_clear of a hosted alias is one call of one page; a lazy call (ps5_kmap_unmap_lazy) only clears the PTE and leaves the
 * all-CPU invalidate to ps5_kmap_flush, which the guest's flush_tlb_kernel_range reaches once per vmalloc purge / vunmap.  Updated outside the lock. */
static struct {
    ps5_u64 calls, pages, cleared, single, cycles, max_cycles, if_off, lazy;
    ps5_u64 fl_calls, fl_pages, fl_cycles, fl_max_cycles, fl_if_off;
} kst;

static int intr_enabled(void)
{
    ps5_u64 f;

    __asm__ volatile("pushfq; popq %0" : "=r"(f));
    return (f & 0x200) != 0;
}

void ps5_kmap_stats_get(struct ps5_kmap_stats *out)
{
    out->unmap_calls = __atomic_load_n(&kst.calls, __ATOMIC_RELAXED);
    out->unmap_pages = __atomic_load_n(&kst.pages, __ATOMIC_RELAXED);
    out->unmap_cleared = __atomic_load_n(&kst.cleared, __ATOMIC_RELAXED);
    out->unmap_single = __atomic_load_n(&kst.single, __ATOMIC_RELAXED);
    out->unmap_cycles = __atomic_load_n(&kst.cycles, __ATOMIC_RELAXED);
    out->unmap_max_cycles = __atomic_load_n(&kst.max_cycles, __ATOMIC_RELAXED);
    out->unmap_if_off = __atomic_load_n(&kst.if_off, __ATOMIC_RELAXED);
    out->unmap_lazy = __atomic_load_n(&kst.lazy, __ATOMIC_RELAXED);
    out->flush_calls = __atomic_load_n(&kst.fl_calls, __ATOMIC_RELAXED);
    out->flush_pages = __atomic_load_n(&kst.fl_pages, __ATOMIC_RELAXED);
    out->flush_cycles = __atomic_load_n(&kst.fl_cycles, __ATOMIC_RELAXED);
    out->flush_max_cycles = __atomic_load_n(&kst.fl_max_cycles, __ATOMIC_RELAXED);
    out->flush_if_off = __atomic_load_n(&kst.fl_if_off, __ATOMIC_RELAXED);
}

static void max_note(ps5_u64 *max, ps5_u64 v)
{
    ps5_u64 m = __atomic_load_n(max, __ATOMIC_RELAXED);

    while (v > m && !__atomic_compare_exchange_n(max, &m, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

static void kst_note(ps5_u64 pages, ps5_u64 cleared, ps5_u64 cycles, int if_off, int lazy)
{
    __atomic_fetch_add(&kst.calls, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&kst.pages, pages, __ATOMIC_RELAXED);
    __atomic_fetch_add(&kst.cleared, cleared, __ATOMIC_RELAXED);
    __atomic_fetch_add(&kst.cycles, cycles, __ATOMIC_RELAXED);
    if (pages == 1)
        __atomic_fetch_add(&kst.single, 1, __ATOMIC_RELAXED);
    if (if_off)
        __atomic_fetch_add(&kst.if_off, 1, __ATOMIC_RELAXED);
    if (lazy)
        __atomic_fetch_add(&kst.lazy, 1, __ATOMIC_RELAXED);
    max_note(&kst.max_cycles, cycles);
}

/* Clear every present PTE of [kva, kva + bytes).  lazy = 0: and invalidate the range on every CPU before returning (the caller frees the frames only after).  lazy = 1: the PTEs are cleared, the translations may stay
 * cached on OTHER CPUs; the caller owes ps5_kmap_flush over every page it cleared before the address is mapped again or the frame is given back (host_mem.c keeps the account). */
static ps5_u64 unmap_range(ps5_u64 kva, ps5_u64 bytes, int lazy)
{
    void *kpmap = ps5_mm_raw_get()->kernel_pmap;
    ps5_u64 a, cleared = 0, t0;
    int invalidated = 0;
    const int if_off = !lazy && !intr_enabled();      /* the all-CPU invalidate (0x829de0) takes the interrupts-disabled branch to ud2: count a caller that would reach it that way */

    if (!range_ok(kva, bytes))
        return 0;
    t0 = __builtin_ia32_rdtsc();
    /* The PTEs go in chunks of one page-table page, so no lock hold covers a whole multi-GiB arena; a synchronous range is invalidated on every CPU once, before this returns.  A range inside one page-table page (every
     * Linux pte_clear of a hosted alias: one page) clears and invalidates under ONE lock hold. */
    for (a = kva; a < kva + bytes; ) {
        const ps5_u64 chunk_end = (a | (KMAP_LEAF_2M - 1)) + 1 < kva + bytes ? (a | (KMAP_LEAF_2M - 1)) + 1 : kva + bytes;
        const ps5_u64 first = a;

        kpmap_lock(kpmap);
        for (; a < chunk_end; a += PS5_KMAP_PAGE) {
            volatile ps5_u64 *pte = pte_of(a);

            if (pte != 0 && __atomic_exchange_n((volatile u64a *)pte, 0, __ATOMIC_SEQ_CST) != 0)
                cleared++;
        }
        if (!lazy && first == kva && chunk_end == kva + bytes && cleared != 0) {
            ps5_mm_raw_get()->invalidate_range(kpmap, kva, kva + bytes);
            invalidated = 1;
        }
        kpmap_unlock(kpmap);
    }
    if (!lazy && cleared != 0 && !invalidated) {
        kpmap_lock(kpmap);
        ps5_mm_raw_get()->invalidate_range(kpmap, kva, kva + bytes);
        kpmap_unlock(kpmap);
    }
    if (cleared != 0)
        ps5_mm_stat_edit((unsigned)cleared, 1);
    kst_note(bytes / PS5_KMAP_PAGE, cleared, __builtin_ia32_rdtsc() - t0, if_off, lazy);
    return cleared;
}

ps5_u64 ps5_kmap_unmap(ps5_u64 kva, ps5_u64 bytes)
{
    return unmap_range(kva, bytes, 0);
}

ps5_u64 ps5_kmap_unmap_lazy(ps5_u64 kva, ps5_u64 bytes)
{
    return unmap_range(kva, bytes, 1);
}

void ps5_kmap_flush(ps5_u64 kva, ps5_u64 bytes)
{
    void *kpmap = ps5_mm_raw_get()->kernel_pmap;
    const ps5_u64 lo = kva & ~(PS5_KMAP_PAGE - 1), hi = (kva + bytes + PS5_KMAP_PAGE - 1) & ~(PS5_KMAP_PAGE - 1);
    const int if_off = !intr_enabled();      /* the same all-CPU invalidate: it needs interrupts enabled (0x829e2a, ud2 at 0x829f6d) */
    ps5_u64 t0, cyc;

    if (bytes == 0 || hi <= lo)
        return;
    t0 = __builtin_ia32_rdtsc();
    kpmap_lock(kpmap);
    ps5_mm_raw_get()->invalidate_range(kpmap, lo, hi);
    kpmap_unlock(kpmap);
    cyc = __builtin_ia32_rdtsc() - t0;
    __atomic_fetch_add(&kst.fl_calls, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&kst.fl_pages, (hi - lo) / PS5_KMAP_PAGE, __ATOMIC_RELAXED);
    __atomic_fetch_add(&kst.fl_cycles, cyc, __ATOMIC_RELAXED);
    if (if_off)
        __atomic_fetch_add(&kst.fl_if_off, 1, __ATOMIC_RELAXED);
    max_note(&kst.fl_max_cycles, cyc);
}

int ps5_kmap_leaf2m(ps5_u64 kva, ps5_u64 pa)
{
    void *kpmap = ps5_mm_raw_get()->kernel_pmap;
    volatile ps5_u64 *pde;
    ps5_u64 old;
    int e = 0;

    if ((kva & (KMAP_LEAF_2M - 1)) != 0 || (pa & (KMAP_LEAF_2M - 1)) != 0 || (pa & ~PS5_PTE_FRAME) != 0)
        return E_INVAL;
    kpmap_lock(kpmap);
    pde = ps5_kmap_pde(kva);
    if (pde == 0) {
        e = E_NOENT;
    } else {
        old = ld(pde);
        if ((old & PS5_PTE_V) != 0 && (old & PS5_PTE_PS) != 0) {
            e = E_EXIST;
        } else {
            __atomic_store_n((volatile u64a *)pde, (kernel_pte(pa) & ~PS5_PTE_FRAME) | (pa & PS5_PTE_FRAME & ps5_leaf_2m_frame) | PS5_PTE_PS, __ATOMIC_SEQ_CST);
            ps5_mm_raw_get()->invalidate_range(kpmap, kva, kva + KMAP_LEAF_2M);        /* the old page-table page's translations may be cached */
            ps5_mm_stat_edit(1, 1);
        }
    }
    kpmap_unlock(kpmap);
    return e;
}

int ps5_kmap_leaf_restore(ps5_u64 kva, ps5_u64 saved, int (*pa_ok)(ps5_u64 pa))
{
    void *kpmap = ps5_mm_raw_get()->kernel_pmap;
    volatile ps5_u64 *pde = ps5_kmap_pde(kva);
    ps5_u64 old;
    int r = 1;

    if (pde == 0)
        return 1;
    kpmap_lock(kpmap);
    old = ld(pde);
    if ((old & PS5_PTE_V) != 0 && (old & PS5_PTE_PS) != 0 && pa_ok(old & ps5_leaf_2m_frame)) {
        __atomic_exchange_n((volatile u64a *)pde, saved, __ATOMIC_SEQ_CST);
        ps5_mm_raw_get()->invalidate_range(kpmap, kva, kva + KMAP_LEAF_2M);
        ps5_mm_stat_edit(1, 1);
        r = 0;
    }
    kpmap_unlock(kpmap);
    return r;
}

/* The target hooks of the guest's lazy kernel-alias unmap (core/host/lkl_host.h, host_mem.c; LKL_TARGET_KMAP).  host_mem.c keeps the account of which pages still owe a flush. */
unsigned long long lkl_target_kmap_unmap_lazy(unsigned long long kva, unsigned long long bytes)
{
    return ps5_kmap_unmap_lazy(kva, bytes);
}

void lkl_target_kmap_flush(unsigned long long kva, unsigned long long bytes)
{
    ps5_kmap_flush(kva, bytes);
}
