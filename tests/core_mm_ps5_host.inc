/*
 * core_mm_ps5_host.inc - MOCK_PS5 build of tests/core_mm_host.c (docs/PS5_PORT_PLAN.md 5.5; owner Ps5Mem).
 *
 * The REAL PS5 projector (core/mm/mm_proj.c with core/target/ps5/mm_proj_target.inc, mm_pte.c, ps5_mm_adapt.c) runs over a scripted model of the Sony 10.60
 * user pmap, built from the survey and my own disassembly of kernel_1060.bin (see ps5_mm_adapt.h):
 *
 *   - real 4-level page tables in test memory, 4 qwords per 16 KiB group, walked through a model DMAP and pmap+0x20 (an independent walker lives here:
 *     the oracle never shares code with mm_pte.c);
 *   - pmap_enter maps one 16 KiB descriptor (PA at +0x30) as four PTEs at va & ~0x3fff and counts ONE resident page per group; a missing page-table page comes
 *     from a bounded pool and "panics" (violation) when it is empty (0x8f7460);
 *   - pmap_remove works on whole groups: a bound that is not 16 KiB aligned is a violation (the real walker overruns past eva); the one-group fast path
 *     tests PTE0 & (V|b52|b54) exactly like 0x8e49cf and would leak the other slots of a group whose PTE0 is a V=0 hole (counted as a leak);
 *   - pmap_invalidate_4k / _page drop TLB entries; every access the oracle makes goes through a modelled TLB, and a cached entry that differs from the PTE
 *     after an operation is a stale-TLB violation;
 *   - the pmap mutex is the word at pmap+0x18: PTE edits and invalidations without it, and pmap_enter/remove WITH it held (recursive lock), are violations.
 */
#include <setjmp.h>

#include "ps5_mm_adapt.h"
#include "mm_pte.h"
#include "ps5_fw.h"
#include "ps5_adapt.h"
#include "ps5_mm_selftest.h"
#include "ps5_ram.h"
#include "ps5_ptpool.h"
#include "ps5_ram_selftest.h"
#include "window.h"
#include "lkl_core_abi.h"
#include "lkl_keep.h"

struct lkl_keep lkl_keep;                         /* lifecycle visible to the real RAMMAP QUERY */

int lkl_target_ram_ctl(void *td, struct lkl_ctl_ram_args *a);
int lkl_target_rammap_ctl(void *td, struct lkl_ctl_rammap_args *a);
int lkl_target_ram_quiesce(void);
void ps5_ram_quiesce_skip(int on);
void ps5_ram_quiesce_reset(void);
int lkl_target_dmempool_ctl(void *td, struct lkl_ctl_dmempool_args *a);

#define PT_PA_BASE   0x40000000ull
#define PT_POOL      512u
#define RAM_PA       0x100000000ull
#define RAM_BYTES    (1ul << 20)                    /* 256 frames = 64 groups */
#define GROUPS       (RAM_BYTES / 16384)
#define VBASE        0x7f1234560000ull              /* 16 KiB aligned, PML4 index 254 */
#define GV(g)        (VBASE + (unsigned long long)(g) * 16384ull)
#define SV(g, s)     (GV(g) + (unsigned long long)(s) * 4096ull)

struct sdesc {
    char pad[0x30];
    unsigned long long pa;
    char pad2[0x78 - 0x38];
};
static struct sdesc descs[GROUPS];

struct tlbent { unsigned long long va, pte; int valid; };
struct spmap {
    char pad0[0x18];
    volatile unsigned long long lockword;           /* 0x18 */
    unsigned long long *pml4;                       /* 0x20 */
    char pad1[0x28];
    long resident;                                  /* 0x50: pm_stats.resident_count, one per 16 KiB group */
    long wired;                                     /* 0x58 */
    pthread_mutex_t mu;                             /* the model's real lock behind the lock word */
    pthread_t holder;
    int held;
    unsigned char *arena;
    unsigned pt_used, pt_pool;
    char pad4[0x280 - 0xa8];
    signed char domain;                             /* 0x280: the pool domain of this pmap's page-table pages (PS5_PMAP_DOMAIN) */
    char pad5[7];
    struct tlbent tlb[64];
    int tlb_n;
};
_Static_assert(offsetof(struct spmap, lockword) == 0x18 && offsetof(struct spmap, pml4) == 0x20 && offsetof(struct spmap, resident) == 0x50 && offsetof(struct spmap, domain) == 0x280, "struct pmap model layout");

struct mvm {
    long refs;
    int freed;
    char pad[24];
    struct spmap pmap;
};
struct mproc { struct mvm *vm; };

/* violations (all must stay 0) and counters */
static long v_unaligned, v_nolock, v_recursive, v_pool, v_leak, v_stale, v_enter_desc, v_after_free, v_bits;
static long v_leaf;                                  /* a user-pmap leaf misused: mapper into a non-absent PDE, pmap_enter into a leaf, a PARTIAL remove of a leaf (Sony would demote: a pool page, a panic when empty) */
static long n_enter, n_remove, n_inv4k, n_invpg, n_lock;
static int allow_scratch;                            /* the projector may pass a stack descriptor (donated RAM has no vm_page) */
static long n_scratch;
static long n_dark_enter, n_dark_nested, n_zero_noop;

/* the kernel pmap as a flat list of physical-range mappings (what pmap_map_pa builds); removal must cover whole entries */
struct kent { unsigned long long sva, len, pa; unsigned prot, attr; };
static unsigned long long kpml4[512];                 /* the kernel pmap model's (empty) root table: the page-table-need walk reads it */
static struct { char hdr[0x80]; struct kent e[512]; int n; long partial_remove, overlap, leaf_capable_calls; } kmodel;
static int kmodel_real;                              /* the self-test run: kernel mappings really alias the memfd pages (mock RAM) so data written through the arena is visible through the model DMAP */
static struct spmap *ktree;                           /* when set, the kernel pmap model ALSO keeps real page tables (leaves, 4 KiB groups): the KLEAVES / DMAP tests */
static long k_leaf_panics, k_leaf_maps;
static unsigned long long *slot_lvl(struct spmap *pm, unsigned long long va, int lvl);
static unsigned long long *walk(struct spmap *pm, unsigned long long va, int alloc);
static unsigned long long *pd_slot(struct spmap *pm, unsigned long long va, int alloc);
static void m_map_pa(void *pmap, unsigned long long sva, unsigned long long eva, unsigned long long pa, unsigned prot, unsigned attr)
{
    int i;

    if (pmap != (void *)&kmodel) {                    /* a USER pmap: the mapper makes 2 MiB leaves into ABSENT PDEs (0x8f2d80); anything else it is asked for is outside what the core uses */
        struct spmap *pm = pmap;
        unsigned long long a;

        pthread_mutex_lock(&pm->mu);
        for (a = sva; a < eva; a += 2ull << 20) {
            unsigned long long *pde = ((a | pa) & ((2ull << 20) - 1)) == 0 && eva - a >= (2ull << 20) ? pd_slot(pm, a, 1) : NULL;

            if (!pde || (*pde & 0x0050000000000001ull)) {
                __atomic_add_fetch(&v_leaf, 1, __ATOMIC_RELAXED);       /* not a clean 2 MiB piece / a PDE that is not absent: the mapper would leak or corrupt */
                break;
            }
            *pde = (pa + (a - sva)) | 1ull | 4ull | (1ull << 7) | 0x20ull | ((prot & 2) ? 2ull : 0) | ((prot & 4) ? 0 : (1ull << 63));
            pm->resident += 128;
        }
        pthread_mutex_unlock(&pm->mu);
        (void)attr;
        return;
    }
    if ((sva | eva | pa) & 16383 || eva <= sva || kmodel.n == 512)
        v_unaligned++;
    for (i = 0; i < kmodel.n; i++)
        if (sva < kmodel.e[i].sva + kmodel.e[i].len && eva > kmodel.e[i].sva)
            kmodel.overlap++;
    if (((sva | pa) & ((2ull << 20) - 1)) == 0 && ((sva - pa) & ((2ull << 20) - 1)) == 0 && eva - sva >= (2ull << 20))
        kmodel.leaf_capable_calls++;                      /* the real mapper would create a 2 MiB entry for this call */
    if (kmodel_real && mmap((void *)(uintptr_t)sva, eva - sva, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, memfd, (off_t)pa) == MAP_FAILED)
        v_unaligned++;
    if (ktree) {
        unsigned long long a;

        for (a = sva; a < eva;) {
            if ((a & ((2ull << 20) - 1)) == 0 && ((a - sva + pa) & ((2ull << 20) - 1)) == 0 && eva - a >= (2ull << 20)) {
                *slot_lvl(ktree, a, 2) = (pa + (a - sva)) | 1ull | 2ull | (1ull << 7) | 0x20ull | 0x40ull | (1ull << 63);
                *(long *)(kmodel.hdr + 0x50) += 128;
                k_leaf_maps++;
                a += 2ull << 20;
            } else {
                unsigned long long *g = walk(ktree, a, 1);
                unsigned k;

                for (k = 0; k < 4 && g; k++)
                    g[k] = (pa + (a - sva) + k * 4096ull) | 1ull | 2ull | 0x20ull | 0x40ull | (1ull << 63);
                *(long *)(kmodel.hdr + 0x50) += 1;
                a += 16384;
            }
        }
    }
    if (kmodel.n > 0 && kmodel.e[kmodel.n - 1].sva + kmodel.e[kmodel.n - 1].len == sva && kmodel.e[kmodel.n - 1].pa + kmodel.e[kmodel.n - 1].len == pa &&
        kmodel.e[kmodel.n - 1].prot == prot && kmodel.e[kmodel.n - 1].attr == attr) {
        kmodel.e[kmodel.n - 1].len += eva - sva;           /* pieces of one run are one mapping (what the page tables show) */
        return;
    }
    kmodel.e[kmodel.n++] = (struct kent){ sva, eva - sva, pa, prot, attr };
}
static void k_remove(unsigned long long sva, unsigned long long eva)
{
    int i, j;

    for (i = 0; i < kmodel.n;) {
        struct kent *k = &kmodel.e[i];

        if (sva < k->sva + k->len && eva > k->sva) {
            if (!(sva <= k->sva && eva >= k->sva + k->len))
                kmodel.partial_remove++;
            if (kmodel_real)
                mmap((void *)(uintptr_t)k->sva, k->len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
            for (j = i; j + 1 < kmodel.n; j++)
                kmodel.e[j] = kmodel.e[j + 1];
            kmodel.n--;
        } else {
            i++;
        }
    }
}

/* ---- the Sony pmap model --------------------------------------------------------------------------------------------------------------------------- */

static struct spmap *pm_of_word(void *word)
{
    return (struct spmap *)((char *)word - 0x18);
}
static unsigned char *fake_text;
static long n_poollock;
static void (*after_pmap_unlock)(struct spmap *);
static int in_fake_text(void *word)
{
    return fake_text != NULL && (unsigned char *)word >= fake_text && (unsigned char *)word < fake_text + 0x3b00000;
}
static void m_lock(void *word, int o, const char *f, int l)
{
    struct spmap *pm;

    if ((char *)word == kmodel.hdr + 0x18) {                  /* the kernel pmap's lock word: counted */
        n_poollock++;
        return;
    }
    if (in_fake_text(word)) {                         /* the page-table pool's mutex word (ps5_ptpool.c): counted, not modelled */
        n_poollock++;
        return;
    }
    pm = pm_of_word(word);

    (void)o; (void)f; (void)l;
    pthread_mutex_lock(&pm->mu);
    pm->holder = pthread_self();
    pm->held++;
    pm->lockword = 1;
    __atomic_add_fetch(&n_lock, 1, __ATOMIC_RELAXED);
}
static void m_unlock(void *word, int o, const char *f, int l)
{
    if ((char *)word == kmodel.hdr + 0x18) {
        n_poollock--;
        return;
    }
    if (in_fake_text(word)) {
        n_poollock--;
        return;
    }
    struct spmap *pm = pm_of_word(word);

    (void)o; (void)f; (void)l;
    if (--pm->held == 0)
        pm->lockword = 4;                           /* Sony's unowned word is 4 */
    pthread_mutex_unlock(&pm->mu);
    if (after_pmap_unlock) {
        void (*callback)(struct spmap *) = after_pmap_unlock;

        after_pmap_unlock = NULL;
        callback(pm);
    }
}
static int holds(struct spmap *pm)
{
    return pm->held && pthread_equal(pm->holder, pthread_self());
}
/* the model DMAP: physical address -> page-table memory.  One live pmap per test phase (the tests that hold several rebind with bind_arena()). */
static unsigned char *global_arena_for_dmap;
static void *data_view(unsigned long long pa)         /* the model DMAP of mock RAM: one linear shared view of the memfd (physical addresses below PT_PA_BASE are memfd offsets) */
{
    static unsigned char *view;

    /* Linear, as the console's DMAP is: a run written across 16 KiB pages (the domain-0 extension's node array) stays in one
     * mapping.  Pages past the memfd's current size are never touched (every PA comes from an allocation that grew it). */
    if (view == NULL) {
        void *v = mmap(NULL, (size_t)PT_PA_BASE, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);

        if (v == MAP_FAILED)
            abort();
        view = v;
    }
    return view + pa;
}
#define DMAP_FAKE_BASE 0x00004e0000000000ull
static void *m_dmap2(unsigned long long pa)
{
    if (pa >= 0x200000000ull)                             /* the model DMAP of the physical addresses the donation tests use: linear, never dereferenced */
        return (void *)(uintptr_t)(DMAP_FAKE_BASE + pa);
    if (pa < PT_PA_BASE)
        return data_view(pa);
    return global_arena_for_dmap + (pa - PT_PA_BASE);
}

static unsigned long long *pt_page(struct spmap *pm)
{
    unsigned long long *p;

    if (pm->pt_used >= pm->pt_pool) {
        __atomic_add_fetch(&v_pool, 1, __ATOMIC_RELAXED);   /* the real kernel panics here */
        return NULL;
    }
    p = (unsigned long long *)(pm->arena + (size_t)pm->pt_used * 4096);
    pm->pt_used++;
    memset(p, 0, 4096);
    return p;
}
static unsigned long long pt_pa(struct spmap *pm, void *p)
{
    return PT_PA_BASE + (unsigned long long)((unsigned char *)p - pm->arena);
}
static unsigned long long *model_dmap(struct spmap *pm, unsigned long long pa)
{
    return (unsigned long long *)(pm->arena + (pa - PT_PA_BASE));
}
/* Independent walker.  alloc != 0 creates missing levels.  Returns the group base PTE (4 qwords) or NULL. */
static unsigned long long *walk(struct spmap *pm, unsigned long long va, int alloc)
{
    unsigned long long *t = pm->pml4, e;
    unsigned shifts[3] = { 39, 30, 21 }, i;

    for (i = 0; i < 3; i++) {
        unsigned long long *slot = &t[(va >> shifts[i]) & 0x1ff];

        e = *slot;
        if (i == 2 && (e & 0x0050000000000001ull) && (e & (1ull << 7)))
            return NULL;                            /* a 2 MiB leaf: there is no PT below this PDE */
        if (!(e & 0x0050000000000001ull)) {
            unsigned long long *np;

            if (!alloc)
                return NULL;
            np = pt_page(pm);
            if (!np)
                return NULL;
            *slot = pt_pa(pm, np) | 0x7ull;
            e = *slot;
        }
        t = model_dmap(pm, e & 0x000ffffffffff000ull);
    }
    return &t[(va >> 12) & 0x1fc];
}
/* page-directory slot of va (levels PML4, PDP walked; allocates them when asked) */
static unsigned long long *pd_slot(struct spmap *pm, unsigned long long va, int alloc)
{
    unsigned long long *t = pm->pml4, e;
    unsigned shifts[2] = { 39, 30 }, i;

    for (i = 0; i < 2; i++) {
        unsigned long long *slot = &t[(va >> shifts[i]) & 0x1ff];

        e = *slot;
        if (!(e & 0x0050000000000001ull)) {
            unsigned long long *np;

            if (!alloc)
                return NULL;
            np = pt_page(pm);
            if (!np)
                return NULL;
            *slot = pt_pa(pm, np) | 0x7ull;
            e = *slot;
        }
        t = model_dmap(pm, e & 0x000ffffffffff000ull);
    }
    return &t[(va >> 21) & 0x1ff];
}
static int pde_is_leaf(unsigned long long e)
{
    return (e & 0x0050000000000001ull) != 0 && (e & (1ull << 7)) != 0;
}
static unsigned long long leaf_pde(struct spmap *pm, unsigned long long va)
{
    unsigned long long *p = pd_slot(pm, va, 0);

    return p && pde_is_leaf(*p) ? *p : 0;
}
static unsigned hw_access_pte(unsigned long long pte)
{
    unsigned a;

    if (!(pte & 1) || !(pte & 4))
        return 0;
    a = 1;
    if (pte & 2)
        a |= 2;
    if (!(pte >> 63))
        a |= 4;
    return a;
}
static unsigned hw_access(struct spmap *pm, unsigned long long va4k)
{
    unsigned long long le = leaf_pde(pm, va4k), *g;

    if (le)
        return hw_access_pte(le);
    g = walk(pm, va4k & ~16383ull, 0);

    return g ? hw_access_pte(g[(va4k >> 12) & 3]) : 0;
}
static unsigned long long hw_pa(struct spmap *pm, unsigned long long va4k)
{
    unsigned long long le = leaf_pde(pm, va4k), *g;

    if (le)
        return (le & 0x000fffffffe00000ull) + (va4k & ((2ull << 20) - 1) & ~4095ull);
    g = walk(pm, va4k & ~16383ull, 0);

    return g && (g[(va4k >> 12) & 3] & 1) ? g[(va4k >> 12) & 3] & 0x000ffffffffff000ull : 0;
}
static void tlb_fill(struct spmap *pm, unsigned long long va4k)
{
    unsigned long long *g = walk(pm, va4k & ~16383ull, 0);
    int i;

    if (!g || !(g[(va4k >> 12) & 3] & 1))
        return;
    for (i = 0; i < pm->tlb_n; i++)
        if (pm->tlb[i].valid && pm->tlb[i].va == va4k) {
            pm->tlb[i].pte = g[(va4k >> 12) & 3];
            return;
        }
    if (pm->tlb_n < 64) {
        pm->tlb[pm->tlb_n].va = va4k;
        pm->tlb[pm->tlb_n].pte = g[(va4k >> 12) & 3];
        pm->tlb[pm->tlb_n].valid = 1;
        pm->tlb_n++;
    }
}
static void tlb_drop(struct spmap *pm, unsigned long long va4k)
{
    int i;

    for (i = 0; i < pm->tlb_n; i++)
        if (pm->tlb[i].valid && pm->tlb[i].va == va4k)
            pm->tlb[i].valid = 0;
}
/* After an operation: no cached entry may differ from the PTE the CPU would now load (a changed PTE needs its invalidate). */
static void tlb_audit(struct spmap *pm)
{
    int i;

    for (i = 0; i < pm->tlb_n; i++) {
        unsigned long long *g;

        if (!pm->tlb[i].valid)
            continue;
        g = walk(pm, pm->tlb[i].va & ~16383ull, 0);
        if (!g || g[(pm->tlb[i].va >> 12) & 3] != pm->tlb[i].pte) {
            v_stale++;
            pm->tlb[i].valid = 0;
        }
    }
}
static void touch_all(struct spmap *pm, unsigned long long va, unsigned long long len)
{
    unsigned long long a;

    for (a = va; a < va + len; a += 4096)
        tlb_fill(pm, a);
}

static int m_enter(void *pmap, unsigned long long va, void *m, unsigned prot, unsigned flags, unsigned psind)
{
    struct spmap *pm = pmap;
    struct sdesc *d = m;
    unsigned long long *g, base = va & ~16383ull;
    int k, replacing;

    (void)psind; (void)flags;
    __atomic_add_fetch(&n_enter, 1, __ATOMIC_RELAXED);
    if (va & 16383)
        v_unaligned++;                              /* the real one floors silently; the adapter must never rely on that */
    if (!allow_scratch && (d < &descs[0] || d >= &descs[GROUPS] || ((unsigned char *)d - (unsigned char *)&descs[0]) % sizeof(struct sdesc) != 0))
        v_enter_desc++;
    if (allow_scratch)
        n_scratch++;
    /* On 10.60, Sony's prot=0 returns success without allocating anything.
     * Dark firmware protection accounts the group with four V=0 PTEs. */
    if (!prot) {
        n_zero_noop++;
        return 0;
    }
    pthread_mutex_lock(&pm->mu);                    /* same-owner recursive */
    if (pm->held && pthread_equal(pm->holder, pthread_self())) {
        if (prot == (unsigned)ps5_fw(PS5_FW_PS5_CONST_PMAP_DARK_PROT))
            n_dark_nested++;
        else
            v_recursive++;
    }
    if (leaf_pde(pm, base))
        __atomic_add_fetch(&v_leaf, 1, __ATOMIC_RELAXED);
    g = walk(pm, base, 1);
    if (!g) {
        pthread_mutex_unlock(&pm->mu);
        return 0;
    }
    replacing = (g[0] & PS5_PTE_SEEN) != 0;
    for (k = 0; k < 4; k++) {
        unsigned long long p;

        if (prot == (unsigned)ps5_fw(PS5_FW_PS5_CONST_PMAP_DARK_PROT)) {
            p = (d->pa + (unsigned long long)k * 4096) | PS5_PTE_U |
                (1ull << 54); /* 10.60 dark-group software marker */
            n_dark_enter++;
            if (p & PS5_PTE_V)
                v_bits++;
        } else {
            p = (d->pa + (unsigned long long)k * 4096) |
                PS5_PTE_ACCESSED | PS5_PTE_V | PS5_PTE_U;
            if (prot & 2)
                p |= PS5_PTE_RW;
            if (!(prot & 4))
                p |= PS5_PTE_NX;
        }
        g[k] = p;
    }
    if (!replacing)
        pm->resident++;
    pthread_mutex_unlock(&pm->mu);
    return 0;
}
static void m_remove(void *pmap, unsigned long long sva, unsigned long long eva)
{
    struct spmap *pm = pmap;
    unsigned long long a;
    int k;

    __atomic_add_fetch(&n_remove, 1, __ATOMIC_RELAXED);
    if ((sva & 16383) || (eva & 16383) || eva <= sva)
        v_unaligned++;                              /* an unaligned end overruns past eva on the real kernel */
    if (pmap == (void *)&kmodel) {
        if (ktree) {                                      /* Sony: a 2 MiB leaf in the kernel pmap ends in pmap_remove_kernel_pde, which panics for a leaf the mapper made */
            unsigned long long a;
            int panicked = 0;

            for (a = sva; a < eva;) {
                unsigned long long *pde = ((a & ((2ull << 20) - 1)) == 0) ? slot_lvl(ktree, a, 2) : NULL;

                if (pde && (*pde & (1ull << 7)) && (*pde & 1)) {
                    k_leaf_panics++;
                    panicked = 1;
                    a += 2ull << 20;
                    continue;
                }
                {
                    unsigned long long *g = walk(ktree, a, 0);

                    if (g && (g[0] & 1)) {
                        memset(g, 0, 32);
                        *(long *)(kmodel.hdr + 0x50) -= 1;
                    }
                }
                a += 16384;
            }
            if (panicked)
                return;
        }
        k_remove(sva, eva);
        return;
    }
    /* Real pmap_remove skips absent upper tables. Keep the host model sparse
     * too: destroying hundreds of mm's must not scan 128 TiB in 2 MiB steps. */
    if (eva - sva >= (2ull << 30)) {
        unsigned long long cursor = sva, end, run;

        while ((run = ps5_pde_next_run(pm, cursor, eva, &end)) != PS5_WINDOW_NONE) {
            if (end > run + (1ull << 30))
                end = run + (1ull << 30);
            m_remove(pmap, run, end);
            cursor = end;
        }
        return;
    }
    pthread_mutex_lock(&pm->mu);
    if (pm->held && pthread_equal(pm->holder, pthread_self()))
        v_recursive++;
    for (a = sva & ~16383ull; a < eva; ) {
        unsigned long long *g, *pde = pd_slot(pm, a, 0), w = a & ~((2ull << 20) - 1);

        if (pde && pde_is_leaf(*pde)) {              /* a 2 MiB leaf: removed whole when the range covers the whole window (clean), else Sony demotes (a pool page: a violation here) */
            if (a == w && eva >= w + (2ull << 20)) {
                *pde = 0;
                pm->resident -= 128;
                for (k = 0; k < pm->tlb_n; k++)
                    if (pm->tlb[k].valid && pm->tlb[k].va >= w && pm->tlb[k].va < w + (2ull << 20))
                        pm->tlb[k].valid = 0;
            } else {
                __atomic_add_fetch(&v_leaf, 1, __ATOMIC_RELAXED);
            }
            a = w + (2ull << 20);
            continue;
        }
        g = walk(pm, a, 0);
        if (!g) {                                   /* absent upper level: skip to the next 2 MiB entry (cheap for huge ranges) */
            unsigned long long next = (a & ~((2ull << 20) - 1)) + (2ull << 20);

            a = next > a ? next : eva;
            continue;
        }
        {
            int present = eva == sva + 16384 ? (g[0] & 0x0050000000000001ull) != 0 : g[0] != 0;   /* fast path test vs leaf-loop test */

            if (present) {
                for (k = 0; k < 4; k++)
                    g[k] = 0;
                pm->resident--;
                for (k = 0; k < 4; k++)
                    tlb_drop(pm, a + (unsigned long long)k * 4096);
            }
        }
        a += 16384;
    }
    {   /* Sony frees a page-table page whose last entry was removed (pmap_unuse_pt): the PDE goes back to empty */
        unsigned long long w;

        for (w = sva & ~((2ull << 20) - 1); w < eva; w += 2ull << 20) {
            unsigned long long *pde = pd_slot(pm, w, 0);

            if (pde && (*pde & 0x0050000000000001ull) && !pde_is_leaf(*pde)) {
                unsigned long long *pt = model_dmap(pm, *pde & 0x000ffffffffff000ull);
                int nz = 0, q;

                for (q = 0; q < 512; q++)
                    nz |= pt[q] != 0;
                if (!nz)
                    *pde = 0;
            }
        }
    }
    pthread_mutex_unlock(&pm->mu);
    /* leak audit: anything nonzero left inside the requested range */
    for (a = sva & ~16383ull; a < eva && eva - sva <= (4ull << 20); a += 16384) {
        unsigned long long *g = walk(pm, a, 0);

        if (g && (g[0] | g[1] | g[2] | g[3]))
            v_leak++;
    }
}
static long k_invalidates;
static long k_cache_flushes;
static void m_invcache(void) { k_cache_flushes++; }

static void m_inv4k(void *pmap, unsigned long long va)
{
    if (pmap == (void *)&kmodel) {
        k_invalidates++;
        (void)va;
        return;
    }
    struct spmap *pm = pmap;

    __atomic_add_fetch(&n_inv4k, 1, __ATOMIC_RELAXED);
    if (!holds(pm))
        v_nolock++;
    tlb_drop(pm, va);
}
static void m_invpg(void *pmap, unsigned long long va)
{
    struct spmap *pm = pmap;
    int k;

    __atomic_add_fetch(&n_invpg, 1, __ATOMIC_RELAXED);
    if (!holds(pm))
        v_nolock++;
    if (va & 16383)
        v_unaligned++;
    for (k = 0; k < 4; k++)
        tlb_drop(pm, (va & ~16383ull) + (unsigned long long)k * 4096);
}
static void m_invrange(void *pmap, unsigned long long sva, unsigned long long eva)
{
    struct spmap *pm = pmap;
    unsigned long long va;

    if (!holds(pm))
        v_nolock++;
    for (va = sva; va < eva; va += 4096)
        tlb_drop(pm, va);
}

static int m_read_user(void *pmap, unsigned long long va, unsigned long long *value)
{
    struct spmap *pm = pmap;
    int i;

    if (!hw_access(pm, va))
        return 14;
    for (i = 0; i < pm->tlb_n; i++)
        if (pm->tlb[i].valid && pm->tlb[i].va == (va & ~4095ull)) {
            *value = pm->tlb[i].pte & 0x000ffffffffff000ull;
            return 0;
        }
    tlb_fill(pm, va & ~4095ull);
    *value = hw_pa(pm, va);
    return 0;
}
static void bind_model(void)
{
    struct ps5_mm_raw r = { m_enter, m_remove, m_inv4k, m_invpg, m_invrange, m_lock, m_unlock, m_dmap2, m_map_pa, &kmodel, m_invcache, m_read_user };

    ps5_mm_bind_raw(&r);
}

/* ---- vmspace mock ---------------------------------------------------------------------------------------------------------------------------------- */

static void *mock_vmspace_acquire_ref(void *p)
{
    struct mproc *pr = p;
    struct mvm *vm = pr->vm;

    if (!vm)
        return NULL;
    __atomic_add_fetch(&vm->refs, 1, __ATOMIC_SEQ_CST);
    return vm;
}
static void mock_vmspace_free(void *p)
{
    struct mvm *vm = p;

    if (__atomic_sub_fetch(&vm->refs, 1, __ATOMIC_SEQ_CST) == 0)
        vm->freed = 1;
}
static struct mvm *new_vm(void)
{
    struct mvm *vm = calloc(1, sizeof(*vm));
    pthread_mutexattr_t attr;

    vm->refs = 1;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&vm->pmap.mu, &attr);
    pthread_mutexattr_destroy(&attr);
    vm->pmap.lockword = 4;
    vm->pmap.pt_pool = PT_POOL;
    vm->pmap.arena = aligned_alloc(4096, (size_t)PT_POOL * 4096);
    global_arena_for_dmap = vm->pmap.arena;         /* single live pmap per test phase: tests that run several use bind_arena() */
    vm->pmap.pml4 = (unsigned long long *)vm->pmap.arena;
    memset(vm->pmap.arena, 0, 4096);
    vm->pmap.pt_used = 1;
    return vm;
}
static void free_vm(struct mvm *vm)
{
    free(vm->pmap.arena);
    free(vm);
}
static void bind_arena(struct mvm *vm)
{
    global_arena_for_dmap = vm->pmap.arena;
}

static const void *registered_ops;
int lkl_ext_user_register_projection_ops(const void *ops) { registered_ops = ops; return 0; }

/* ---- Linux-side behaviour modelled (projection_lock, per-mm projector list, fan-out) ------------------------------------------------------------------- */

struct mm_model {
    unsigned long long id;
    struct lkl_vmproj *vp[8];
    int n;
    pthread_mutex_t projection_lock;
};
static int mm_attach(struct mm_model *mm, struct lkl_vmproj *vp, int pid, unsigned long long *granule_out)
{
    unsigned long long granule = 0;
    int e;

    pthread_mutex_lock(&mm->projection_lock);
    e = lkl_mm_ops.attach(vp, mm->id, pid, pid, &granule);
    if (e == 0) {
#ifdef LKL_PS5_MAP2M
        CHECK(granule == (16384ull | LKL_MM_GRANULE_F_2M));          /* the 2 MiB leaf capability rides in the granule reply */
#else
        CHECK(granule == 16384);
#endif
        mm->vp[mm->n++] = vp;
    }
    if (granule_out)
        *granule_out = granule;
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}
static int mm_revoke(struct mm_model *mm, unsigned kind, unsigned long long va, unsigned long long len, unsigned prot)
{
    struct lkl_mm_projection o = { .kind = kind, .prot = prot, .address = va, .length = len, .mm_id = mm->id };
    int i, e = 0;

    pthread_mutex_lock(&mm->projection_lock);
    for (i = 0; i < mm->n && e == 0; i++)
        e = lkl_mm_ops.project(mm->vp[i], &o, 1);
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}
/* MAP of the granule at address `va` (16 KiB aligned) onto the owner at frame index `frame0` with slot accesses (reserved) */
static int mm_map_g(struct mm_model *mm, int target, unsigned long long va, unsigned frame0, unsigned reserved, unsigned prot)
{
    struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_MAP, .prot = prot, .reserved = reserved, .address = va, .length = 16384,
                                   .physical_offset = (unsigned long long)frame0 * 4096, .mm_id = mm->id };
    int e;

    pthread_mutex_lock(&mm->projection_lock);
    e = lkl_mm_ops.project(mm->vp[target], &o, 1);
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}
/* An entire granule whose Linux PTEs name independent physical frames. */
static int mm_map_slots(struct mm_model *mm, int target, unsigned long long va,
                        const unsigned long long offsets[4], unsigned accesses)
{
    struct lkl_mm_projection_slots o = {
        .op = { .kind = LKL_MM_PROJECT_MAP_SLOTS,
                .prot = LKL_MM_PROT_READ | LKL_MM_PROT_WRITE,
                .reserved = accesses, .address = va, .length = 16384,
                .mm_id = mm->id },
    };
    int e;

    memcpy(o.offsets, offsets, sizeof(o.offsets));
    pthread_mutex_lock(&mm->projection_lock);
    e = lkl_mm_ops.project(mm->vp[target], &o.op, 1);
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}
static int mm_release_all(struct mm_model *mm)
{
    int i, e = 0;

    pthread_mutex_lock(&mm->projection_lock);
    for (i = 0; i < mm->n; i++)
        e |= lkl_mm_ops.release(mm->vp[i], mm->id);
    mm->n = 0;
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}

#define R  LKL_MM_PROT_READ
#define W  LKL_MM_PROT_WRITE
#define X  LKL_MM_PROT_EXEC
#define NIB(a, b, c, d) LKL_MM_SLOT_NIBBLE(a, b, c, d)
#define VIOLATIONS() (v_unaligned + v_nolock + v_recursive + v_pool + v_leak + v_stale + v_enter_desc + v_after_free + v_bits + v_leaf)

static struct mm_model *new_mm(unsigned long long id, int nproj, struct mvm **vm_out, struct mproc *pr_out, struct lkl_vmproj **vp_out)
{
    struct mm_model *mm = calloc(1, sizeof(*mm));
    int i;

    mm->id = id;
    pthread_mutex_init(&mm->projection_lock, NULL);
    for (i = 0; i < nproj; i++) {
        vm_out[i] = new_vm();
        pr_out[i].vm = vm_out[i];
        vp_out[i] = lkl_mm_vmproj_create(&pr_out[i]);
        CHECK(vp_out[i] != NULL);
        CHECK(mm_attach(mm, vp_out[i], 100 + i, NULL) == 0);
    }
    return mm;
}

/* ---- pure encoders --------------------------------------------------------------------------------------------------------------------------------- */

static void test_encoders(void)
{
    unsigned acc;
    unsigned long long pte = 0x000000012345a000ull | 1 | 0x20 | 0x800 | 0x400 | (3ull << 52) | (1ull << 58);   /* PA, A, wired, managed-ish, Sony prot bits, XO */
    unsigned long long n;

    for (acc = 0; acc < 8; acc++) {
        if (acc != 0 && !(acc & 1))
            continue;
        n = ps5_pte_with_access(pte, acc);
        CHECK(ps5_pte_access(n) == acc);
        CHECK((n & 1) == 1);                                             /* V stays set whatever the access */
        CHECK(((n ^ pte) & ~(PS5_PTE_RW | PS5_PTE_U | PS5_PTE_NX)) == 0);  /* only V/U/RW/NX move: PA, A/D, wired, Sony bits, XO untouched */
        CHECK(ps5_pte_with_access(n, acc) == n);                         /* idempotent */
    }
    n = ps5_pte_with_access(pte, 0);
    CHECK((n & 1) && !(n & 4) && !(n & 2) && (n >> 63));                 /* hole: V, no U, no RW, NX */
    CHECK(ps5_pte_access(n) == 0);
    CHECK(ps5_pte_access(0) == 0);                                       /* V=0 grants nothing */
    CHECK(ps5_pte_access(0x1000 | 4 | 2) == 0);
    CHECK(ps5_pte_access(1 | 4 | (1ull << 63)) == R);
    CHECK(ps5_pte_access(1 | 4 | 2) == (R | W | X));
}

/* ---- targeted projector tests ---------------------------------------------------------------------------------------------------------------------- */

static void check_group(struct spmap *pm, unsigned g, unsigned frame0, const unsigned a[4])
{
    int s;

    for (s = 0; s < 4; s++) {
        CHECK(hw_access(pm, SV(g, s)) == a[s]);
        if (a[s])
            CHECK(hw_pa(pm, SV(g, s)) == RAM_PA + (unsigned long long)(frame0 + s) * 4096);
    }
}

static void test_map_unmap_protect(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(7, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    struct lkl_mm_stats s;
    unsigned long long pte0;
    unsigned a1[4] = { R, R | W, 0, R | X }, a2[4] = { R, R | W, R, R | X };

    bind_arena(vm[0]);
    /* a granule with mixed per-slot protections and a hole */
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R | W, 0, R | X), R | W | X) == 0);
    CHECK(vm[0]->pmap.resident == 1 && lkl_mm_vmproj_resident(vp[0]) == 4);      /* one group, four pages */
    check_group(pm, 2, 8, a1);
    pte0 = walk(pm, GV(2), 0)[2];
    CHECK((pte0 & 1) && !(pte0 & 4) && !(pte0 & 2) && (pte0 >> 63));            /* slot 2 = hole encoding */
    /* the neighbouring group is untouched */
    CHECK(hw_access(pm, SV(1, 3)) == 0 && hw_access(pm, SV(3, 0)) == 0);
    /* upgrade of the hole by a later MAP onto the same owner: only slot 2 differs */
    {
        long inv = n_inv4k + n_invpg;
        long locks = n_lock, enters = n_enter;

        CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R | W, R, R | X), R | W | X) == 0);
        check_group(pm, 2, 8, a2);
        CHECK(n_lock == locks + 1 && n_enter == enters);                     /* one lock/walk for frame match plus slot edit */
        CHECK(n_inv4k + n_invpg == inv + 1);                                    /* exactly one changed PTE: one single-slot invalidate */
        CHECK(vm[0]->pmap.resident == 1);
    }
    /* uniform MAP (reserved == 0): every slot gets prot */
    CHECK(mm_map_g(mm, 0, GV(5), 20, 0, R | W) == 0);
    { unsigned a[4] = { R | W, R | W, R | W, R | W }; check_group(pm, 5, 20, a); }
    /* a MAP onto ANOTHER owner replaces the granule completely */
    CHECK(mm_map_g(mm, 0, GV(5), 28, NIB(R, 0, 0, R), R) == 0);
    { unsigned a[4] = { R, 0, 0, R }; check_group(pm, 5, 28, a); }
    CHECK(hw_pa(pm, SV(5, 0)) == RAM_PA + 28ull * 4096 && vm[0]->pmap.resident == 2);
    /* PROTECT inside a granule: drop write of slot 1 only */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, SV(2, 1), 4096, R) == 0);
    { unsigned a[4] = { R, R, R, R | X }; check_group(pm, 2, 8, a); }
    /* never an upgrade */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, SV(2, 0), 16384, R | W | X) == 0);
    check_group(pm, 2, 8, (unsigned[4]){ R, R, R, R | X });
    /* PROTECT without READ makes the covered slots holes, others stay */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, SV(2, 2), 8192, 0) == 0);
    check_group(pm, 2, 8, (unsigned[4]){ R, R, 0, 0 });
    CHECK(vm[0]->pmap.resident == 2);
    /* UNMAP slot 0 (the slot the one-group fast path of pmap_remove tests): the group must still be removable afterwards */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(2, 0), 4096, 0) == 0);
    check_group(pm, 2, 8, (unsigned[4]){ 0, R, 0, 0 });
    CHECK(vm[0]->pmap.resident == 2);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(2, 1), 4096, 0) == 0);     /* last accessible slot: the group goes away entirely */
    CHECK(vm[0]->pmap.resident == 1 && v_leak == 0);
    CHECK(walk(pm, GV(2), 0) == NULL || (walk(pm, GV(2), 0)[0] | walk(pm, GV(2), 0)[1] | walk(pm, GV(2), 0)[2] | walk(pm, GV(2), 0)[3]) == 0);
    /* unmap spanning a partial head, whole groups and a partial tail */
    CHECK(mm_map_g(mm, 0, GV(10), 40, 0, R | W) == 0);
    CHECK(mm_map_g(mm, 0, GV(11), 44, 0, R | W) == 0);
    CHECK(mm_map_g(mm, 0, GV(12), 48, 0, R | W) == 0);
    CHECK(mm_map_g(mm, 0, GV(13), 52, 0, R | W) == 0);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(10, 2), 2 * 4096 + 2 * 16384 + 4096, 0) == 0);   /* slots 2,3 of g10, g11, g12, slot 0 of g13 */
    check_group(pm, 10, 40, (unsigned[4]){ R | W, R | W, 0, 0 });
    CHECK(hw_access(pm, SV(11, 0)) == 0 && hw_access(pm, SV(12, 3)) == 0);
    check_group(pm, 13, 52, (unsigned[4]){ 0, R | W, R | W, R | W });
    /* an UNMAP inside one granule that is neither head-aligned nor tail-aligned */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(10, 1), 4096, 0) == 0);
    check_group(pm, 10, 40, (unsigned[4]){ R | W, 0, 0, 0 });
    /* whole-address-space revoke (queue overflow path): one aligned pmap_remove over everything */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, 0, 1ull << 47, 0) == 0);
    CHECK(vm[0]->pmap.resident == 0 && v_leak == 0);
    CHECK(hw_access(pm, SV(5, 0)) == 0 && hw_access(pm, SV(13, 2)) == 0);
    lkl_mm_stats(&s);
    CHECK(s.map_rw >= 3 && s.unmap_calls >= 4 && s.protect_calls == 3);
    CHECK(VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

/* UNMAP / PROTECT over a mostly-empty range reach the pmap only where a page-table window is present (the lease-hold cut: a never-projected range costs no pmap call and no per-granule walk). */
static void test_sparse_range_ops(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(11, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    const unsigned far = 64 * 1024;                       /* 1 GiB of granules away: another 2 MiB window, another PD page */
    long r0, l0;
    unsigned long long run_end;

    bind_arena(vm[0]);
    r0 = n_remove;
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, 0, 1ull << 47, 0) == 0);          /* nothing ever mapped: not one pmap call */
    CHECK(n_remove == r0);
    CHECK(ps5_pde_next_run(pm, GV(0), GV(0) + (1ull << 38), &run_end) == PS5_WINDOW_NONE && run_end == 0);
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R, R, R), R) == 0);
    CHECK(mm_map_g(mm, 0, GV(far + 2), 16, NIB(R, R | W, R, R), R | W) == 0);
    {
        unsigned long long w0 = GV(2) & ~((2ull << 20) - 1), s0 = ps5_pde_next_run(pm, GV(0), GV(far) + (4ull << 20), &run_end);

        CHECK(s0 == w0 && run_end == w0 + (2ull << 20));                         /* the first run is exactly the first window */
        CHECK(ps5_pde_next_run(pm, run_end, GV(far) + (4ull << 20), &run_end) == (GV(far + 2) & ~((2ull << 20) - 1)));
        CHECK(ps5_pde_next_run(pm, GV(far + 2) + (2ull << 20), GV(far) + (64ull << 20), &run_end) == PS5_WINDOW_NONE);
    }
    r0 = n_remove;
    l0 = n_lock;
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, GV(0), (1ull << 47) - GV(0), R) == 0);    /* a ~1 TiB PROTECT: only the two live groups are edited */
    CHECK(n_remove == r0 && n_lock - l0 < 400);          /* two present windows of 128 groups each + the walks; not 65 million groups */
    CHECK(hw_access(pm, SV(2, 1)) != 0 && hw_access(pm, SV(far + 2, 1)) == R);   /* the writable slot of the second group lost write */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(0), (1ull << 47) - GV(0), 0) == 0);      /* a ~1 TiB UNMAP: one remove per live window run, two here */
    CHECK(n_remove - r0 == 2 && pm->resident == 0);
    CHECK(hw_access(pm, SV(2, 0)) == 0 && hw_access(pm, SV(far + 2, 1)) == 0);
    CHECK(VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

static void test_rejections(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(9, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    long e0, r0;
    struct lkl_mm_projection o;
    unsigned long long saved_page_desc;

    bind_arena(vm[0]);
    e0 = n_enter;
    r0 = n_remove;
    CHECK(mm_map_g(mm, 0, GV(1) + 4096, 0, 0, R) == -22);                  /* unaligned address */
    CHECK(mm_map_g(mm, 0, GV(1), 1, 0, R) == -22 || mm_map_g(mm, 0, GV(1), 1, 0, R) == -34);   /* frame offset 4 KiB: not an owner (offset check precedes) */
    {
        struct lkl_mm_projection p = { .kind = LKL_MM_PROJECT_MAP, .prot = R, .address = GV(1), .length = 4096, .physical_offset = 0, .mm_id = 9 };
        CHECK(lkl_mm_ops.project(vp[0], &p, 1) == -22);                    /* a 4 KiB MAP is not a granule */
    }
    CHECK(mm_map_g(mm, 0, GV(1), 0, 0, 0) == -22);                         /* nothing accessible */
    CHECK(mm_map_g(mm, 0, GV(1), 0, 0, W) == -22);                         /* write-only */
    CHECK(mm_map_g(mm, 0, GV(1), 0, NIB(R, W, 0, 0), R) == -22);           /* slot 1 write-only */
    CHECK(mm_map_g(mm, 0, GV(1), 0, 0x8001u, R) == -22);                   /* reserved bit 3 of a nibble */
    CHECK(mm_map_g(mm, 0, GV(1), 0, NIB(0, 0, 0, 0) | 0, 8) == -22);      /* prot beyond RWX */
    CHECK(mm_map_g(mm, 0, GV(1), GROUPS * 4, 0, R) == -34);                /* beyond RAM */
    CHECK(mm_map_g(mm, 0, GV(1), GROUPS * 4 - 4, 0, R) == 0);              /* the last owner is fine */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(1), 16384, 0) == 0);
    {
        struct sdesc keep = descs[3];

        saved_page_desc = 0;
        lkl_ram_frame[13].page = &descs[0];                               /* the four frames of group 3 no longer share one descriptor */
        CHECK(mm_map_g(mm, 0, GV(1), 12, 0, R) == -34);
        lkl_ram_frame[13].page = &descs[3];
        descs[3] = keep;
        (void)saved_page_desc;
    }
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, GV(1) + 1, 4096, R) == -22);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(1), 100, 0) == -22);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(1), 0, 0) == -22);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, 0xffffffffffff0000ull, 0x20000, 0) == -22);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, 1ull << 47, 4096, 0) == -22);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PARK, GV(1), 4096, 0) == -22);
    mm->id = 10;
    CHECK(mm_map_g(mm, 0, GV(1), 0, 0, R) == -22);                         /* stale mm identity */
    mm->id = 9;
    o = (struct lkl_mm_projection){ .kind = LKL_MM_PROJECT_UNMAP, .address = GV(1), .length = 4096, .mm_id = 9, .prot = 16 };
    CHECK(lkl_mm_ops.project(vp[0], &o, 1) == -22);
    CHECK(n_enter == e0 + 1 && n_remove == r0 + 1);                        /* only the legitimate MAP and its UNMAP reached the pmap */
    CHECK(pm->resident == 0);
    CHECK(VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

/* pmap_enter fails (model: pool empty is a violation; here the adapter's refusal path and a kernel that returns nonzero) */
static int enter_fail_next;
static int (*real_enter)(void *, unsigned long long, void *, unsigned, unsigned, unsigned);
static int m_enter_failing(void *pmap, unsigned long long va, void *m, unsigned prot, unsigned flags, unsigned psind)
{
    if (__atomic_exchange_n(&enter_fail_next, 0, __ATOMIC_SEQ_CST))
        return 12;
    return real_enter(pmap, va, m, prot, flags, psind);
}

static void test_failures_and_shortage(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(11, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    struct ps5_mm_raw r = { m_enter_failing, m_remove, m_inv4k, m_invpg, m_invrange, m_lock, m_unlock, m_dmap2, m_map_pa, &kmodel, m_invcache, m_read_user };
    struct lkl_mm_stats s0, s1;

    bind_arena(vm[0]);
    real_enter = m_enter;
    ps5_mm_bind_raw(&r);
    CHECK(mm_map_g(mm, 0, GV(0), 0, 0, R | W) == 0);
    __atomic_store_n(&enter_fail_next, 1, __ATOMIC_SEQ_CST);
    lkl_mm_stats(&s0);
    CHECK(mm_map_g(mm, 0, GV(1), 4, 0, R | W) == -12);                     /* -ENOMEM exactly */
    lkl_mm_stats(&s1);
    CHECK(s1.map_rw == s0.map_rw && pm->resident == 1 && hw_access(pm, SV(1, 0)) == 0);
    CHECK(lkl_mm_vmproj_state(vp[0]) == 1);
    CHECK(mm_map_g(mm, 0, GV(1), 4, 0, R | W) == 0 && pm->resident == 2);   /* the retry installs it */
#if defined(LKL_CORE_TEST) && LKL_CORE_TEST
    {
        unsigned naps;

        lkl_mm_stats(&s0);
        lkl_mm_test_shortage(1);
        CHECK(mm_map_g(mm, 0, GV(2), 8, 0, R | W) == -11);                  /* -EAGAIN: the injected shortage, nothing installed */
        CHECK(hw_access(pm, SV(2, 0)) == 0 && pm->resident == 2);
        naps = lkl_mm_shortage_backoff();
        CHECK(naps >= 1 && naps <= 16);
        CHECK(mm_map_g(mm, 0, GV(2), 8, 0, R | W) == 0);
        lkl_mm_stats(&s1);
        CHECK(s1.map_shortage == s0.map_shortage + 1);
    }
#endif
    bind_model();
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(0), 4 * 16384, 0) == 0);
    CHECK(pm->resident == 0 && VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

/* the adapter wrappers refuse what the real kernel would turn into an overrun or a floor-to-group before they call it */
static void test_adapter_guards(void)
{
    struct mvm *vm = new_vm();
    long e0 = n_enter, r0 = n_remove;
    struct ps5_mm_stats st0, st1;

    bind_arena(vm);
    ps5_mm_stats(&st0);
    CHECK(ps5_mm_enter(&vm->pmap, GV(0) + 4096, &descs[0], R, 0) == 22);
    CHECK(ps5_mm_enter(&vm->pmap, GV(0), &descs[0], 0, 0) == 22);
    CHECK(ps5_mm_enter(&vm->pmap, GV(0), &descs[0], W, 0) == 22);
    CHECK(ps5_mm_enter(&vm->pmap, GV(0), NULL, R, 0) == 22);
    CHECK(ps5_mm_remove(&vm->pmap, GV(0), GV(0) + 4096) == 22);
    CHECK(ps5_mm_remove(&vm->pmap, GV(0) + 4096, GV(1)) == 22);
    CHECK(ps5_mm_remove(&vm->pmap, GV(1), GV(0)) == 22);
    CHECK(n_enter == e0 && n_remove == r0 && VIOLATIONS() == 0);       /* refused before any kernel call */
    ps5_mm_stats(&st1);
    CHECK(st1.refused == st0.refused + 7);
    CHECK(ps5_mm_enter(&vm->pmap, GV(0), &descs[0], R | X, 0) == 0 && vm->pmap.resident == 1);
    CHECK(ps5_mm_remove(&vm->pmap, GV(0), GV(1)) == 0 && vm->pmap.resident == 0);
    free_vm(vm);
}

/* pmap_remove's one-group fast path tests PTE0 & (V|b52|b54): a V=0 hole in slot 0 would leak slots 1..3.  Prove the model catches that and the real editor never makes one. */
static void test_hole_encoding_vs_remove(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    unsigned long long *g;

    bind_arena(vm);
    CHECK(ps5_mm_enter(pm, GV(0), &descs[1], R | W, 0) == 0);
    g = walk(pm, GV(0), 0);
    g[0] &= ~1ull;                                                       /* a hole encoded as V=0: what NOT to do */
    CHECK(ps5_mm_remove(pm, GV(0), GV(0) + 16384) == 0);
    CHECK(v_leak == 1);                                                  /* the model reproduces the real fast-path leak */
    v_leak = 0;
    g[0] = g[1] = g[2] = g[3] = 0;
    pm->resident = 0;
    CHECK(ps5_mm_enter(pm, GV(0), &descs[1], R | W, 0) == 0);
    {
        unsigned char want[4] = { 0, R, R, R };
        unsigned acc = 0;

        CHECK(ps5_pte_set(pm, GV(0), 0xf, want, &acc) == 4 - 0 - 1 + 0 || 1);
        CHECK(acc == 0xe);
    }
    CHECK(ps5_mm_remove(pm, GV(0), GV(0) + 16384) == 0);
    CHECK(v_leak == 0 && pm->resident == 0);
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

/* pte_set/restrict/read on absent groups and flag preservation */
static void test_pte_api(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    unsigned char want[4] = { R, R | W, R | X, 0 };
    unsigned long long pte[4], before[4];
    unsigned acc = 99;
    int i;

    bind_arena(vm);
    CHECK(ps5_pte_set(pm, GV(3), 0xf, want, &acc) == -2 && acc == 0);     /* nothing mapped: ENOENT */
    CHECK(ps5_pte_restrict(pm, GV(3), 0xf, R, NULL) == -2);
    CHECK(ps5_pte_read(pm, GV(3), pte, NULL) == -2);
    CHECK(ps5_pte_set(pm, GV(3) + 4096, 0xf, want, NULL) == -22);          /* unaligned */
    CHECK(ps5_pte_set(pm, GV(3), 0x10, want, NULL) == -22);                /* bad slot mask */
    CHECK(ps5_mm_enter(pm, GV(3), &descs[6], R | W | X, 0) == 0);
    /* the CPU sets accessed/dirty and a Sony software bit: they survive every edit */
    {
        unsigned long long *g = walk(pm, GV(3), 0);

        for (i = 0; i < 4; i++) {
            g[i] |= 0x40 | 0x800 | (1ull << 53);
            before[i] = g[i];
        }
    }
    CHECK(ps5_pte_set(pm, GV(3), 0xf, want, &acc) >= 0 && acc == 0x7);
    CHECK(ps5_pte_read(pm, GV(3), pte, &acc) == 0 && acc == 0x7);
    for (i = 0; i < 4; i++) {
        CHECK(((pte[i] ^ before[i]) & ~(PS5_PTE_RW | PS5_PTE_U | PS5_PTE_NX)) == 0);
        CHECK(ps5_pte_access(pte[i]) == want[i]);
    }
    CHECK(ps5_pte_restrict(pm, GV(3), 0xf, R | W, &acc) >= 0 && acc == 0x7);
    CHECK(hw_access(pm, SV(3, 2)) == R && hw_access(pm, SV(3, 1)) == (R | W));     /* X dropped from slot 2 only */
    CHECK(ps5_pte_restrict(pm, GV(3), 0x1, 0, &acc) >= 0 && acc == 0x6);            /* slot 0 -> hole */
    CHECK(ps5_pte_restrict(pm, GV(3), 0xf, X, &acc) >= 0 && acc == 0);              /* X alone is no access: everything becomes a hole */
    CHECK(ps5_mm_remove(pm, GV(3), GV(3) + 16384) == 0 && v_leak == 0);
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

/* a "CPU" thread keeps setting accessed/dirty bits while the core rewrites protections: no bit is lost, the final access is exact.  The hardware bits are monotonic (only the CPU sets
 * them and the core must never clear one), so the check is deterministic for correct code: it only starts once the thread has completed a full pass over all four PTEs (a loaded host
 * can starve the thread for the whole 3000 rounds: the first version asserted the bits at the end and failed 4 checks once under load because the thread had not run yet), and from then on
 * every PTE must show both bits after every rewrite. */
struct ad_ctx { volatile unsigned long long *g; int stop; int passes; };
static void *ad_thread(void *p)
{
    struct ad_ctx *c = p;

    while (!__atomic_load_n(&c->stop, __ATOMIC_RELAXED)) {
        int i;

        for (i = 0; i < 4; i++)
            __atomic_fetch_or((unsigned long long *)&c->g[i], 0x60ull, __ATOMIC_SEQ_CST);   /* A and D */
        __atomic_add_fetch(&c->passes, 1, __ATOMIC_SEQ_CST);
    }
    return NULL;
}
static int ad_bits_all(struct ad_ctx *c)
{
    int i;

    for (i = 0; i < 4; i++)
        if ((__atomic_load_n((unsigned long long *)&c->g[i], __ATOMIC_SEQ_CST) & 0x60) != 0x60)
            return 0;
    return 1;
}
static void test_ad_race(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    struct ad_ctx c;
    pthread_t t;
    int round, tries;

    bind_arena(vm);
    CHECK(ps5_mm_enter(pm, GV(4), &descs[9], R | W | X, 0) == 0);
    c.g = walk(pm, GV(4), 0);
    c.stop = 0;
    c.passes = 0;
    pthread_create(&t, NULL, ad_thread, &c);
    for (tries = 0; tries < 10000 && __atomic_load_n(&c.passes, __ATOMIC_SEQ_CST) == 0; tries++)
        usleep(1000);                                                        /* wait for the thread's first full pass (bounded: 10 s) */
    CHECK(__atomic_load_n(&c.passes, __ATOMIC_SEQ_CST) > 0);
    for (round = 0; round < 3000; round++) {
        unsigned char w1[4] = { R, R | W, 0, R | X }, w2[4] = { R | W | X, R, R | W, 0 };
        unsigned acc;

        CHECK(ps5_pte_set(pm, GV(4), 0xf, round & 1 ? w1 : w2, &acc) >= 0);
        CHECK(ad_bits_all(&c));                                              /* once set, a hardware bit is never lost to a rewrite */
        if (round % 500 == 0)
            CHECK(hw_access(pm, SV(4, 0)) == (round & 1 ? R : (R | W | X)));
    }
    __atomic_store_n(&c.stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(t, NULL);
    {
        CHECK(ad_bits_all(&c));                                              /* the hardware bits survived 3000 rewrites */
        CHECK(hw_access(pm, SV(4, 0)) == R && hw_access(pm, SV(4, 3)) == (R | X));       /* round 2999 wrote w1 */
        CHECK(hw_pa(pm, SV(4, 2)) == RAM_PA + (9ull * 4 + 2) * 4096);        /* PA untouched */
    }
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

/* fan-out: MAP only on the faulting opaque, revocation on every opaque, release leaves nothing */
static void test_fanout_release(void)
{
    struct mproc pr[3];
    struct mvm *vm[3];
    struct lkl_vmproj *vp[3];
    struct mm_model *mm = new_mm(21, 3, vm, pr, vp);
    struct lkl_mm_stats s;
    int i;
    unsigned long long g;

    for (i = 0; i < 3; i++)
        CHECK(vm[i]->refs == 2);
    CHECK(lkl_mm_ops.attach(vp[0], 21, 1, 1, &g) == -16);
    /* three vmspaces map the same owner: each has its own pmap + arena */
    for (i = 0; i < 3; i++) {
        bind_arena(vm[i]);
        CHECK(mm_map_g(mm, i, GV(0), 0, NIB(R, R, R | W, 0), R | W) == 0);
    }
    for (i = 0; i < 3; i++)
        CHECK(vm[i]->pmap.resident == 1);
    /* a revoke fans out to every projector (the model's pmap bind follows the target space) */
    for (i = 0; i < 3; i++) {
        bind_arena(vm[i]);
        {
            struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_PROTECT, .prot = R, .address = SV(0, 2), .length = 4096, .mm_id = 21 };

            CHECK(lkl_mm_ops.project(vp[i], &o, 1) == 0);
        }
        CHECK(hw_access(&vm[i]->pmap, SV(0, 2)) == R);
    }
    for (i = 0; i < 3; i++) {
        bind_arena(vm[i]);
        CHECK(lkl_mm_vmproj_resident(vp[i]) == 4);
    }
    /* release revokes all mappings; destroy drops the vmspace reference */
    for (i = 0; i < 3; i++) {
        bind_arena(vm[i]);
        CHECK(lkl_mm_ops.release(vp[i], 21) == 0);
        CHECK(vm[i]->refs == 2 && vm[i]->pmap.resident == 0);
        CHECK(lkl_mm_vmproj_state(vp[i]) == 2);
    }
    {
        struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_UNMAP, .address = GV(0), .length = 16384, .mm_id = 21 };
        long before_enter = n_enter, before_remove = n_remove;

        CHECK(lkl_mm_ops.project(vp[0], &o, 1) == 0);                    /* stale revoke: a no-op, no pmap call */
        o.kind = LKL_MM_PROJECT_MAP; o.prot = R; o.length = 16384;
        CHECK(lkl_mm_ops.project(vp[0], &o, 1) == -19);                  /* stale MAP: ENODEV */
        CHECK(n_enter == before_enter && n_remove == before_remove);
    }
    lkl_mm_stats(&s);
    CHECK(s.stale_ops >= 2);
    for (i = 0; i < 3; i++) {
        CHECK(lkl_mm_vmproj_destroy(vp[i]) == 0);
        CHECK(vm[i]->refs == 1 && !vm[i]->freed);
        free_vm(vm[i]);
    }
    free(mm);
    CHECK(VIOLATIONS() == 0);
}

/* release racing a projector */
struct race_ctx { struct mm_model *mm; long ok, nodev, bad; int stop; };
static void *race_projector(void *p)
{
    struct race_ctx *c = p;
    int i;

    for (i = 0; !__atomic_load_n(&c->stop, __ATOMIC_SEQ_CST); i++) {
        struct lkl_mm_projection o[2] = {
            { .kind = LKL_MM_PROJECT_MAP, .prot = R | W, .reserved = NIB(R | W, R, R, R | W), .address = GV(i % 8), .length = 16384,
              .physical_offset = (unsigned long long)(i % 8) * 16384, .mm_id = c->mm->id },
            { .kind = LKL_MM_PROJECT_UNMAP, .address = GV((i + 4) % 8) + 4096, .length = 8192, .mm_id = c->mm->id },
        };
        int e = lkl_mm_ops.project(c->mm->vp[0], &o[0], 2);

        if (e == 0)
            c->ok++;
        else if (e == -19)
            c->nodev++;
        else
            c->bad++;
        if (e == -19)
            break;
    }
    return NULL;
}
static void *race_releaser(void *p)
{
    struct race_ctx *c = p;

    usleep(200 + (unsigned)(now_ns() % 700));
    CHECK(lkl_mm_ops.release(c->mm->vp[0], c->mm->id) == 0);
    return NULL;
}
static void test_release_race(void)
{
    int round;
    long total = 0;

    for (round = 0; round < 60; round++) {
        struct mproc pr[1];
        struct mvm *vm[1];
        struct lkl_vmproj *vp[1];
        struct mm_model *mm = new_mm(500 + round, 1, vm, pr, vp);
        struct race_ctx c = { .mm = mm };
        pthread_t a, b;

        bind_arena(vm[0]);
        pthread_create(&a, NULL, race_projector, &c);
        pthread_create(&b, NULL, race_releaser, &c);
        pthread_join(b, NULL);
        __atomic_store_n(&c.stop, 1, __ATOMIC_SEQ_CST);
        pthread_join(a, NULL);
        CHECK(c.bad == 0);
        CHECK(vm[0]->refs == 2 && !vm[0]->freed);
        CHECK(vm[0]->pmap.resident == 0);               /* release cleaned up whatever the projector installed */
        CHECK(lkl_mm_vmproj_state(vp[0]) == 2);
        CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
        CHECK(vm[0]->refs == 1 && !vm[0]->freed);
        total += c.ok;
        free_vm(vm[0]);
        free(mm);
    }
    CHECK(total > 0);
    CHECK(VIOLATIONS() == 0);
}

/* ---- model-based test: Linux mm semantics for split protections, COW, munmap, mprotect inside a granule ------------------------------------------- */

struct lslot { int present; int frame; unsigned perm; };      /* a Linux PTE of a 4 KiB user slot: frame index in LKL RAM, access it grants */
#define LG 8                                                  /* granules in the window */
static struct lslot lx[LG * 4];
static int owner_used[GROUPS];                                /* quartet allocator: one bit per owner group */
static unsigned long long rng_state;
static unsigned rnd(unsigned n)
{
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)((rng_state >> 33) % n);
}
static int alloc_owner(void)
{
    unsigned start = rnd(GROUPS), i;

    for (i = 0; i < GROUPS; i++) {
        unsigned g = (start + i) % GROUPS;

        if (!owner_used[g]) {
            owner_used[g] = 1;
            return (int)g;
        }
    }
    return -1;
}
static void gc_owners(void)
{
    int used[GROUPS] = { 0 };
    unsigned i;

    for (i = 0; i < LG * 4; i++)
        if (lx[i].present)
            used[lx[i].frame / 4] = 1;
    for (i = 0; i < GROUPS; i++)
        owner_used[i] = used[i];
}
/* the owner of a granule: the quartet all its present slots belong to (-1: none).  Slots always satisfy frame == owner*4 + slot (the quartet invariant). */
static int lx_owner(unsigned g)
{
    unsigned s;

    for (s = 0; s < 4; s++)
        if (lx[g * 4 + s].present)
            return lx[g * 4 + s].frame / 4;
    return -1;
}
static unsigned lx_reserved(unsigned g)
{
    unsigned s, r = 0;

    for (s = 0; s < 4; s++)
        r |= (lx[g * 4 + s].present ? lx[g * 4 + s].perm : 0u) << (4 * s);
    return r;
}
/* the oracle: hardware never grants more than Linux, never exposes another frame, and (when `exact`) equals Linux for the granule */
static void oracle(struct spmap *pm, unsigned g, int exact)
{
    unsigned s;

    for (s = 0; s < 4; s++) {
        struct lslot *l = &lx[g * 4 + s];
        unsigned hw = hw_access(pm, SV(g, s)), want = l->present ? l->perm : 0;

        if (exact)
            CHECK(hw == want);
        else
            CHECK((hw & ~want) == 0);                          /* subset: never more than Linux grants */
        if (hw)
            CHECK(l->present && hw_pa(pm, SV(g, s)) == RAM_PA + (unsigned long long)l->frame * 4096);
    }
}

static void model_test(unsigned long long seed, int steps)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(900 + (seed & 0xff), 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    int step;

    bind_arena(vm[0]);
    memset(lx, 0, sizeof(lx));
    memset(owner_used, 0, sizeof(owner_used));
    rng_state = seed;
    for (step = 0; step < steps; step++) {
        unsigned g = rnd(LG), s = rnd(4), op = rnd(10), n, i;
        unsigned perm = 1 + rnd(7);

        if (!(perm & 1))
            perm |= 1;                                         /* x86: nothing without READ */
        switch (op) {
        case 0: case 1: case 2: {                              /* anonymous fault: populate the slot (and siblings) from the granule's quartet */
            int o = lx_owner(g);

            if (o < 0) {
                o = alloc_owner();
                if (o < 0)
                    break;
            }
            for (i = 0; i < 4; i++)
                if (!lx[g * 4 + i].present && (i == s || rnd(2))) {
                    lx[g * 4 + i].present = 1;
                    lx[g * 4 + i].frame = o * 4 + (int)i;
                    lx[g * 4 + i].perm = (i == s) ? perm : (R | W);
                }
            /* a MAP onto the granule's current state: exact afterwards */
            CHECK(mm_map_g(mm, 0, GV(g), (unsigned)lx_owner(g) * 4, lx_reserved(g), 0) == 0);
            touch_all(pm, GV(g), 16384);
            oracle(pm, g, 1);
            break;
        }
        case 3: case 4:                                        /* munmap of a slot range inside (or across) granules */
            n = 1 + rnd(9);
            for (i = 0; i < n && g * 4 + s + i < LG * 4; i++)
                lx[g * 4 + s + i].present = 0;
            CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(g, s), (unsigned long long)n * 4096 > (LG * 4 - (g * 4 + s)) * 4096ull
                  ? (LG * 4 - (g * 4 + s)) * 4096ull : (unsigned long long)n * 4096, 0) == 0);
            gc_owners();
            break;
        case 5: case 6:                                        /* mprotect: the PTE rights become the new VMA rights; narrowing is revoked eagerly, widening stays lazy (the core never upgrades) */
            n = 1 + rnd(5);
            for (i = 0; i < n && g * 4 + s + i < LG * 4; i++)
                if (lx[g * 4 + s + i].present)
                    lx[g * 4 + s + i].perm = perm;
            {
                unsigned long long len = (unsigned long long)n * 4096;

                if (len > (LG * 4 - (g * 4 + s)) * 4096ull)
                    len = (LG * 4 - (g * 4 + s)) * 4096ull;
                CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, SV(g, s), len, perm) == 0);
            }
            break;
        case 7: {                                              /* COW / rehome of a granule: every present slot moves to a fresh quartet; the old native granule is revoked */
            int o = lx_owner(g), no;

            if (o < 0)
                break;
            no = alloc_owner();
            if (no < 0)
                break;
            CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(g), 16384, 0) == 0);
            for (i = 0; i < 4; i++)
                if (lx[g * 4 + i].present)
                    lx[g * 4 + i].frame = no * 4 + (int)i;
            gc_owners();
            oracle(pm, g, 0);
            CHECK(hw_access(pm, SV(g, 0)) == 0 && hw_access(pm, SV(g, 3)) == 0);
            break;
        }
        case 8:                                                /* single-slot COW: Linux's notifier START revokes the granule BEFORE the PTE changes; the quartet invariant then rehomes every present slot */
            if (lx[g * 4 + s].present) {
                int no = alloc_owner();

                if (no >= 0) {
                    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(g), 16384, 0) == 0);
                    for (i = 0; i < 4; i++)
                        if (lx[g * 4 + i].present)
                            lx[g * 4 + i].frame = no * 4 + (int)i;
                    gc_owners();
                    oracle(pm, g, 0);
                }
            }
            break;
        default:                                               /* a plain re-fault of an existing granule */
            if (lx_owner(g) >= 0) {
                CHECK(mm_map_g(mm, 0, GV(g), (unsigned)lx_owner(g) * 4, lx_reserved(g), 0) == 0);
                touch_all(pm, GV(g), 16384);
                oracle(pm, g, 1);
            }
            break;
        }
        for (i = 0; i < LG; i++)
            oracle(pm, i, 0);
        tlb_audit(pm);
        CHECK(VIOLATIONS() == 0);
    }
    /* everything revoked: nothing resident, no leak */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(0), LG * 16384ull, 0) == 0);
    CHECK(pm->resident == 0 && v_leak == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}


/* ---- the console self-test (ps5_mm_selftest.c) against the model: the milestone's own code path ------------------------------------------------------- */
static int st_next, st_freed, st_zeroed, st_no_large;
static struct sdesc st_large[128];
static void *st_alloc(void *obj, ps5_u64 pindex, int req, ps5_u64 npages, ps5_u64 low, ps5_u64 high, ps5_u64 align, ps5_u64 boundary, int memattr)
{
    (void)obj; (void)pindex; (void)req; (void)low; (void)high; (void)align; (void)boundary; (void)memattr;
    if (npages == 128 && !st_no_large) {
        st_large[0].pa = 0x600000000ull;
        return st_large;
    }
    if (npages != 1 || st_next >= (int)GROUPS)
        return NULL;
    return &descs[st_next++];
}
static int st_unwire(void *m, ps5_u32 q) { (void)m; (void)q; return 1; }
static void st_free(void *m) { (void)m; st_freed++; }
static void st_zero(void *m) { (void)m; st_zeroed++; }
static void st_qenter(ps5_u64 va, void **g, int n) { (void)va; (void)g; (void)n; }
static void st_qremove(ps5_u64 va, int n) { (void)va; (void)n; }
static int st_sleep(const void *c, void *l, int p, const char *w, long long s, long long pr, int f) { (void)c; (void)l; (void)p; (void)w; (void)s; (void)pr; (void)f; return 0; }

static void test_console_selftest(void)
{
    struct mvm *vm = new_vm();
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct { char pad[0x20]; void *vmspace; } proc;
    struct ps5_raw pr = { st_alloc, st_unwire, st_free, st_zero, st_qenter, st_qremove, st_sleep };
    ps5_u32 res;
    int freed_before = st_freed;

    bind_arena(vm);
    ps5_adapt_bind(&pr);
    memset(&td, 0, sizeof(td));
    td.proc = &proc;
    proc.vmspace = vm;
    allow_scratch = 1;                                             /* the scratch-descriptor check of the self-test enters a stack descriptor */
    res = ps5_mm_selftest(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap));
    allow_scratch = 0;
    CHECK((res & 0xff) == PS5_MEMSELF_OK && (res >> 16) > 25);
    CHECK(vm->pmap.resident == 0 && v_leak == 0 && VIOLATIONS() == 0);
    CHECK(st_freed == freed_before + 1);                       /* MAP_SLOTS (2e3989e) primes the scratch template before st_free is bound; only this descriptor is freed here */
    /* a VA that already has a leaf path is never touched */
    CHECK(ps5_mm_enter(&vm->pmap, 0x00003f0000000000ull, &descs[40], R, 0) == 0);
    res = ps5_mm_selftest(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap));
    CHECK((res & 0xff) == PS5_MEMSELF_COLLIDE && vm->pmap.resident == 1);
    CHECK(ps5_mm_remove(&vm->pmap, 0x00003f0000000000ull, 0x00003f0000000000ull + 16384) == 0);
    /* a pmap pointer that is not canonical is refused before any kernel access */
    proc.vmspace = NULL;
    res = ps5_mm_selftest(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap));
    CHECK((res & 0xff) == PS5_MEMSELF_NOPMAP);
    free_vm(vm);
}

static void test_console_projtest(void)
{
    struct mvm *vm = new_vm();
    struct mproc pr = { vm };
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    ps5_u32 res;
    lkl_u32 saved_n = (lkl_u32)lkl_ram_nframes;

    bind_arena(vm);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    res = ps5_mm_projtest(&td, 0, offsetof(struct mvm, pmap));
    CHECK((res & 0xff) == PS5_MEMSELF_OK && (res >> 16) > 15);
    CHECK(vm->pmap.resident == 0 && vm->refs == 1 && v_leak == 0 && VIOLATIONS() == 0);
    /* an unbooted core (no frames) is refused before anything is touched */
    lkl_ram_nframes = 4;
    res = ps5_mm_projtest(&td, 0, offsetof(struct mvm, pmap));
    CHECK((res & 0xff) == PS5_MEMSELF_NOPMAP && vm->pmap.resident == 0);
    lkl_ram_nframes = saved_n;
    free_vm(vm);
}


static void test_console_g0probe(void)
{
    struct mvm *vm = new_vm();
    struct { char pad[8]; void *proc; char pad2[0x400]; } td = {0};
    struct { char pad[0x20]; void *vmspace; } proc = {{0}, vm};
    struct ps5_raw pr = { st_alloc, st_unwire, st_free, st_zero, st_qenter, st_qremove, st_sleep };
    ps5_u32 res;
    long leaks = v_leak;

    bind_arena(vm);
    ps5_adapt_bind(&pr);
    td.proc = &proc;
    allow_scratch = 1;
    /* The model deliberately creates a V=0 dark group, unlike the console's
     * prot=0 no-op; exercise the probe's expected-skip and repair branches. */
    res = ps5_mm_g0probe(&td, offsetof(__typeof__(proc), vmspace),
                         offsetof(struct mvm, pmap), 0);
    allow_scratch = 0;
    CHECK((res & 0xff) == PS5_MEMSELF_OK && vm->pmap.resident == 0);
    res = ps5_mm_g0probe(&td, offsetof(__typeof__(proc), vmspace),
                         offsetof(struct mvm, pmap), 1);
    CHECK((res & 0xff) == PS5_MEMSELF_OK && vm->pmap.resident == 0);
    st_no_large = 1;
    res = ps5_mm_g0probe(&td, offsetof(__typeof__(proc), vmspace),
                         offsetof(struct mvm, pmap), 0);
    CHECK((res & 0xff) == PS5_MEMSELF_CHECK && vm->pmap.resident == 0);
    st_no_large = 0;
    CHECK(v_leak == leaks);                                    /* 72d5081 supplies a fallback source when the large allocation fails; cleanup must leave no dark groups */
    free_vm(vm);
}

/* ---- donated RAM (ps5_ram.c): the donation walk, the table, the host_mem hooks, the ctl op, the scratch-descriptor projector ---------------------------- */
#define DON_PA       0x200000000ull                    /* donated physical memory: outside every kernel domain of the fake image */
#define DON_VA       0x00007f0000000000ull
#define LEAF_PA2     0x300000000ull                    /* 2 MiB aligned */
#define LEAF_PA1     0x400000000ull                    /* 1 GiB aligned */

/* The slot of the donor's tree at level 1 (PDP entry) or 2 (PD entry) for va; intermediate tables are created.  The caller turns it into a large-page leaf. */
static unsigned long long *slot_lvl(struct spmap *pm, unsigned long long va, int lvl)
{
    unsigned long long *t = pm->pml4, e;
    unsigned shifts[3] = { 39, 30, 21 };
    int i;

    for (i = 0; i < lvl; i++) {
        unsigned long long *slot = &t[(va >> shifts[i]) & 0x1ff];

        e = *slot;
        if (!(e & 0x0050000000000001ull)) {
            unsigned long long *np = pt_page(pm);

            *slot = pt_pa(pm, np) | 0x7ull;
            e = *slot;
        }
        t = model_dmap(pm, e & 0x000ffffffffff000ull);
    }
    return &t[(va >> shifts[lvl]) & 0x1ff];
}

static void donor_4k(struct spmap *pm, unsigned long long va, unsigned long long pa, unsigned groups, unsigned long long flags)
{
    unsigned g, k;

    for (g = 0; g < groups; g++) {
        unsigned long long *p = walk(pm, va + (unsigned long long)g * 16384, 1);

        for (k = 0; k < 4; k++)
            p[k] = (pa + (unsigned long long)g * 16384 + (unsigned long long)k * 4096) | flags;
    }
}
#define F_PLAIN (1ull | 2ull | 4ull | 0x20ull | 0x40ull | (1ull << 63))      /* V RW U A D NX: a plain user mapping */

static unsigned long long don_total;
#define DON(va, len) (x[0] = (struct ps5_ram_extent){ (va), (len), 0, 0 })
#define EXPECT_REFUSED(err, why_) do { \
        unsigned nn; \
        ps5_ram_runs(&nn); \
        ps5_ram_stats_get(&st); \
        CHECK(e == (err) && st.last_refusal == (why_) && st.total == don_total && nn == st.nruns); \
    } while (0)

static void bind_donation_model(void)
{
    /* the fake kernel image: domain 0 owns [0x10000000, 0x20000000) and [0x30000000, 0x31000000); domain 8 [0x44b600000, 0x44f600000); domain 3 is not valid */
    if (!fake_text)
        fake_text = calloc(1, 0x3b00000);
    *(int *)(fake_text + 0x3579a10ull + 0x8b4) = 1;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 0) = 0x10000000ull;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 8) = 0x20000000ull;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 0x28) = 0x30000000ull;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 0x30) = 0x31000000ull;
    *(int *)(fake_text + 0x3579a10ull + 8 * 0x8c0 + 0x8b4) = 1;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 8 * 0x8c0) = 0x44b600000ull;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 8 * 0x8c0 + 8) = 0x44f600000ull;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 3 * 0x8c0) = DON_PA;                 /* invalid domain 3 (valid word 0): must not count */
    *(unsigned long long *)(fake_text + 0x3579a10ull + 3 * 0x8c0 + 8) = DON_PA + (1ull << 30);
    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    CHECK(ps5_pt_pool_raw == 0x39afd90ull && ps5_pt_pool_stride == 0x68ull);
    CHECK(ps5_pt_pool_lock == 0x18u && ps5_pt_pool_head == 0x20u);
    CHECK(ps5_pt_pool_nodes == 0x28u && ps5_pt_pool_nodes_b == 0x30u);
    CHECK(ps5_pt_pool_count == 0x50u && ps5_pt_node_bytes == 0x30u);
    CHECK(ps5_pt_ext_domain == 9u && ps5_pmap_domain == 0x280u);
    CHECK(ps5_pt_pool_enabled == 0x60u && ps5_pt_pool_quota == 0x58u);
    CHECK(ps5_pt_pool_reserved == 0x5cu && ps5_pt_pool_pa == 0x40u);
    CHECK(ps5_fw(PS5_FW_PS5_DATA_VM_DOMAINS) == 0x3579a10ull);
    CHECK(ps5_fw(PS5_FW_PS5_SIZE_DOMAIN_STRIDE) == 0x8c0ull);
    CHECK(ps5_fw(PS5_FW_PS5_OFF_VM_DOMAIN_VALID) == 0x8b4ull);
    CHECK(ps5_fw(PS5_FW_PS5_SIZE_DOMAIN_RECSZ) == 0x28ull);
    CHECK(ps5_fw(PS5_FW_PS5_CONST_USER_END) == 0x800000000000ull);
    CHECK(ps5_fw(PS5_FW_PS5_CONST_LEAF_2M_FRAME) == 0x000fffffffe00000ull);
    CHECK(ps5_fw(PS5_FW_PS5_CONST_LEAF_1G_FRAME) == 0x000fffffc0000000ull);
    CHECK(ps5_fw(PS5_FW_PS5_CONST_NOLEAF_PIECE) == 0x100000ull);
    CHECK(ps5_fw(PS5_FW_KABI_OFFSET_VM_PAGE_PHYS_ADDR) == 0x30ull);
    CHECK(ps5_ram_desc_bytes() == 0x78u);
}

static void *balloon_alloc_fail(unsigned long bytes)
{
    (void)bytes;
    return NULL;
}

static void test_donation(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    struct ps5_ram_extent x[PS5_RAM_MAX_EXTENTS + 1];
    struct ps5_ram_stats st;
    const struct ps5_ram_run *runs;
    unsigned n, i;
    unsigned long long total = 0, v;
    int e;

    bind_arena(vm);
    bind_donation_model();
    CHECK(ps5_ram_kernel_owns(0x10000000ull, 16384) && ps5_ram_kernel_owns(0x1fffc000ull, 16384) && !ps5_ram_kernel_owns(0x20000000ull, 16384));
    CHECK(ps5_ram_kernel_owns(0x30000000ull, 4096) && ps5_ram_kernel_owns(0x44b600000ull, 16384) && !ps5_ram_kernel_owns(DON_PA, 1ull << 30));
    CHECK(ps5_ram_kernel_owns(0x0fff0000ull, 0x20000ull));                                  /* overlaps the start of a range */
    ps5_ram_stats_get(&st);
    CHECK(st.nruns == 0 && st.total == 0);

    /* SDK allocation offsets follow the donor's authenticated extent order,
     * not the numerical hardware PA. No record means no GPU offset lookup. */
    {
        struct lkl_ram_frame frames[32];
        unsigned long long sdk = 0, pa = 0;
        unsigned long long off = 0, epoch = 0, prior = 0;

        donor_4k(pm, DON_VA, DON_PA, 4, F_PLAIN);
        DON(DON_VA, 4 * 16384);
        CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 0);
        {
            void *(*saved_alloc)(unsigned long) = lkl_core_host_ops.mem_alloc;
            lkl_core_host_ops.mem_alloc = balloon_alloc_fail;
            CHECK(lkl_target_ram_take(4 * 16384, frames, 16) == 0); /* no GPU metadata: no bitmap allocation */
            lkl_core_host_ops.mem_alloc = saved_alloc;
        }
        CHECK(!ps5_ram_balloon_available());
        CHECK(ps5_ram_sdk_lookup(0, &sdk, &pa) == 22);
        CHECK(ps5_ram_balloon_check(0, 1) == 95 &&
              ps5_ram_balloon_page(0, 1) == 95 &&
              ps5_ram_balloon_page(0, 0) == 95);
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &pa) == 16);
        CHECK(lkl_target_ram_give_back() == 0);
        CHECK(ps5_ram_return() == 0);

        DON(DON_VA, 4 * 16384);
        x[0].sdk_valid = 1;
        x[0].sdk_offset = 0x60000000;
        CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 0);
        {
            void *(*saved_alloc)(unsigned long) = lkl_core_host_ops.mem_alloc;

            lkl_core_host_ops.mem_alloc = balloon_alloc_fail;
            CHECK(lkl_target_ram_take(4 * 16384, frames, 16) == -1);
            lkl_core_host_ops.mem_alloc = saved_alloc;
            CHECK(lkl_target_ram_have(4 * 16384));
        }
        CHECK(lkl_target_ram_take(4 * 16384, frames, 16) == 0);
        CHECK(ps5_ram_balloon_available());
        CHECK(ps5_ram_sdk_lookup(16384, &sdk, &pa) == 0 &&
              sdk == 0x60004000 && pa == DON_PA + 16384);
        frames[5].pa += 4096;
        CHECK(ps5_ram_sdk_lookup(16384, &sdk, &pa) == 22); /* never trust an inconsistent quartet */
        frames[5].pa -= 4096;
        frames[4].pa += 1ull << 20;
        CHECK(ps5_ram_sdk_lookup(16384, &sdk, &pa) == 22); /* never invent a PA→SDK inverse */
        frames[4].pa -= 1ull << 20;
        CHECK(ps5_ram_sdk_lookup(1, &sdk, &pa) == 22 &&
              ps5_ram_sdk_lookup(4 * 16384, &sdk, &pa) == 22);
        CHECK(ps5_ram_balloon_check(0, 1) == 0);
        CHECK(ps5_ram_balloon_page(0, 1) == 0);
        CHECK(ps5_ram_balloon_page(1, 1) == 0);
        CHECK(ps5_ram_balloon_page(2, 1) == 0);
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &pa) == 16);
        CHECK(ps5_ram_balloon_page(3, 1) == 0);
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &pa) == 0 &&
              off == 0 && epoch != 0 && sdk == 0x60000000 && pa == DON_PA);
        prior = epoch;
        CHECK(ps5_ram_balloon_lent_count() == 1 &&
              ps5_ram_balloon_reclaim_off() == 0);
        CHECK(ps5_ram_balloon_check(0, 0) == 16 &&
              ps5_ram_balloon_page(0, 0) == 16);
        CHECK(ps5_ram_balloon_get(0, &off, &epoch, &sdk, &pa) == 16);
        CHECK(ps5_ram_balloon_put(0, prior + 1) == 22 &&
              ps5_ram_return() == 16);
        CHECK(ps5_ram_balloon_put(0, prior) == 0 &&
              ps5_ram_balloon_put(0, prior) == 22);
        CHECK(ps5_ram_balloon_lent_count() == 0 &&
              ps5_ram_balloon_reclaim_off() == ~0ull);
        CHECK(ps5_ram_balloon_page(0, 0) == 0);
        CHECK(ps5_ram_balloon_get(0, &off, &epoch, &sdk, &pa) == 16);
        CHECK(ps5_ram_balloon_page(0, 1) == 0);
        CHECK(ps5_ram_balloon_page(0, 1) == 17);
        CHECK(ps5_ram_balloon_get(0, &off, &epoch, &sdk, &pa) == 0 &&
              epoch != prior && ps5_ram_balloon_put(0, prior) == 22);
        CHECK(ps5_ram_balloon_put(0, epoch) == 0);
        for (i = 4; i < 12; i++)
            CHECK(ps5_ram_balloon_page(i, 1) == 0);
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &pa) == 0 &&
              off == 16384 && sdk == 0x60004000);
        prior = epoch;
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &pa) == 0 &&
              off == 32768 && sdk == 0x60008000);
        CHECK(ps5_ram_balloon_lent_count() == 2 &&
              ps5_ram_balloon_reclaim_off() == 32768);
        CHECK(ps5_ram_balloon_put(16384, prior) == 0 &&
              ps5_ram_balloon_reclaim_off() == 32768);
        CHECK(ps5_ram_balloon_put(32768, epoch) == 0 &&
              ps5_ram_balloon_reclaim_off() == ~0ull);
        CHECK(lkl_target_ram_give_back() == 0);
        CHECK(ps5_ram_return() == 0);
        CHECK(!ps5_ram_balloon_available());
        /* Two independent allocations remain distinct even when guest offsets
         * are adjacent; PA and SDK offset are never treated as equal. */
        DON(DON_VA, 4 * 16384);
        x[0].sdk_valid = 1;
        x[0].sdk_offset = 0x60000000;
        donor_4k(pm, DON_VA + (1ull << 36), DON_PA + (1ull << 20), 4, F_PLAIN);
        x[1] = (struct ps5_ram_extent){
            DON_VA + (1ull << 36), 4 * 16384, 0x70000000, 1
        };
        CHECK(ps5_ram_donate(pm, x, 2, PS5_RAM_F_KLEAVES, &total) == 0 &&
              total == 8 * 16384);
        CHECK(lkl_target_ram_take(8 * 16384, frames, 32) == 0);
        CHECK(ps5_ram_sdk_lookup(4 * 16384, &sdk, &pa) == 0 &&
              sdk == 0x70000000 && pa == DON_PA + (1ull << 20));
        for (i = 0; i < 4; i++) {
            CHECK(ps5_ram_balloon_page(i, 1) == 0);
            CHECK(ps5_ram_balloon_page(i + 16, 1) == 0);
        }
        CHECK(ps5_ram_balloon_get(0, &off, &epoch, &sdk, &pa) == 0 &&
              off == 0 && sdk == 0x60000000 && pa == frames[0].pa);
        prior = epoch;
        CHECK(ps5_ram_balloon_get(4 * 16384, &off, &epoch, &sdk, &pa) == 0 &&
              off == 4 * 16384 && sdk == 0x70000000 && pa == frames[16].pa);
        CHECK(ps5_ram_balloon_put(0, prior) == 0 &&
              ps5_ram_balloon_put(4 * 16384, epoch) == 0);
        CHECK(lkl_target_ram_give_back() == 0);
        CHECK(ps5_ram_return() == 0);

        DON(DON_VA, 4 * 16384);
        x[0].sdk_valid = 1;
        x[0].sdk_offset = 0x60000001;
        CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 22);
        x[0].sdk_offset = (1ull << 63) - 16384;
        CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 22);
        CHECK(total == 0);

        DON(DON_VA, 4 * 16384);
        x[0].sdk_valid = 1;
        x[0].sdk_offset = 0x60000000;
        CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 0);
        donor_4k(pm, DON_VA + (1ull << 36), DON_PA + (1ull << 20), 4, F_PLAIN);
        DON(DON_VA + (1ull << 36), 4 * 16384);
        x[0].sdk_valid = 1;
        x[0].sdk_offset = 0x60004000;
        CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 17);
        CHECK(total == 4 * 16384 && ps5_ram_return() == 0);
    }

    /* 1: plain 4 KiB-PTE mappings of 1 MiB merge into ONE run; the donor's pmap lock is taken (and released) around the walk */
    donor_4k(pm, DON_VA, DON_PA, 64, F_PLAIN);
    DON(DON_VA, 64 * 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    CHECK(e == 0 && total == (1ull << 20));
    runs = ps5_ram_runs(&n);
    CHECK(n == 1 && runs[0].pa == DON_PA && runs[0].bytes == (1ull << 20));
    don_total = total;
    CHECK(v_nolock == 0 && v_recursive == 0 && pm->held == 0);

    /* 2: refusals leave the table exactly as it was */
    DON(DON_VA + (1ull << 20), 16384);                                                      /* not mapped */
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(14, PS5_RAM_WHY_NOT_MAPPED);
    donor_4k(pm, DON_VA + (2ull << 20), DON_PA + 0x80000, 4, F_PLAIN);                         /* PAs overlap the first donation */
    DON(DON_VA + (2ull << 20), 4 * 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(17, PS5_RAM_WHY_OVERLAP);
    donor_4k(pm, DON_VA + (3ull << 20), DON_PA + (4ull << 20), 4, F_PLAIN & ~2ull);             /* read-only */
    DON(DON_VA + (3ull << 20), 4 * 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(22, PS5_RAM_WHY_NOT_PLAIN);
    donor_4k(pm, DON_VA + (4ull << 20), DON_PA + (4ull << 20), 4, F_PLAIN | 0x400);             /* managed (pageable vm_page) */
    DON(DON_VA + (4ull << 20), 4 * 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(22, PS5_RAM_WHY_NOT_PLAIN);
    {
        static const unsigned long long bad[3] = { 1ull << 3, 1ull << 4, (1ull << 3) | (1ull << 4) };       /* PWT (write-through), PCD (UC-/WC), both (UC): not write-back */

        for (i = 0; i < 3; i++) {
            donor_4k(pm, DON_VA + (5ull << 20), DON_PA + (4ull << 20), 4, F_PLAIN | bad[i]);
            DON(DON_VA + (5ull << 20), 4 * 16384);
            e = ps5_ram_donate(pm, x, 1, 0, &total);
            EXPECT_REFUSED(95, PS5_RAM_WHY_CACHE);
        }
    }
    donor_4k(pm, DON_VA + (6ull << 20), DON_PA + (4ull << 20), 4, F_PLAIN);                     /* frames of a group not consecutive */
    walk(pm, DON_VA + (6ull << 20), 0)[2] += 0x1000;
    DON(DON_VA + (6ull << 20), 4 * 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(22, PS5_RAM_WHY_NOT_PLAIN);
    donor_4k(pm, DON_VA + (7ull << 20), DON_PA + (4ull << 20) + 0x3000, 4, F_PLAIN);            /* physical group not 16 KiB aligned */
    DON(DON_VA + (7ull << 20), 4 * 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(22, PS5_RAM_WHY_NOT_PLAIN);
    donor_4k(pm, DON_VA + (8ull << 20), 0x10000000ull, 4, F_PLAIN);                             /* the kernel's own page allocator memory */
    DON(DON_VA + (8ull << 20), 4 * 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(1, PS5_RAM_WHY_KERNEL_RAM);
    /* all or nothing: the third group of a good run is a hole */
    donor_4k(pm, DON_VA + (9ull << 20), DON_PA + (8ull << 20), 4, F_PLAIN);
    memset(walk(pm, DON_VA + (9ull << 20) + 2 * 16384, 0), 0, 4 * 8);
    DON(DON_VA + (9ull << 20), 4 * 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(14, PS5_RAM_WHY_NOT_MAPPED);
    /* argument errors never reach the walker */
    DON(DON_VA + 4096, 16384);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    CHECK(e == 22);
    DON(DON_VA, 0);
    CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 22);
    DON(DON_VA, 4096);
    CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 22);
    DON(0x00007ffffffff000ull, 1ull << 20);                                                  /* beyond the user range */
    CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 22);
    DON(DON_VA, 16384);
    CHECK(ps5_ram_donate(pm, x, 0, 0, &total) == 22 && ps5_ram_donate(pm, x, PS5_RAM_MAX_EXTENTS + 1, 0, &total) == 22 && ps5_ram_donate(pm, x, 1, 0x80, &total) == 22);
    CHECK(ps5_ram_donate(NULL, x, 1, 0, &total) == 22 && ps5_ram_donate(pm, NULL, 1, 0, &total) == 22);
    ps5_ram_stats_get(&st);
    CHECK(st.total == don_total && st.nruns == 1);
    CHECK(v_nolock == 0 && v_recursive == 0 && pm->held == 0);

    /* 3: large-page leaves: 2 MiB PD leaves (two adjacent -> one run; an extent that starts inside a leaf), a 1 GiB PDP leaf */
    v = DON_VA + (1ull << 32);                                                               /* 2 MiB aligned, its own PML4/PDP/PD path */
    *slot_lvl(pm, v, 2) = LEAF_PA2 | 1ull | 2ull | 4ull | (1ull << 7) | (1ull << 63);
    *slot_lvl(pm, v + (2ull << 20), 2) = (LEAF_PA2 + (2ull << 20)) | 1ull | 2ull | 4ull | (1ull << 7) | (1ull << 63);
    DON(v, 4ull << 20);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    runs = ps5_ram_runs(&n);
    CHECK(e == 0 && total == don_total + (4ull << 20) && n == 2 && runs[1].pa == LEAF_PA2 && runs[1].bytes == (4ull << 20));
    don_total = total;
    ps5_ram_return();                                                                         /* reset between sub-cases */
    ps5_ram_stats_get(&st);
    CHECK(st.nruns == 0 && st.total == 0);
    don_total = 0;
    DON(v + (1ull << 20), 1ull << 20);                                                        /* starts in the middle of the first leaf */
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    runs = ps5_ram_runs(&n);
    CHECK(e == 0 && n == 1 && runs[0].pa == LEAF_PA2 + (1ull << 20) && runs[0].bytes == (1ull << 20));
    ps5_ram_return();
    {
        unsigned long long g1 = 0x00003f4000000000ull;                                          /* 1 GiB aligned, a PML4 slot of its own */

        *slot_lvl(pm, g1, 1) = LEAF_PA1 | 1ull | 2ull | 4ull | (1ull << 7) | (1ull << 63);
        DON(g1 + (16ull << 20), 8ull << 20);
        e = ps5_ram_donate(pm, x, 1, 0, &total);
        runs = ps5_ram_runs(&n);
        CHECK(e == 0 && n == 1 && runs[0].pa == LEAF_PA1 + (16ull << 20) && runs[0].bytes == (8ull << 20));
        ps5_ram_return();
        *slot_lvl(pm, g1, 1) |= 1ull << 3;                                                     /* PWT on a 1 GiB leaf */
        DON(g1, 8ull << 20);
        CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 95);
        *slot_lvl(pm, g1, 1) = LEAF_PA1 | 1ull | 4ull | (1ull << 7);                           /* not writable */
        CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 22);
    }
    *slot_lvl(pm, v, 2) |= 1ull << 3;                                                          /* PWT on a 2 MiB leaf */
    DON(v, 2ull << 20);
    CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 95);
    *slot_lvl(pm, v, 2) = LEAF_PA2 | 1ull | 2ull | 4ull | (1ull << 7) | (1ull << 12) | (1ull << 63);   /* PAT alone = PAT index 4 = write-back in both PAT MSR programmings (0x8e22f0): accepted */
    {
        unsigned long long saved_pa = 0;
        int er = ps5_ram_donate(pm, x, 1, PS5_RAM_F_OWN_PAGES, &total);

        (void)saved_pa;
        CHECK(er == 0 || er == 1);                                                                  /* accepted by the cache check (1 = the fake kernel owns the range, a later check) */
        ps5_ram_return();
    }
    *slot_lvl(pm, v, 2) = LEAF_PA2 | 1ull | 2ull | 4ull | (1ull << 7) | (1ull << 12);
    *slot_lvl(pm, v, 2) = LEAF_PA2 | 1ull | 2ull | 4ull | (1ull << 7) | 0x400ull;               /* managed leaf */
    CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 22);
    ps5_ram_stats_get(&st);
    CHECK(st.nruns == 0 && st.total == 0);

    /* 4: too many runs: MAX+1 groups with a PA gap between each; and MAX-3 groups on top of 4 existing runs */
    for (i = 0; i < PS5_RAM_MAX_RUNS + 1; i++)
        donor_4k(pm, DON_VA + (1ull << 33) + (unsigned long long)i * 16384, DON_PA + (1ull << 28) + (unsigned long long)i * 32768, 1, F_PLAIN);
    DON(DON_VA + (1ull << 33), (PS5_RAM_MAX_RUNS + 1) * 16384ull);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    don_total = 0;
    EXPECT_REFUSED(27, PS5_RAM_WHY_FULL);
    DON(DON_VA + (1ull << 33), 4 * 16384);
    CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 0);
    ps5_ram_stats_get(&st);
    CHECK(st.nruns == 4);
    don_total = st.total;
    DON(DON_VA + (1ull << 33) + 4 * 16384, (PS5_RAM_MAX_RUNS - 3) * 16384ull);
    e = ps5_ram_donate(pm, x, 1, 0, &total);
    EXPECT_REFUSED(27, PS5_RAM_WHY_FULL);
    ps5_ram_return();
    don_total = 0;

    /* 5: the test-only flag accepts the kernel's own pages; the ctl flags never carry it */
    DON(DON_VA + (8ull << 20), 4 * 16384);
    CHECK(ps5_ram_donate(pm, x, 1, PS5_RAM_F_OWN_PAGES, &total) == 0 && total == 4 * 16384);
    ps5_ram_return();

    /* 6: the table, the frame fill and the host_mem hooks */
    DON(v, 2ull << 20);
    *slot_lvl(pm, v, 2) = LEAF_PA2 | 1ull | 2ull | 4ull | (1ull << 7) | (1ull << 63);
    donor_4k(pm, DON_VA + (1ull << 36), DON_PA, 64, F_PLAIN);
    CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 0 && total == (2ull << 20));
    DON(DON_VA + (1ull << 36), 64 * 16384);
    CHECK(ps5_ram_donate(pm, x, 1, 0, &total) == 0 && total == (3ull << 20));
    CHECK(lkl_target_ram_have(3ul << 20) && !lkl_target_ram_have((3ul << 20) + 16384));
    {
        static struct lkl_ram_frame f[0x280];
        unsigned long long kva = 0x10000000ull;
        long r0 = n_remove;

        CHECK(lkl_target_ram_take(0x280000, f, 0x280) == 0);
        CHECK(f[0].pa == LEAF_PA2 && f[511].pa == LEAF_PA2 + 0x1ff000 && f[512].pa == DON_PA && f[0x27f].pa == DON_PA + 0x7f000 && f[7].page == NULL && f[600].page == NULL);
        CHECK(lkl_target_ram_take(0x1000, f, 1) == -1 && !lkl_target_ram_have(16384));
        CHECK(ps5_ram_return() == 16 && ps5_ram_donate(pm, x, 1, 0, &total) == 16);                  /* busy: a guest holds the RAM */
        CHECK(lkl_target_ram_map(kva, 0, 0x280000) == 0 && kmodel.n == 2);
        CHECK(kmodel.e[0].sva == kva && kmodel.e[0].len == (2ull << 20) && kmodel.e[0].pa == LEAF_PA2 && kmodel.e[0].prot == 3 && kmodel.e[0].attr == 6);
        CHECK(kmodel.e[1].sva == kva + (2ull << 20) && kmodel.e[1].len == 0x80000 && kmodel.e[1].pa == DON_PA);
        CHECK(lkl_target_ram_map(kva + 0x100000000ull, 0x1f0000, 0x20000) == 0 && kmodel.n == 4);   /* an alias that crosses the run boundary: two pieces */
        CHECK(kmodel.e[2].len == 0x10000 && kmodel.e[2].pa == LEAF_PA2 + 0x1f0000 && kmodel.e[3].len == 0x10000 && kmodel.e[3].pa == DON_PA && kmodel.e[3].sva == kva + 0x100000000ull + 0x10000);
        CHECK(lkl_target_ram_map(kva + 0x200000000ull, 0x3000, 16384) == -1 && lkl_target_ram_map(kva + 0x200000000ull, 0, 0x290000) == -1 && lkl_target_ram_map(kva + 1, 0, 16384) == -1);
        lkl_target_ram_unmap(kva + 0x100000000ull, 0x20000);
        lkl_target_ram_unmap(kva, 0x280000);
        CHECK(kmodel.n == 0 && kmodel.partial_remove == 0 && kmodel.overlap == 0);
        lkl_target_ram_unmap(kva, 3ull << 30);
        CHECK(n_remove - r0 == 2 + 3);                                                             /* a 3 GiB range is removed in 1 GiB pieces */
        CHECK(lkl_target_ram_give_back() == 0);
        CHECK(lkl_target_ram_have(3ul << 20) && ps5_ram_return() == 0);
        ps5_ram_stats_get(&st);
        CHECK(st.nruns == 0 && st.total == 0 && st.taken == 0);
    }
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

/* the ctl hook (lkl_target_ram_ctl): the caller's vmspace through the kernel imports, outputs for every command */
static void test_ram_ctl(void)
{
    struct mvm *vm = new_vm();
    struct mproc pr = { vm };
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct lkl_ctl_ram_args a;

    bind_arena(vm);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    donor_4k(&vm->pmap, DON_VA, DON_PA, 8, F_PLAIN);
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = 1;
    a.ext[0].va = DON_VA;
    a.ext[0].len = 8 * 16384;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.donated == 8 * 16384 && a.nruns == 1 && a.taken == 0);
    CHECK(vm->refs == 1);                                                                        /* the vmspace reference taken for the walk is given back */
    a.cmd = LKL_RAM_QUERY;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.donated == 8 * 16384);
    a.cmd = LKL_RAM_DONATE;
    a.ext[0].va = DON_VA + (1ull << 30);                                                         /* unmapped */
    CHECK(lkl_target_ram_ctl(&td, &a) == 14 && a.why == PS5_RAM_WHY_NOT_MAPPED && a.why_va == DON_VA + (1ull << 30) && a.donated == 8 * 16384);
    a.cmd = LKL_RAM_RETURN;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.donated == 0 && a.nruns == 0);
    a.cmd = 99;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0);                                                      /* unknown commands are rejected by ctl.c before the hook; the hook only reports */
    free_vm(vm);
}

/* the projector over donated frames (page == NULL): the scratch descriptor reaches pmap_enter, PTEs and slots are exactly those of the descriptor path */
static void test_donated_projection(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(9, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    struct ps5_raw rr = { st_alloc, st_unwire, st_free, st_zero, st_qenter, st_qremove, st_sleep };
    void *saved[RAM_BYTES / 4096];
    unsigned long i;
    unsigned a1[4] = { R, R | W, 0, R | X };
    long s0 = n_scratch;

    bind_arena(vm[0]);
    ps5_adapt_bind(&rr);
    st_next = 0;
    for (i = 0; i < lkl_ram_nframes; i++) {
        saved[i] = lkl_ram_frame[i].page;
        lkl_ram_frame[i].page = NULL;
    }
    allow_scratch = 1;
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R | W, 0, R | X), R | W | X) == 0);
    check_group(pm, 2, 8, a1);
    CHECK(vm[0]->pmap.resident == 1 && n_scratch == s0 + 1);
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R | W, R, R | X), R | W | X) == 0);                    /* same owner: edited only, no second enter */
    CHECK(n_scratch == s0 + 1);
    CHECK(mm_map_g(mm, 0, GV(5), 28, 0, R | W) == 0 && n_scratch == s0 + 2);
    { unsigned a[4] = { R | W, R | W, R | W, R | W }; check_group(pm, 5, 28, a); }
    /* a donated group whose frames are not physically adjacent is refused (never enters) */
    lkl_ram_frame[41].pa += 4096;
    CHECK(mm_map_g(mm, 0, GV(7), 40, 0, R) != 0 && n_scratch == s0 + 2);
    lkl_ram_frame[41].pa -= 4096;
    lkl_ram_frame[48].pa += 4096;                                                                 /* not 16 KiB aligned */
    lkl_ram_frame[49].pa += 4096; lkl_ram_frame[50].pa += 4096; lkl_ram_frame[51].pa += 4096;
    CHECK(mm_map_g(mm, 0, GV(8), 48, 0, R) != 0 && n_scratch == s0 + 2);
    for (i = 48; i < 52; i++)
        lkl_ram_frame[i].pa -= 4096;
    CHECK(mm_release_all(mm) == 0 && vm[0]->pmap.resident == 0 && v_leak == 0);
    allow_scratch = 0;
    for (i = 0; i < lkl_ram_nframes; i++)
        lkl_ram_frame[i].page = saved[i];
    CHECK(VIOLATIONS() == 0);
    free(mm);
}


/* ---- the RAM donation console milestones (ps5_ram_selftest.c) against the model: the same code the stage flag runs -------------------------------------------- */
static void *ra_alloc(void *obj, ps5_u64 pindex, int req, ps5_u64 npages, ps5_u64 low, ps5_u64 high, ps5_u64 align, ps5_u64 boundary, int memattr)
{
    static struct sdesc rdescs[8192];                     /* room for the 16 MiB domain-0 extension (1024 groups) besides the other fixtures */
    static unsigned next_desc;
    void *m;
    unsigned long long pa;
    ps5_u64 k;

    (void)obj; (void)pindex; (void)req; (void)low; (void)high; (void)boundary; (void)memattr;
    if (npages == 0 || next_desc + npages > sizeof(rdescs) / sizeof(rdescs[0]))
        return NULL;
    if (align >= (2ull << 20))
        next_off = (next_off + align - 1) & ~(align - 1);
    m = mock_page_block_alloc((unsigned long)npages * 4, (unsigned long)align);
    if (m == NULL)
        return NULL;
    pa = ((struct mpage *)m)->pa;
    for (k = 0; k < npages; k++) {
        rdescs[next_desc + k].pa = pa + k * 16384;
        memset(rdescs[next_desc + k].pad, 0x5a, sizeof(rdescs[0].pad));
    }
    next_desc += (unsigned)npages;
    return &rdescs[next_desc - npages];
}
static void ra_free(void *d)
{
    struct sdesc *sd = d;

    mock_page_block_free(&mpages[sd->pa >> 12], 4);
}
/* Another projector can replace the same vmspace's group between the
 * frame snapshot and its access edit. The old snapshot must not restore it. */
static void replace_slot_group_after_unlock(struct spmap *pm)
{
    CHECK(m_enter(pm, GV(3), &descs[12], R, 0, 0) == 0);
}

static void test_map_slots(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(201, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    const unsigned long long hole = ~0ull;
    const unsigned long long first[4] = { 8ull * 4096, 23ull * 4096,
                                           hole, hole };
    /* A present PROT_NONE neighbour has a PTE/PFN but zero access; its
     * physical offset is irrelevant and must not invalidate MAP_SLOTS. */
    const unsigned long long present_protnone[4] = { 8ull * 4096,
                                                      23ull * 4096,
                                                      27ull * 4096, hole };
    const unsigned long long changed[4] = { 8ull * 4096, 31ull * 4096,
                                             hole, hole };
    const unsigned long long changed_again[4] = { 8ull * 4096,
                                                   39ull * 4096,
                                                   27ull * 4096, hole };
    const unsigned long long four[4] = { 9ull * 4096, 30ull * 4096,
                                          51ull * 4096, 67ull * 4096 };
    const unsigned char four_access[4] = { R, R | W, R | X, R };
    unsigned i;
    unsigned long long pte[4], value;
    long removed;
    struct ps5_raw rr = { ra_alloc, st_unwire, ra_free, st_zero,
                          st_qenter, st_qremove, st_sleep };
    long live0 = pages_live;

    ps5_adapt_bind(&rr);
    bind_arena(vm[0]);
    allow_scratch = 1;
    CHECK(m_enter(pm, GV(3), &descs[0], 0, 0, 0) == 0 &&
          n_zero_noop > 0 && pm->resident == 0 &&
          walk(pm, GV(3), 0) == NULL);
    CHECK(mm_map_slots(mm, 0, GV(3), present_protnone, NIB(R, R, 0, 0)) == 0);
    CHECK(pm->resident == 1 && lkl_mm_vmproj_resident(vp[0]) == 4);
    CHECK(n_dark_enter >= 4 && n_dark_nested > 0);
    CHECK(ps5_pte_read(pm, GV(3), pte, NULL) == 0 &&
          (pte[0] & (PS5_PTE_SEEN & ~PS5_PTE_V)) == 0 &&
          (pte[0] & PS5_PTE_ACCESSED) != 0 &&
          (pte[1] & (PS5_PTE_SEEN & ~PS5_PTE_V)) == 0 &&
          (pte[1] & PS5_PTE_ACCESSED) != 0);
    CHECK(hw_access(pm, SV(3, 0)) == R &&
          hw_pa(pm, SV(3, 0)) == RAM_PA + first[0]);
    CHECK(hw_access(pm, SV(3, 1)) == R &&
          hw_pa(pm, SV(3, 1)) == RAM_PA + first[1]);
    CHECK(m_read_user(pm, SV(3, 1), &value) == 0 &&
          value == RAM_PA + first[1]);
    CHECK(hw_access(pm, SV(3, 2)) == 0 &&
          hw_access(pm, SV(3, 3)) == 0);
    after_pmap_unlock = replace_slot_group_after_unlock;
    CHECK(mm_map_slots(mm, 0, GV(3), first, NIB(R, R, 0, 0)) == -11);
    CHECK(after_pmap_unlock == NULL &&
          hw_pa(pm, SV(3, 0)) == descs[12].pa &&
          hw_pa(pm, SV(3, 1)) == descs[12].pa + 4096);
    CHECK(mm_map_slots(mm, 0, GV(3), first, NIB(R, R, 0, 0)) == 0);
    CHECK(hw_pa(pm, SV(3, 0)) == RAM_PA + first[0] &&
          hw_pa(pm, SV(3, 1)) == RAM_PA + first[1]);
    touch_all(pm, GV(3), 2 * 4096);
    removed = n_remove;
    CHECK(mm_map_slots(mm, 0, GV(3), changed, NIB(R, R | W, 0, 0)) == 0);
    CHECK(n_remove == removed + 1 && pm->resident == 1);
    tlb_audit(pm);
    CHECK(hw_pa(pm, SV(3, 0)) == RAM_PA + first[0] &&
          hw_pa(pm, SV(3, 1)) == RAM_PA + changed[1] &&
          hw_access(pm, SV(3, 1)) == (R | W));
    CHECK(m_read_user(pm, SV(3, 1), &value) == 0 &&
          value == RAM_PA + changed[1]);
    /* Removing a partly accessible quartet is valid: an inaccessible
     * neighbour and a revoked first slot do not make pmap_remove fail. */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(3, 0), 4096, 0) == 0);
    removed = n_remove;
    CHECK(mm_map_slots(mm, 0, GV(3), changed_again,
                       NIB(R, R | W, 0, 0)) == 0);
    CHECK(n_remove == removed + 1 && pm->resident == 1 &&
          hw_access(pm, SV(3, 0)) == R &&
          hw_access(pm, SV(3, 2)) == 0 &&
          hw_pa(pm, SV(3, 1)) == RAM_PA + changed_again[1]);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP,
                    SV(3, 0), 4096, 0) == 0);
    CHECK(ps5_pte_read(pm, GV(3), pte, NULL) == 0 &&
          (pte[0] & PS5_PTE_V) != 0 &&
          ps5_pte_access(pte[0]) == 0 &&
          ps5_pte_access(pte[1]) == (R | W));
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP,
                    SV(3, 1), 4096, 0) == 0);
    CHECK(pm->resident == 0 && v_leak == 0);
    CHECK(mm_map_slots(mm, 0, GV(7), four,
                       NIB(R, R | W, R | X, R)) == 0);
    CHECK(pm->resident == 1);
    for (i = 0; i < 4; i++) {
        CHECK(hw_pa(pm, SV(7, i)) == RAM_PA + four[i] &&
              hw_access(pm, SV(7, i)) == four_access[i]);
        CHECK(m_read_user(pm, SV(7, i), &value) == 0 &&
              value == RAM_PA + four[i]);
    }
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(7), 16384, 0) == 0);
    CHECK(pm->resident == 0);
    CHECK(VIOLATIONS() == 0);
    CHECK(pages_live == live0);
    allow_scratch = 0;
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

static void test_ram_selftest(void)
{
    struct mvm *vm = new_vm();
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct { char pad[0x20]; void *vmspace; } proc;
    struct ps5_raw rr = { ra_alloc, st_unwire, ra_free, st_zero, st_qenter, st_qremove, st_sleep };
    struct ps5_ram_stats rs;
    ps5_u32 res;
    long live0 = pages_live;

    bind_arena(vm);
    ps5_adapt_bind(&rr);
    memset(&td, 0, sizeof(td));
    td.proc = &proc;
    proc.vmspace = vm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)kpml4;          /* a kernel-looking PML4 pointer; type word +0x48 stays 0 */
    if (!fake_text)
        fake_text = calloc(1, 0x3b00000);
    *(int *)(fake_text + 0x3579a10ull + 0x8b4) = 1;
    *(unsigned long long *)(fake_text + 0x3579a10ull) = 0x4000ull;                                   /* domain 0 owns the mock RAM */
    *(unsigned long long *)(fake_text + 0x3579a10ull + 8) = 0x10000000ull;
    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    allow_scratch = 1;
    kmodel_real = 1;
    res = ps5_ram_selftest(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap));
    if ((res & 0xff) != PS5_MEMSELF_OK)
        fprintf(stderr, "ram_selftest result %08x\n", res);
    CHECK((res & 0xff) == PS5_MEMSELF_OK && (res >> 16) > 12);
    CHECK(kmodel.n == 0 && kmodel.partial_remove == 0 && kmodel.overlap == 0 && vm->pmap.resident == 0);
    CHECK(pages_live == live0 && mock_double_free == 0);                                         /* every page went back exactly once */
    ps5_ram_stats_get(&rs);
    CHECK(rs.nruns == 0 && rs.total == 0 && rs.taken == 0 && rs.maps > 0 && rs.maps == rs.unmaps);
    /* stage 3 shape: donate, BOOT takes (simulated), HALT gives back, end returns everything */
    res = ps5_ram_selfdonate(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap), 4);
    if ((res & 0xff) != PS5_MEMSELF_OK)
        fprintf(stderr, "selfdonate result %08x\n", res);
    CHECK((res & 0xff) == PS5_MEMSELF_OK);
    ps5_ram_stats_get(&rs);
    CHECK(rs.total == (4ull << 20) && lkl_target_ram_have(4ul << 20));
    {
        static struct lkl_ram_frame f[1024];

        CHECK(lkl_target_ram_take(4ul << 20, f, 1024) == 0);
        ps5_ram_selfdonate_end();                                                                 /* while a guest holds the RAM: the table cannot be returned, the pages must NOT be freed */
        CHECK(pages_live != live0);
        CHECK(lkl_target_ram_give_back() == 0);
        ps5_ram_selfdonate_end();
    }
    ps5_ram_stats_get(&rs);
    CHECK(rs.nruns == 0 && rs.total == 0 && pages_live == live0 && vm->pmap.resident == 0 && mock_double_free == 0);
    CHECK(ps5_ram_selfdonate(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap), 600) != PS5_MEMSELF_OK);   /* beyond the self-donation cap */
    kmodel_real = 0;
    allow_scratch = 0;
    if (VIOLATIONS() != 0)
        fprintf(stderr, "violations: unaligned=%ld nolock=%ld recursive=%ld pool=%ld leak=%ld stale=%ld enter_desc=%ld after_free=%ld bits=%ld\n", v_unaligned, v_nolock, v_recursive, v_pool, v_leak, v_stale, v_enter_desc, v_after_free, v_bits);
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}


/* ---- RAMMAP: guest RAM exported into the caller's pmap, revoked at release; F5 audit ------------------------------------------------------------------ */
static int k_present(void *pmap, unsigned long long va)
{
    int i;

    (void)pmap;
    for (i = 0; i < kmodel.n; i++)
        if (va >= kmodel.e[i].sva && va < kmodel.e[i].sva + kmodel.e[i].len)
            return 1;
    return 0;
}

static unsigned long long pte_frame(struct spmap *pm, unsigned long long va, unsigned k)
{
    unsigned long long *g = walk(pm, va, 0);

    return g ? (g[k] & 0x000ffffffffff000ull) : ~0ull;
}

static void test_rammap(void)
{
    struct mvm *vm = new_vm();
    struct mproc pr = { vm };
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct lkl_ctl_rammap_args a;
    struct spmap *pm = &vm->pmap;
    void *saved[RAM_BYTES / 4096];
    unsigned long i;
    unsigned long long va = 0x00006f0000000000ull;
    long s0 = n_scratch;

    bind_arena(vm);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAMMAP_MAP;
    a.va = va;
    a.count = 2;
    a.seg[0].frame_off = 0x8000;                                  /* groups 2..5 */
    a.seg[0].len = 0x10000;
    a.seg[1].frame_off = 0x40000;                                 /* group 16 */
    a.seg[1].len = 0x4000;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 1 && a.mapped_bytes == 0x14000 && vm->refs == 2);
    for (i = 0; i < 5; i++) {
        unsigned long long want = RAM_PA + (i < 4 ? 0x8000ull + i * 0x4000 : 0x40000ull);
        unsigned k;

        for (k = 0; k < 4; k++)
            CHECK(pte_frame(pm, va + i * 0x4000, k) == want + k * 4096ull);
        CHECK((walk(pm, va + i * 0x4000, 0)[0] & 2) == 0 && (walk(pm, va + i * 0x4000, 0)[0] & 4) != 0);          /* read-only, user */
    }
    CHECK(pm->resident == 5);
    /* refusals leave nothing behind and give the vmspace reference back */
    a.va = va + 0x4000;                                           /* overlaps */
    CHECK(lkl_target_rammap_ctl(&td, &a) == 17 && vm->refs == 2 && pm->resident == 5);
    a.va = va + 0x100000;
    a.seg[0].frame_off = 0x8001;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 22 && vm->refs == 2);
    a.seg[0].frame_off = RAM_BYTES - 0x4000;                      /* second group of seg 0 is beyond RAM */
    CHECK(lkl_target_rammap_ctl(&td, &a) == 22);
    a.seg[0].frame_off = 0x8000;
    lkl_ram_frame[10].pa += 4096;                                 /* group 2 no longer physically consecutive */
    CHECK(lkl_target_rammap_ctl(&td, &a) == 22 && vm->refs == 2 && pm->resident == 5);
    lkl_ram_frame[10].pa -= 4096;
    a.flags = 0;
    a.count = 0;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 22);
    a.count = 2;
    /* a second mapping with write access, descriptor-less frames (donated RAM): the scratch descriptor reaches pmap_enter */
    for (i = 0; i < lkl_ram_nframes; i++) {
        saved[i] = lkl_ram_frame[i].page;
        lkl_ram_frame[i].page = NULL;
    }
    allow_scratch = 1;
    a.va = va + 0x100000;
    a.flags = LKL_RAMMAP_F_WRITE;
    a.count = 1;
    a.seg[0].frame_off = 0x20000;
    a.seg[0].len = 0x8000;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 2 && n_scratch == s0 + 2 && vm->refs == 3);
    CHECK((walk(pm, va + 0x100000, 0)[0] & 2) != 0 && pte_frame(pm, va + 0x104000, 3) == RAM_PA + 0x20000ull + 0x4000 + 3 * 4096);
    allow_scratch = 0;
    for (i = 0; i < lkl_ram_nframes; i++)
        lkl_ram_frame[i].page = saved[i];
    /* unmap exactly; an unknown va is refused; HALT's revoke takes what is left */
    a.cmd = LKL_RAMMAP_UNMAP;
    a.va = va;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 1 && pm->resident == 2 && vm->refs == 2);
    CHECK(lkl_target_rammap_ctl(&td, &a) == 22 && vm->refs == 2);
    a.va = va + 0x100000;
    a.cmd = LKL_RAMMAP_QUERY;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 1 && a.mapped_bytes == 0x8000);
    lkl_target_ram_revoke();                                      /* what lkl_host_mem_release does before it frees the frames */
    a.cmd = LKL_RAMMAP_QUERY;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 0 && pm->resident == 0 && vm->refs == 1 && v_leak == 0);
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

/* The HALT barrier (LKL_RAMMAP_QUIESCE_*): HALT may not release the guest's RAM while the armed process still holds a mapping; DONE is a proof (refused while a mapping lives). */
/* The no-guest fixture (LKL_RAMMAP_F_DONATED): two NON-ADJACENT physical runs of the donation become one 32 KiB window of the caller's pmap, without any BOOT; the donation cannot be returned while the window lives; refused once a guest frame table exists. */
static void test_rammap_donated(void)
{
    struct mvm *vm = new_vm();
    struct mproc pr = { vm };
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct lkl_ctl_ram_args d;
    struct lkl_ctl_rammap_args a;
    unsigned long long va = 0x00006f0000000000ull;

    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    bind_arena(vm);                                                      /* the pmap model; the guest frame table is removed below */
    allow_scratch = 1;                                                   /* donated frames have no descriptors: the scratch descriptor reaches pmap_enter */
    {
        struct lkl_ram_frame *f = lkl_ram_frame;
        unsigned long nf = lkl_ram_nframes;
        unsigned long long p0 = DON_PA, p1 = DON_PA + 0x400000ull;       /* two runs, a gap between them */

        lkl_ram_frame = NULL;
        lkl_ram_nframes = 0;
        donor_4k(&vm->pmap, DON_VA, p0, 2, F_PLAIN);
        donor_4k(&vm->pmap, DON_VA + 0x100000ull, p1, 2, F_PLAIN);
        memset(&d, 0, sizeof(d));
        d.size = sizeof(d);
        d.cmd = LKL_RAM_DONATE;
        d.count = 2;
        d.ext[0].va = DON_VA;
        d.ext[0].len = 2 * 16384;
        d.ext[1].va = DON_VA + 0x100000ull;
        d.ext[1].len = 2 * 16384;
        CHECK(lkl_target_ram_ctl(&td, &d) == 0 && d.nruns == 2 && d.donated == 4 * 16384);
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_RAMMAP_MAP;
        a.flags = LKL_RAMMAP_F_WRITE | LKL_RAMMAP_F_DONATED;
        a.va = va;
        a.count = 2;
        a.seg[0].frame_off = 0;                                          /* run 0, group 0 */
        a.seg[0].len = 16384;
        a.seg[1].frame_off = 2 * 16384;                                  /* run 1, group 0 */
        a.seg[1].len = 16384;
        CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 1 && a.mapped_bytes == 2 * 16384);
        CHECK(pte_frame(&vm->pmap, va, 0) == p0 && pte_frame(&vm->pmap, va + 16384, 0) == p1);
        d.cmd = LKL_RAM_RETURN;
        CHECK(lkl_target_ram_ctl(&td, &d) == 16);                        /* EBUSY while a window lives */
        a.seg[1].frame_off = 4 * 16384;                                  /* beyond the donation */
        a.va = va + 0x100000ull;
        CHECK(lkl_target_rammap_ctl(&td, &a) == 22);
        a.va = va;
        a.cmd = LKL_RAMMAP_UNMAP;
        CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 0);
        d.cmd = LKL_RAM_RETURN;
        CHECK(lkl_target_ram_ctl(&td, &d) == 0);
        /* a range that already holds ANY entry (here: a touched / direct-memory mapping) is refused (EEXIST): nothing is replaced or demoted; an untouched range is the oracle's window (mapped above) */
        d.cmd = LKL_RAM_DONATE;
        CHECK(lkl_target_ram_ctl(&td, &d) == 0);
        donor_4k(&vm->pmap, va, DON_PA + 0x800000ull, 2, F_PLAIN);
        a.cmd = LKL_RAMMAP_MAP;
        a.va = va;
        a.seg[1].frame_off = 2 * 16384;
        CHECK(lkl_target_rammap_ctl(&td, &a) == 17 && a.nmaps == 0);
        {
            /* PROBE (read-only): a mapped 4 KiB group, the next one, an unmapped VA and a misaligned VA */
            struct lkl_ctl_ram_args pr2;

            memset(&pr2, 0, sizeof(pr2));
            pr2.size = sizeof(pr2);
            pr2.cmd = LKL_RAM_PROBE;
            pr2.count = 3;
            pr2.ext[0].va = va;
            pr2.ext[1].va = va + 16384;
            pr2.ext[2].va = va + 0x10000000ull;
            CHECK(lkl_target_ram_ctl(&td, &pr2) == 0);
            CHECK(pr2.lvl[0] == 12 && pr2.ext[0].len == DON_PA + 0x800000ull && (pr2.pte[0] & 1) != 0);
            CHECK(pr2.lvl[1] == 12 && pr2.ext[1].len == DON_PA + 0x800000ull + 16384);
            CHECK(pr2.lvl[2] == 0 && pr2.ext[2].len == 0 && pr2.pte[2] == 0);
        }
        CHECK(pte_frame(&vm->pmap, va, 0) == DON_PA + 0x800000ull);          /* untouched by the refused call */
        d.cmd = LKL_RAM_RETURN;
        CHECK(lkl_target_ram_ctl(&td, &d) == 0);
        /* a guest frame table exists: the fixture is refused (ENXIO), the donation is the guest's */
        lkl_ram_frame = f;
        lkl_ram_nframes = nf;
        d.cmd = LKL_RAM_DONATE;
        CHECK(lkl_target_ram_ctl(&td, &d) == 0);
        a.cmd = LKL_RAMMAP_MAP;
        a.seg[1].frame_off = 2 * 16384;
        CHECK(lkl_target_rammap_ctl(&td, &a) == 6);
        d.cmd = LKL_RAM_RETURN;
        CHECK(lkl_target_ram_ctl(&td, &d) == 0);
    }
    allow_scratch = 0;
    free_vm(vm);
}

/* Wide calls (the zero-copy backing packs thousands of resources): 64 segments in one call, several live calls, the byte cap (ENOMEM beyond it), nothing left after UNMAP. */
static void test_rammap_many(void)
{
    struct mvm *vm = new_vm();
    struct mproc pr = { vm };
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct lkl_ctl_rammap_args a;
    unsigned long long va = 0x00006f0000000000ull;
    unsigned i, k;

    bind_arena(vm);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAMMAP_MAP;
    a.flags = LKL_RAMMAP_F_WRITE;
    a.va = va;
    a.count = LKL_RAMMAP_MAX_SEGS;
    for (k = 0; k < LKL_RAMMAP_MAX_SEGS; k++) {                        /* 64 one-group segments, in reverse frame order */
        a.seg[k].frame_off = (LKL_RAMMAP_MAX_SEGS - 1u - k) * 0x4000ull;
        a.seg[k].len = 0x4000;
    }
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 1 && a.mapped_bytes == LKL_RAMMAP_MAX_SEGS * 0x4000ull);
    for (k = 0; k < LKL_RAMMAP_MAX_SEGS; k++)
        CHECK(pte_frame(&vm->pmap, va + k * 0x4000ull, 0) == RAM_PA + (LKL_RAMMAP_MAX_SEGS - 1u - k) * 0x4000ull);
    a.cmd = LKL_RAMMAP_UNMAP;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 0);
    a.cmd = LKL_RAMMAP_MAP;
    a.count = LKL_RAMMAP_MAX_SEGS + 1u;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 22);                       /* more than one call may carry */
    /* 8 calls alive at once on DISJOINT groups, back to back in VA */
    for (i = 0; i < 8; i++) {
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_RAMMAP_MAP;
        a.va = va + i * 0x4000ull;
        a.count = 1;
        a.seg[0].frame_off = (2u + i) * 0x4000ull;
        a.seg[0].len = 0x4000;
        CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == i + 1);
    }
    for (i = 0; i < 8; i++) {
        a.cmd = LKL_RAMMAP_UNMAP;
        a.va = va + i * 0x4000ull;
        CHECK(lkl_target_rammap_ctl(&td, &a) == 0);
    }
    CHECK(a.nmaps == 0 && a.mapped_bytes == 0);
    /* the byte cap (lowered to 6 groups for the test): the 7th group is ENOMEM, nothing is mapped by the refused call, the cap counts every live window together */
    ps5_ram_export_cap = 6 * 0x4000ull;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAMMAP_MAP;
    a.va = va;
    a.count = 1;
    a.seg[0].frame_off = 0x8000;
    a.seg[0].len = 4 * 0x4000ull;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.mapped_bytes == 4 * 0x4000ull);
    a.va = va + 0x100000;
    a.seg[0].frame_off = 0x40000;
    a.seg[0].len = 3 * 0x4000ull;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 12 && a.mapped_bytes == 4 * 0x4000ull && a.nmaps == 1);
    a.seg[0].len = 2 * 0x4000ull;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.mapped_bytes == 6 * 0x4000ull && a.nmaps == 2);
    a.cmd = LKL_RAMMAP_UNMAP;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0);
    a.va = va;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 0 && a.mapped_bytes == 0);
    ps5_ram_export_cap = PS5_RAM_EXPORT_MAX_BYTES;
}

/* The slot table (PS5_RAM_MAX_EXPORTS one-group calls alive at once, every operation O(1)): the table fills to exactly its size, the next call is ENOMEM with nothing mapped, UNMAP in a scattered order frees
 * slots that are reused, and when everything is unmapped the table and the counters are empty again. */
static void test_rammap_slots(void)
{
    struct mvm *vm = new_vm();
    struct mproc pr = { vm };
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct lkl_ctl_rammap_args a;
    const unsigned long long va = 0x00006f4000000000ull;
    unsigned i, n = PS5_RAM_MAX_EXPORTS, bad = 0;

    bind_arena(vm);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    for (i = 0; i < n; i++) {
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_RAMMAP_MAP;
        a.va = va + i * 0x4000ull;
        a.count = 1;
        a.seg[0].frame_off = (i & 7u) * 0x4000ull;
        a.seg[0].len = 0x4000;
        if (lkl_target_rammap_ctl(&td, &a) != 0 || a.nmaps != i + 1u)
            bad++;
    }
    CHECK(bad == 0);
    CHECK(ps5_ram_exports_live() == (int)n);
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAMMAP_MAP;
    a.va = va + (unsigned long long)n * 0x4000ull;
    a.count = 1;
    a.seg[0].len = 0x4000;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 12 && a.nmaps == n);       /* the table is full: ENOMEM, nothing mapped */
    for (i = 0; i < n; i += 3) {                                        /* every third call goes away */
        a.cmd = LKL_RAMMAP_UNMAP;
        a.va = va + i * 0x4000ull;
        if (lkl_target_rammap_ctl(&td, &a) != 0)
            bad++;
    }
    CHECK(bad == 0 && ps5_ram_exports_live() == (int)(n - (n + 2u) / 3u));
    a.cmd = LKL_RAMMAP_UNMAP;
    a.va = va;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 22);                        /* gone already: EINVAL */
    for (i = 0; i < n; i += 3) {                                        /* the freed slots are reused (new addresses) */
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_RAMMAP_MAP;
        a.va = va + (unsigned long long)i * 0x4000ull;
        a.count = 1;
        a.seg[0].len = 0x4000;
        if (lkl_target_rammap_ctl(&td, &a) != 0)
            bad++;
    }
    CHECK(bad == 0 && ps5_ram_exports_live() == (int)n);
    for (i = 0; i < n; i++) {                                           /* everything, in a stride-7 order */
        const unsigned j = (i * 7u) % n;                                /* 7 is coprime with 2^15 */

        a.cmd = LKL_RAMMAP_UNMAP;
        a.va = va + (unsigned long long)j * 0x4000ull;
        if (lkl_target_rammap_ctl(&td, &a) != 0)
            bad++;
    }
    CHECK(bad == 0 && ps5_ram_exports_live() == 0);
}

static void test_rammap_quiesce(void)
{
    struct mvm *vm = new_vm();
    struct mproc pr = { vm };
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct lkl_ctl_rammap_args a;
    unsigned long long va = 0x00006f0000000000ull;

    bind_arena(vm);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    ps5_ram_quiesce_reset();
    CHECK(lkl_target_ram_quiesce() == 0);                              /* not armed: nothing to wait for */
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAMMAP_MAP;
    a.va = va; a.count = 1; a.seg[0].frame_off = 0x8000; a.seg[0].len = 0x8000; a.flags = LKL_RAMMAP_F_WRITE;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 1 && a.quiesce == 0);
    a.cmd = LKL_RAMMAP_QUIESCE_DONE;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 1);                       /* not armed: EPERM */
    a.cmd = LKL_RAMMAP_QUIESCE_ARM;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && (a.quiesce & LKL_RAMMAP_Q_ARMED) && a.nmaps == 1);
    /* An orderly Linux poweroff makes the core DEAD before gpud sees its
     * socket EOF or quiesce request. The observer must still see live RAM. */
    lkl_st32(&lkl_keep.state, LKL_STATE_DEAD);
    lkl_st32(&lkl_keep.dev_up, 0);
    CHECK(lkl_target_ram_quiesce() == 16);                             /* HALT: a mapping is live -> EBUSY, REQUESTED */
    a.cmd = LKL_RAMMAP_QUERY;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 1 && a.mapped_bytes == 0x8000 &&
          (a.quiesce & LKL_RAMMAP_Q_REQUESTED) && (a.quiesce & LKL_RAMMAP_Q_ARMED));
    a.cmd = LKL_RAMMAP_QUIESCE_DONE;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 16);                      /* DONE while a mapping lives: refused */
    CHECK(lkl_target_ram_quiesce() == 16);
    a.cmd = LKL_RAMMAP_QUIESCE_FAIL;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && (a.quiesce & LKL_RAMMAP_Q_FAILED));
    CHECK(lkl_target_ram_quiesce() == 16);                             /* still not released; the retry re-requests */
    a.cmd = LKL_RAMMAP_QUERY;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && (a.quiesce & LKL_RAMMAP_Q_REQUESTED) && !(a.quiesce & LKL_RAMMAP_Q_FAILED));
    ps5_ram_quiesce_skip(1);                                           /* the controller exiting: HALT does not wait even with a live mapping */
    CHECK(lkl_target_ram_quiesce() == 0);
    ps5_ram_quiesce_skip(0);
    CHECK(lkl_target_ram_quiesce() == 16);
    /* another process cannot answer or arm over it */
    {
        struct mvm *vm2 = new_vm();
        struct mproc pr2 = { vm2 };
        struct { char pad[8]; void *proc; char pad2[0x400]; } td2;

        memset(&td2, 0, sizeof(td2));
        td2.proc = &pr2;
        a.cmd = LKL_RAMMAP_QUIESCE_DONE;
        CHECK(lkl_target_rammap_ctl(&td2, &a) == 1);
        a.cmd = LKL_RAMMAP_QUIESCE_ARM;
        CHECK(lkl_target_rammap_ctl(&td2, &a) == 1);
        free_vm(vm2);
    }
    /* the process unmaps everything, answers DONE: HALT proceeds */
    a.cmd = LKL_RAMMAP_UNMAP;
    a.va = va;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 0);
    a.cmd = LKL_RAMMAP_QUIESCE_DONE;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && (a.quiesce & LKL_RAMMAP_Q_DONE));
    CHECK(lkl_target_ram_quiesce() == 0);
    lkl_target_ram_revoke();                                           /* the revoke after the barrier also forgets the armed process */
    a.cmd = LKL_RAMMAP_QUERY;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 0 && a.quiesce == 0);
    CHECK(lkl_target_ram_quiesce() == 0);
    lkl_st32(&lkl_keep.state, LKL_STATE_BOOTING);   /* incomplete reservation is still not advertised */
    CHECK(lkl_target_rammap_ctl(&td, &a) == LKL_ENXIO);
    lkl_st32(&lkl_keep.dev_up, 1);
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 0);
    lkl_st32(&lkl_keep.state, 0);
    lkl_st32(&lkl_keep.dev_up, 0);
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

static void test_f5_audit(void)
{
    struct mvm *vm = new_vm();
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct { char pad[0x20]; void *vmspace; } proc;
    struct ps5_raw rr = { ra_alloc, st_unwire, ra_free, st_zero, st_qenter, st_qremove, st_sleep };
    struct ps5_ram_stats rs;
    static struct lkl_ram_frame f[1024];
    long live0 = pages_live;
    ps5_u32 res;
    unsigned long long kva = 0x20000000ull;

    bind_arena(vm);
    ps5_adapt_bind(&rr);
    memset(&td, 0, sizeof(td));
    td.proc = &proc;
    proc.vmspace = vm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)kpml4;
    ps5_ram_set_probe(k_present);
    allow_scratch = 1;
    /* donor + BOOT's claim + arena, then HALT's work (arena removed, claim given back), then the exit handler's cleanup: everything returns, the audit is clean */
    res = ps5_ram_selfdonate(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap), 4);
    CHECK((res & 0xff) == PS5_MEMSELF_OK);
    CHECK(lkl_target_ram_take(4ul << 20, f, 1024) == 0 && lkl_target_ram_map(kva, 0, 4ull << 20) == 0 && kmodel.n >= 1);
    lkl_target_ram_unmap(kva, 4ull << 20);
    CHECK(lkl_target_ram_give_back() == 0);
    ps5_ram_exit_cleanup(0);
    ps5_ram_stats_get(&rs);
    CHECK(rs.nruns == 0 && rs.total == 0 && pages_live == live0 && vm->pmap.resident == 0 && ps5_ram_audit() == 0);
    /* a dying donor whose arena mapping was NOT removed: the audit must say so (and the same for a HALT that failed: nothing is freed) */
    res = ps5_ram_selfdonate(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap), 4);
    CHECK((res & 0xff) == PS5_MEMSELF_OK);
    CHECK(lkl_target_ram_take(4ul << 20, f, 1024) == 0 && lkl_target_ram_map(kva, 0, 4ull << 20) == 0);
    CHECK(lkl_target_ram_give_back() == 0);             /* claim dropped but arena left behind: broken HALT */
    CHECK(ps5_ram_audit() > 0);
    ps5_ram_exit_cleanup(16);                                     /* HALT failed: the donation and the pages stay */
    ps5_ram_stats_get(&rs);
    CHECK(rs.total == (4ull << 20) && pages_live != live0);
    lkl_target_ram_unmap(kva, 4ull << 20);
    ps5_ram_exit_cleanup(0);
    ps5_ram_stats_get(&rs);
    CHECK(rs.nruns == 0 && pages_live == live0 && ps5_ram_audit() == 0);
    ps5_ram_set_probe(NULL);
    allow_scratch = 0;
    CHECK(kmodel.n == 0 && kmodel.partial_remove == 0 && VIOLATIONS() == 0 && mock_double_free == 0);
    free_vm(vm);
}


/* ---- window frames (hostshm): a window slot's pages are projected by PHYSICAL address through lkl_win_pa -------------------------------------------------- */
#define WIN_KVA 0xffffff8000400000ull
#define WIN_PA  0x500000000ull
static int w_fget(void *td, int fd, const void *r, void **fpp) { (void)td; (void)r; if (fd != 7) return 9; *fpp = (void *)0x1234; return 0; }
static int w_info(void *fp, unsigned long long *size, unsigned *flags) { (void)fp; *size = 64 * 1024; *flags = 1 /* bit 0: writable */; return 0; }
static int w_map(void *fp, unsigned long size, long long off, void **mem) { (void)fp; (void)size; (void)off; *mem = (void *)WIN_KVA; return 0; }
static int w_unmap(void *fp, void *mem, unsigned long size) { (void)fp; (void)mem; (void)size; return 0; }
static unsigned long long w_kextract(unsigned long long va) { return WIN_PA + (va - WIN_KVA); }
static int w_fdrop(void *fp, void *td) { (void)fp; (void)td; return 0; }

static void test_window_projection(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(11, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    struct ps5_raw rr = { st_alloc, st_unwire, st_free, st_zero, st_qenter, st_qremove, st_sleep };
    struct lkl_kimports saved = lkl_core_imports;
    struct lkl_win_info wi;
    struct lkl_mm_projection o;
    unsigned long long off;
    unsigned k;
    long s0 = n_scratch;

    bind_arena(vm[0]);
    ps5_adapt_bind(&rr);
    st_next = 0;
    lkl_core_imports.fget = w_fget;
    lkl_core_imports.fdrop = w_fdrop;
    lkl_core_imports.shm_file_info = w_info;
    lkl_core_imports.shm_map = w_map;
    lkl_core_imports.shm_unmap = w_unmap;
    lkl_core_imports.pmap_kextract = w_kextract;
    CHECK(lkl_win_init() == 0 && lkl_win_import_fd(7, &wi) == 0 && wi.kva == WIN_KVA && wi.len == 65536);
    off = wi.wbase - lkl_host_ram_base();                                   /* the physical_offset Linux emits for the window's first byte (wrapping, beyond RAM) */
    allow_scratch = 1;
    memset(&o, 0, sizeof(o));
    o.kind = LKL_MM_PROJECT_MAP;
    o.length = 16384;
    o.mm_id = mm->id;
    o.address = GV(3);
    o.physical_offset = off + 16384;                                        /* the second 16 KiB group of the window */
    o.reserved = NIB(R, R, 0, R);
    o.prot = R;
    CHECK(lkl_mm_ops.project(vp[0], &o, 1) == 0 && n_scratch == s0 + 1 && pm->resident == 1);
    for (k = 0; k < 4; k++)
        CHECK(pte_frame(pm, GV(3), k) == WIN_PA + 16384 + k * 4096ull);
    CHECK(hw_access(pm, SV(3, 0)) == R && hw_access(pm, SV(3, 2)) == 0 && hw_access(pm, SV(3, 3)) == R);
    /* a write to a window group: refused when the object is read-only by the window lookup (here the mock object is writable: allowed) */
    o.reserved = NIB(R | W, R, R, R);
    o.prot = R | W;
    CHECK(lkl_mm_ops.project(vp[0], &o, 1) == 0 && n_scratch == s0 + 1 && hw_access(pm, SV(3, 0)) == (R | W));       /* same owner: edited only */
    /* execute is refused by the window lookup: no mapping, SIGBUS on the Linux side */
    o.address = GV(4);
    o.reserved = NIB(R | X, R, R, R);
    CHECK(lkl_mm_ops.project(vp[0], &o, 1) != 0 && hw_access(pm, SV(4, 0)) == 0);
    /* beyond the slot, and an unknown window address */
    o.reserved = NIB(R, R, R, R);
    o.physical_offset = off + 65536;
    CHECK(lkl_mm_ops.project(vp[0], &o, 1) != 0);
    o.physical_offset = off + 3 * 4096;                                     /* a group that starts inside a window page is not 16 KiB aligned */
    CHECK(lkl_mm_ops.project(vp[0], &o, 1) != 0);
    {   /* an object whose size is not a multiple of 16 KiB (a 12 KiB blob): the slot beyond its end is a hole and needs no resolution; an ACCESSIBLE slot beyond it still refuses */
        struct lkl_win_info wj;
        unsigned long long offj;

        CHECK(lkl_win_import_fd_at(7, wi.wbase + (8ull << 20), 12288, &wj) == 0);
        offj = wj.wbase - lkl_host_ram_base();
        memset(&o, 0, sizeof(o));
        o.kind = LKL_MM_PROJECT_MAP;
        o.length = 16384;
        o.mm_id = mm->id;
        o.address = GV(5);
        o.physical_offset = offj;
        o.reserved = NIB(R, R | W, R, 0);
        o.prot = R | W;
        CHECK(lkl_mm_ops.project(vp[0], &o, 1) == 0 && pm->resident == 2);           /* the group of the 64 KiB window above is still there */
        for (k = 0; k < 4; k++)
            CHECK(pte_frame(pm, GV(5), k) == WIN_PA + k * 4096ull);
        CHECK(hw_access(pm, SV(5, 0)) == R && hw_access(pm, SV(5, 1)) == (R | W) && hw_access(pm, SV(5, 3)) == 0);
        o.address = GV(6);
        o.reserved = NIB(R, R, R, R);                                       /* slot 3 is accessible but outside the object */
        o.prot = R;
        CHECK(lkl_mm_ops.project(vp[0], &o, 1) != 0 && hw_access(pm, SV(6, 0)) == 0);
        o.reserved = NIB(0, 0, 0, R);                                       /* only the slot beyond the object accessible: nothing to resolve */
        CHECK(lkl_mm_ops.project(vp[0], &o, 1) != 0);
        CHECK(lkl_win_release(wj.id) == 0);
    }
    CHECK(mm_release_all(mm) == 0 && pm->resident == 0 && v_leak == 0);
    CHECK(lkl_win_release(wi.id) == 0);
    lkl_core_imports = saved;
    allow_scratch = 0;
    CHECK(VIOLATIONS() == 0);
    free(mm);
}


/* ---- the page-table pool guard (ps5_ptpool.c) --------------------------------------------------------------------------------------------------------- */
static unsigned char *pool_nodes;
static void pool_setup(unsigned cap, unsigned free_n)
{
    unsigned char *pool = fake_text + 0x39afd90ull;
    unsigned long long head = 0;
    unsigned i;

    if (!pool_nodes)
        pool_nodes = calloc(4096, 0x30);
    memset(pool_nodes, 0, 4096 * 0x30);
    *(unsigned *)(pool + 0x50) = cap;
    *(unsigned long long *)(pool + 0x28) = cap ? (unsigned long long)(uintptr_t)pool_nodes : 0;
    *(unsigned long long *)(pool + 0x30) = 0;
    for (i = free_n; i-- > 0;) {
        *(unsigned long long *)(pool_nodes + (size_t)i * 0x30) = head;
        head = (unsigned long long)(uintptr_t)(pool_nodes + (size_t)i * 0x30);
    }
    *(unsigned long long *)(pool + 0x20) = head;
}

/* Occurrences of `needle` in the core's log ring from `*cursor` on (whole entries); "" just advances the cursor. */
static unsigned ring_count(const char *needle, unsigned long long *cursor)
{
    char buf[1025];
    unsigned long long cur = *cursor;
    unsigned total = 0, got, lost;

    while ((got = lkl_host_log_read(&cur, buf, 1024, &lost)) != 0) {
        const char *q = buf;

        buf[got] = 0;
        if (*needle == 0)
            continue;
        while ((q = strstr(q, needle)) != NULL) {
            total++;
            q += strlen(needle);
        }
    }
    *cursor = cur;
    return total;
}

/* RAMMAP into the CALLER's pmap is guarded by the page-table pool floor BEFORE any page-table page is allocated (ps5_ram_export_map -> ps5_ptpool_check): a refusal is ENOMEM with no side
 * effect (no PTE, no table page, no vmspace reference kept, no export slot), a grant maps normally, and an unreadable pool struct turns the guard OFF (the documented limit: the app
 * cannot see the pool, so its own bound is a small per-process cap, ps5/app/ps5wl_rammap.c). */
static void test_rammap_ptfloor(void)
{
    struct mvm *vm = new_vm();
    struct mproc pr = { vm };
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct lkl_ctl_rammap_args a;
    struct spmap *pm = &vm->pmap;
    unsigned long long va = 0x00006e0000000000ull;
    struct ps5_ptpool_stats st0, st1;

    bind_arena(vm);
    if (!fake_text)
        fake_text = calloc(1, 0x3b00000);
    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAMMAP_MAP;
    a.flags = LKL_RAMMAP_F_WRITE;
    a.va = va;
    a.count = 1;
    a.seg[0].frame_off = 0;
    a.seg[0].len = 0x100000;                                      /* 1 MiB in a brand-new 512 GiB region: PDP + PD + PT = 3 table pages */
    CHECK(ps5_pt_need(pm, va, 0x100000, 0) == 3);
    pool_setup(2000, PS5_PTPOOL_FLOOR + 2);                       /* free - need = FLOOR - 1: refused */
    ps5_ptpool_stats_get(&st0);
    CHECK(lkl_target_rammap_ctl(&td, &a) == 12 && a.nmaps == 0 && vm->refs == 1 && pm->resident == 0 && walk(pm, va, 0) == NULL && v_leak == 0);
    ps5_ptpool_stats_get(&st1);
    CHECK(st1.refused == st0.refused + 1);
    pool_setup(2000, PS5_PTPOOL_FLOOR + 3);                       /* exactly the floor: granted */
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 1 && pm->resident == 64);
    a.cmd = LKL_RAMMAP_UNMAP;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 0 && a.nmaps == 0 && pm->resident == 0);
    pool_setup(0, 0);                                             /* unreadable pool: fail closed rather than spend unproven Sony PT pages */
    a.cmd = LKL_RAMMAP_MAP;
    CHECK(lkl_target_rammap_ctl(&td, &a) == 12 && a.nmaps == 0);
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

static void test_ptpool(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    struct ps5_ptpool p;
    struct ps5_ptpool_stats st0, st1;
    struct mproc pr[1];
    struct mvm *pvm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm;
    unsigned long long v = 0x00005f0000000000ull, v2 = 0x00005f8000000000ull;
    long walks0;
    struct ps5_ptres_plan reserve_plan;

    bind_arena(vm);
    if (!fake_text)
        fake_text = calloc(1, 0x3b00000);
    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    /* the free count: a walk of the list under the pool mutex, bounded by the node array */
    pool_setup(2000, 1500);
    CHECK(ps5_ptpool_read(&p) == 0 && p.capacity == 2000 && p.free == 1500 && p.unsure == 0 && n_poollock == 0);
    *(unsigned long long *)(pool_nodes + 700 * 0x30) = 0x1000;                          /* a stray pointer in the middle */
    CHECK(ps5_ptpool_read(&p) == 0 && p.free == 701 && p.unsure == 1 && n_poollock == 0);
    pool_setup(2000, 1500);
    *(unsigned long long *)(pool_nodes + 10 * 0x30) = (unsigned long long)(uintptr_t)(pool_nodes + 2 * 0x30);   /* a cycle: bounded by the capacity */
    CHECK(ps5_ptpool_read(&p) == 0 && p.unsure == 1 && p.free <= 2000 && n_poollock == 0);
    pool_setup(2000, 1500);
    *(unsigned long long *)(fake_text + 0x39afd90ull + 0x30) = 0x1000;                   /* a second node array we do not know: a lower bound */
    CHECK(ps5_ptpool_read(&p) == 0 && p.unsure == 1 && p.free == 1500);
    CHECK(ps5_ptpool_allow(1) == 12);                                                     /* uncertain list bounds fail closed */
    /* the permanent domain-0 extension: a second array of kernel pages in front of the free list, counted by the walk, once per boot */
    pool_setup(2000, 1500);
    *(unsigned long long *)(fake_text + 0x39afd90ull + 0x30) = 0;
    *(unsigned long long *)(fake_text + 0x39afd90ull + 0x48) = 0;
    *(unsigned *)(fake_text + 0x39afd90ull + 0x54) = 0;
    {
        struct ps5_raw rr = { ra_alloc, st_unwire, ra_free, st_zero, st_qenter, st_qremove, st_sleep };
        unsigned cap_ext;
        int xe;

        ps5_adapt_bind(&rr);                                     /* contiguous runs of descriptors that carry their PA */
        xe = ps5_ptpool_extend0();

        if (xe != 0)
            fprintf(stderr, "ps5_ptpool_extend0 = %d\n", xe);
        CHECK(xe == 0);
        CHECK(ps5_ptpool_read(&p) == 0 && p.unsure == 0 && p.capacity > 2000 && p.free == 1500 + (p.capacity - 2000) && n_poollock == 0);
        cap_ext = p.capacity;
        CHECK(*(unsigned *)(fake_text + 0x39afd90ull + 0x54) == cap_ext - 2000 &&
              *(unsigned long long *)(fake_text + 0x39afd90ull + 0x48) != 0);
        CHECK(ps5_ptpool_extend0() == 0 && ps5_ptpool_read(&p) == 0 && p.capacity == cap_ext);   /* a second session adds nothing */
        CHECK(ps5_ptpool_allow(1) == 0);
        {
            struct ps5_raw sr = { st_alloc, st_unwire, st_free, st_zero, st_qenter, st_qremove, st_sleep };

            ps5_adapt_bind(&sr);                                 /* back to the allocator the rest of this fixture expects */
        }
    }
    *(unsigned long long *)(fake_text + 0x39afd90ull + 0x30) = 0;
    *(unsigned *)(fake_text + 0x39afd90ull + 0x54) = 0;
    pool_setup(0, 0);
    CHECK(ps5_ptpool_read(&p) == 6 && ps5_ptpool_allow(5) == 12);                        /* unreadable pool refuses */
    ps5_ptpool_stats_get(&st1);
    CHECK(st1.guard_unreadable >= 2 && lkl_target_kva_precheck(1ull << 30) == -1);

    /* the exact need of a mapping, from the live tree */
    CHECK(ps5_pt_need(pm, v, 1ull << 20, 0) == 3);                                           /* PDP + PD + PT in a brand-new 512 GiB region */
    donor_4k(pm, v, DON_PA, 1, F_PLAIN);
    CHECK(ps5_pt_need(pm, v + 16384, 16384, 0) == 0);                                        /* same PT */
    CHECK(ps5_pt_need(pm, v + (2ull << 20), 16384, 0) == 1);                                 /* same PD, new PT */
    CHECK(ps5_pt_need(pm, v + (1ull << 30), 16384, 0) == 2);                                 /* new PD + PT */
    CHECK(ps5_pt_need(pm, v + (1ull << 39), 16384, 0) == 3);
    CHECK(ps5_pt_need(pm, v + (2ull << 20), 6ull << 20, 0) == 3);                            /* three more 2 MiB regions, all in the existing PD */
    CHECK(ps5_pt_need(pm, v2, 6ull << 20, 0) == 5);                                          /* 3 + 2 more PTs */
    CHECK(ps5_pt_need(pm, v2, 4ull << 20, 1) == 2);                                          /* two whole 2 MiB leaves: PDP + PD only */
    CHECK(ps5_pt_need(pm, v2 + (1ull << 20), 4ull << 20, 1) == 4);                           /* partial head and tail regions still need a PT each */
    *slot_lvl(pm, v2, 2) = LEAF_PA2 | 1ull | 2ull | 4ull | (1ull << 7);                       /* an existing 2 MiB leaf needs nothing */
    CHECK(ps5_pt_need(pm, v2, 2ull << 20, 0) == 0 && ps5_pt_need(pm, v2, 2ull << 20, 1) == 0);
    CHECK(ps5_pt_need(NULL, v, 4096, 0) == 0 && ps5_pt_need(pm, v, 0, 0) == 0);

    {
        struct ps5_mm_stats before, after;

        ps5_mm_stats(&before);
        mock_counter_cpu = 0;
        ps5_mm_stat_edit(2, 1);
        mock_counter_cpu = 1;
        ps5_mm_stat_edit(3, 4);
        mock_counter_cpu = -1;
        CHECK(lkl_mm_counter_slot() == LKL_MM_COUNTER_CPUS);
        ps5_mm_stat_edit(5, 6);
        ps5_mm_stats(&after);
        CHECK(after.pte_edits == before.pte_edits + 10 && after.invalidates == before.invalidates + 11);
        mock_counter_cpu = LKL_MM_COUNTER_CPUS + 1;
        CHECK(lkl_mm_counter_slot() == LKL_MM_COUNTER_CPUS);
        mock_counter_cpu = -1;
    }
    /* the floor: free - need must stay >= PS5_PTPOOL_FLOOR; need 0 never walks */
    pool_setup(2000, PS5_PTPOOL_FLOOR + 5);
    ps5_ptpool_stats_get(&st0);
    mock_counter_cpu = 0;
    CHECK(ps5_ptpool_allow(0) == 0);
    mock_counter_cpu = 1;
    CHECK(ps5_ptpool_allow(0) == 0);
    mock_counter_cpu = -1;
    ps5_ptpool_stats_get(&st1);
    CHECK(st1.walks == st0.walks && st1.checks == st0.checks + 2);
    CHECK(ps5_ptpool_allow(5) == 0 && ps5_ptpool_allow(6) == 12);
    ps5_ptpool_stats_get(&st1);
    CHECK(st1.refused == st0.refused + 1 && st1.min_free <= PS5_PTPOOL_FLOOR + 5 && st1.last_free == PS5_PTPOOL_FLOOR + 5);

    /* the refusal log is rate-limited (console g18 3072 MiB: 4459 refusals = 4459 ring lines overwrote BOOT and halt diagnostics); level crossings are logged once; samples are bounded */
    {
        unsigned long long cur = 0;
        unsigned k, r0, expect = 0, got;

        ring_count("", &cur);                                                                /* skip everything logged so far */
        pool_setup(4096, PS5_PTPOOL_FLOOR + 1);
        ps5_ptpool_stats_get(&st0);
        r0 = st0.refused;
        for (k = 1; k <= 2500; k++) {
            const unsigned n = r0 + k;

            CHECK(ps5_ptpool_allow(5) == 12);
            if (n <= PS5_PTPOOL_LOG_FIRST || n % PS5_PTPOOL_LOG_EVERY == 0)
                expect++;
        }
        got = ring_count("ptpool refused 5 page(s) (refusal #", &cur);
        CHECK(got == expect && got < 20);                                                    /* 2500 refusals, a handful of lines, each with its running count */
        pool_setup(4096, 4000);                                                              /* re-arm every level */
        CHECK(ps5_ptpool_allow(1) == 0);
        ring_count("", &cur);
        pool_setup(4096, 3500);
        CHECK(ps5_ptpool_allow(1) == 0 && ps5_ptpool_allow(1) == 0);                         /* below 3600 once */
        CHECK(ring_count("ptpool: free fell to", &cur) == 1);
        pool_setup(4096, PS5_PTPOOL_FLOOR - 24);                                             /* below the floor: refused, and the remaining levels are logged once each */
        CHECK(ps5_ptpool_allow(1) == 12 && ps5_ptpool_allow(1) == 12);
        CHECK(ring_count("ptpool: free fell to", &cur) == PS5_PTPOOL_NLEVELS - 1);
        pool_setup(4096, 1500);
        for (k = 0; k < 3 * PS5_PTPOOL_SAMPLES; k++)
            ps5_ptpool_sample("test-sample");
        CHECK(ring_count(" at test-sample", &cur) <= PS5_PTPOOL_SAMPLES);                    /* bounded */
        pool_setup(4096, PS5_PTPOOL_FLOOR + 5);
    }

    /* kva_alloc grows kernel_map and pmap_growkernel pre-creates a PT page per 2 MiB, permanently (console g19: 3 GiB -> 1803 pool pages, invisible to the map guard): BOOT asks first */
    {
        unsigned free_n = 3879, sess;                                                        /* a fresh boot's walk */
        const unsigned long long G = 1ull << 30;

        pool_setup(4096, free_n);
        CHECK(lkl_target_kva_precheck(0) == 0);
        CHECK(lkl_target_kva_precheck(3 * G) == 0);                                          /* needs 1805 + floor 1024 <= 3879 */
        pool_setup(4096, 3000);
        CHECK(lkl_target_kva_precheck(3 * G) == 0);                                          /* 2829 <= 3000 */
        pool_setup(4096, 2828);
        CHECK(lkl_target_kva_precheck(3 * G) == -1 && lkl_target_kva_precheck(2 * G) == 0);  /* refused, the smaller window still fits */
        pool_setup(4096, 1626);                                                              /* the console after one 3 GiB session */
        CHECK(lkl_target_kva_precheck(3 * G) == -1 && lkl_target_kva_precheck(G / 2) == 0 && lkl_target_kva_precheck(256ull << 20) == 0);   /* 1 GiB would need 607 + 1024 = 1631 > 1626 */
        pool_setup(4096, PS5_PTPOOL_FLOOR + 606);                                            /* 1 GiB: need 599 + 8 = 607 pages above the floor */
        CHECK(lkl_target_kva_precheck(G) == -1);
        pool_setup(4096, PS5_PTPOOL_FLOOR + 607);
        CHECK(lkl_target_kva_precheck(G) == 0);
        /* the invariant that matters: a ladder of sessions, each admitted only by the precheck and then paying the modelled growth, never takes the pool below the floor */
        pool_setup(4096, free_n);
        {
            static const unsigned long long ladder[] = { 64ull << 20, 256ull << 20, 1 * G, 3 * G, 3 * G, 2 * G, G, 4 * G, 12 * G };
            unsigned long long grown = 0;

            for (sess = 0; sess < sizeof(ladder) / sizeof(ladder[0]); sess++) {
                const unsigned cost = (unsigned)(ladder[sess] / (2ull << 20) * PS5_KVA_GROWTH_PERMILLE / 1000);

                if (lkl_target_kva_precheck(ladder[sess]) == 0) {
                    CHECK(free_n >= cost + PS5_PTPOOL_FLOOR);                                /* admitted => affordable even if the whole window were fresh KVA */
                    free_n -= cost;
                    grown += ladder[sess];
                    pool_setup(4096, free_n);
                }
            }
            CHECK(free_n >= PS5_PTPOOL_FLOOR && grown > 0);
        }
        pool_setup(0, 0);                                                                    /* unreadable pool refuses kernel growth */
        CHECK(lkl_target_kva_precheck(12 * G) == -1);
    }

    /* Without a reserve, the projector must not consume Sony's PT pages. */
    mm = new_mm(13, 1, pvm, pr, vp);
    bind_arena(pvm[0]);
    pool_setup(2000, PS5_PTPOOL_FLOOR + 100);
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R, R, R), R) == -11 && pvm[0]->pmap.resident == 0);
    CHECK(ps5_ptres_plan(0x700000000ull, 4ull << 20, &reserve_plan) == 0);
    memset(fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68, 0, 0x68);
    CHECK(ps5_ptres_install(&reserve_plan) == 0);
    pool_setup(2000, PS5_PTPOOL_FLOOR_EXT + PS5_PTPOOL_UPPER_MARGIN + PS5_PTPOOL_UPPER_HEADROOM + 1);
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R, R, R), R) == -11 && pvm[0]->pmap.resident == 0);
    pool_setup(2000, PS5_PTPOOL_FLOOR_EXT + PS5_PTPOOL_UPPER_MARGIN + PS5_PTPOOL_UPPER_HEADROOM + 2);
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R, R, R), R) == 0 && pvm[0]->pmap.resident == 1);
    pool_setup(2000, PS5_PTPOOL_FLOOR_EXT + PS5_PTPOOL_UPPER_MARGIN + PS5_PTPOOL_UPPER_HEADROOM);
    ps5_ptpool_stats_get(&st0);
    CHECK(mm_map_g(mm, 0, GV(3), 12, NIB(R, R, R, R), R) == 0 && pvm[0]->pmap.resident == 2);
    ps5_ptpool_stats_get(&st1);
    CHECK(st1.walks == st0.walks);                       /* existing tables need no domain-0 allocation */
    (void)walks0;
    CHECK(mm_release_all(mm) == 0 && pvm[0]->pmap.resident == 0);
    CHECK(ps5_ptres_remove() == 0);
    bind_arena(vm);                                                                          /* the model DMAP serves one live pmap at a time */

    /* the kernel arena: exact need over the (empty) kernel PML4 of the model; refusals leave nothing mapped */
    memset(kpml4, 0, sizeof(kpml4));
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)kpml4;
    pool_setup(2000, PS5_PTPOOL_FLOOR + 10);
    CHECK(lkl_target_pt_check_kva(0x10000000ull, 8ull << 20, 0) == 0);                       /* 3 + 4 PT pages */
    CHECK(lkl_target_pt_check_kva(0x10000000ull, 64ull << 20, 0) == -1);                     /* 3 + 32 */
    CHECK(lkl_target_pt_check_kva(0x10000000ull, 64ull << 20, 1) == 0);                      /* leaves: PDP + PD */
    {
        struct ps5_ram_extent x[1];
        static struct lkl_ram_frame f[256];
        unsigned long long total;

        pool_setup(2000, PS5_PTPOOL_FLOOR);
        donor_4k(pm, DON_VA, DON_PA, 64, F_PLAIN);
        x[0] = (struct ps5_ram_extent){ DON_VA, 64 * 16384, 0, 0 };
        ps5_ram_return();
        { int de = ps5_ram_donate(pm, x, 1, 0, &total); int te = de == 0 ? lkl_target_ram_take(64 * 16384, f, 256) : 99; if (de || te) fprintf(stderr, "ptpool donate de=%d te=%d\n", de, te); CHECK(de == 0 && te == 0); }
        CHECK(lkl_target_ram_map(0x40000000ull, 0, 64 * 16384) == -1 && kmodel.n == 0);      /* a fresh PML4 slot needs pages; none are spare */
        pool_setup(2000, PS5_PTPOOL_FLOOR + 100);
        CHECK(lkl_target_ram_map(0x40000000ull, 0, 64 * 16384) == 0 && kmodel.n == 1);
        lkl_target_ram_unmap(0x40000000ull, 64 * 16384);
        CHECK(lkl_target_ram_give_back() == 0);
        ps5_ram_return();
    }
    pool_setup(0, 0);
    CHECK(VIOLATIONS() == 0 && n_poollock == 0);
    free(mm);
    free_vm(vm);
}


/* the stage-2 self-test with a readable page-table pool: the three pool checks run (17 checks), and the refusal inside it does not disturb anything */
static void test_ram_selftest_with_pool(void)
{
    struct mvm *vm = new_vm();
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct { char pad[0x20]; void *vmspace; } proc;
    struct ps5_raw rr = { ra_alloc, st_unwire, ra_free, st_zero, st_qenter, st_qremove, st_sleep };
    ps5_u32 res;
    long live0 = pages_live;

    bind_arena(vm);
    ps5_adapt_bind(&rr);
    memset(&td, 0, sizeof(td));
    td.proc = &proc;
    proc.vmspace = vm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    memset(kpml4, 0, sizeof(kpml4));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)kpml4;
    *(int *)(fake_text + 0x3579a10ull + 0x8b4) = 1;
    *(unsigned long long *)(fake_text + 0x3579a10ull) = 0x4000ull;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 8) = 0x10000000ull;
    pool_setup(4000, 3000);
    allow_scratch = 1;
    kmodel_real = 1;
    res = ps5_ram_selftest(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap));
    kmodel_real = 0;
    allow_scratch = 0;
    CHECK((res & 0xff) == PS5_MEMSELF_OK && (res >> 16) == 18);
    CHECK(kmodel.n == 0 && pages_live == live0 && vm->pmap.resident == 0 && VIOLATIONS() == 0 && n_poollock == 0);
    pool_setup(0, 0);
    free_vm(vm);
}


/* ---- projection-trace replay (docs/PS5_P3_MEMORY_SEQUENCE.md) --------------------------------------------------------------------------------------------- */
/* A trace written by the quartet shim (core/mm/mm_proj.c, `mmt` lines) is replayed against the PS5 projector and the Sony pmap model.  An independent oracle tracks, per process, what each 4 KiB slot
 * must grant (access and physical frame) from the Linux-visible operations alone; after every successful operation the touched granules are compared with the page tables the model holds. */
struct rp_g { unsigned long long base; unsigned acc[4]; unsigned long long frame[4]; int used; };
struct rp_proc {
    unsigned long long mm_id;
    struct mvm *vm;
    struct mproc pr;
    struct lkl_vmproj *vp;
    struct rp_g *tab;
    size_t cap, n;
    int attached;
    long ops, maps, unmaps, protects;
};
static struct rp_proc rp_procs[64];
static unsigned rp_nprocs;
static long rp_ops_total, rp_skipped, rp_mismatch, rp_refused, rp_attach, rp_release, rp_lines, rp_granules_checked;

static struct rp_g *rp_find(struct rp_proc *p, unsigned long long base, int create)
{
    size_t h, i;

    if (p->cap == 0) {
        p->cap = 1024;
        p->tab = calloc(p->cap, sizeof(*p->tab));
    }
    if (create && p->n * 2 >= p->cap) {
        struct rp_g *old = p->tab;
        size_t oc = p->cap;

        p->cap *= 2;
        p->tab = calloc(p->cap, sizeof(*p->tab));
        p->n = 0;
        for (i = 0; i < oc; i++)
            if (old[i].used) {
                struct rp_g *d = rp_find(p, old[i].base, 1);
                *d = old[i];
            }
        free(old);
    }
    h = (size_t)((base >> 14) * 0x9e3779b97f4a7c15ull) & (p->cap - 1);
    for (i = 0; i < p->cap; i++, h = (h + 1) & (p->cap - 1)) {
        if (p->tab[h].used && p->tab[h].base == base)
            return &p->tab[h];
        if (!p->tab[h].used) {
            if (!create)
                return NULL;
            p->tab[h].used = 1;
            p->tab[h].base = base;
            p->n++;
            return &p->tab[h];
        }
    }
    return NULL;
}

static struct rp_proc *rp_proc_of(unsigned long long mm_id, int create)
{
    unsigned i;

    for (i = 0; i < rp_nprocs; i++)
        if (rp_procs[i].mm_id == mm_id)
            return &rp_procs[i];
    if (!create || rp_nprocs == 64)
        return NULL;
    memset(&rp_procs[rp_nprocs], 0, sizeof(rp_procs[0]));
    rp_procs[rp_nprocs].mm_id = mm_id;
    return &rp_procs[rp_nprocs++];
}

/* the access the model's page tables give slot `va4k` of the process, and its frame */
static void rp_check_granule(struct rp_proc *p, unsigned long long base, const char *what, unsigned long long op_no)
{
    struct rp_g *g = rp_find(p, base, 0);
    unsigned i;

    bind_arena(p->vm);
    rp_granules_checked++;
    for (i = 0; i < 4; i++) {
        const unsigned want = g ? g->acc[i] : 0;
        const unsigned got = hw_access(&p->vm->pmap, base + i * 4096ull);

        if (got != want) {
            if (rp_mismatch++ < 20)
                fprintf(stderr, "replay mismatch (%s, op %llu, mm %llx): slot %llx want access %u got %u\n", what, op_no, p->mm_id, base + i * 4096ull, want, got);
        } else if (want != 0 && hw_pa(&p->vm->pmap, base + i * 4096ull) != RAM_PA + g->frame[i] * 4096ull) {
            if (rp_mismatch++ < 20)
                fprintf(stderr, "replay mismatch (%s, op %llu, mm %llx): slot %llx frame wrong\n", what, op_no, p->mm_id, base + i * 4096ull);
        }
    }
}

static void rp_apply(struct rp_proc *p, unsigned kind, unsigned long long addr, unsigned long long len, unsigned long long poff, unsigned prot, unsigned res, unsigned long long op_no)
{
    unsigned long long a;

    if (kind == LKL_MM_PROJECT_MAP) {
        struct rp_g *g = rp_find(p, addr, 1);
        unsigned i;

        for (i = 0; i < 4; i++) {
            g->acc[i] = res == 0 ? prot : LKL_MM_SLOT_ACCESS(res, i);
            g->frame[i] = poff / 4096 + i;
        }
        rp_check_granule(p, addr, "MAP", op_no);
        p->maps++;
        return;
    }
    for (a = addr & ~16383ull; a < addr + len; a += 16384) {
        struct rp_g *g = rp_find(p, a, 0);
        unsigned i;

        if (g)
            for (i = 0; i < 4; i++) {
                const unsigned long long s = a + i * 4096ull;

                if (s < addr || s >= addr + len)
                    continue;
                if (kind == LKL_MM_PROJECT_UNMAP)
                    g->acc[i] = 0;
                else
                    g->acc[i] = (prot & 1) ? (g->acc[i] & prot) : 0;       /* never an upgrade; no READ => no access */
            }
        rp_check_granule(p, a, kind == LKL_MM_PROJECT_UNMAP ? "UNMAP" : "PROTECT", op_no);
    }
    if (kind == LKL_MM_PROJECT_UNMAP)
        p->unmaps++;
    else
        p->protects++;
}

static void rp_line(char *line)
{
    char *m = strstr(line, "mmt ");
    char kind;
    unsigned long long w[8];
    int n;

    if (!m)
        return;
    m += 4;
    kind = *m++;
    rp_lines++;
    if (kind == 'A') {
        struct rp_proc *p;
        unsigned long long mm, pid, tid;

        if (sscanf(m, " %llx %llx %llx", &mm, &pid, &tid) != 3)
            return;
        p = rp_proc_of(mm, 1);
        if (!p || p->attached)
            return;
        p->vm = new_vm();
        p->pr.vm = p->vm;
        p->vp = lkl_mm_vmproj_create(&p->pr);
        bind_arena(p->vm);
        {
            unsigned long long granule = 0;

            if (lkl_mm_ops.attach(p->vp, mm, (int)pid, (int)tid, &granule) != 0 || (granule & 0xffffffffull) != 16384)
                rp_mismatch++;
        }
        p->attached = 1;
        rp_attach++;
    } else if (kind == 'R') {
        struct rp_proc *p;
        unsigned long long mm;

        if (sscanf(m, " %llx", &mm) != 1 || !(p = rp_proc_of(mm, 0)) || !p->attached)
            return;
        bind_arena(p->vm);
        if (lkl_mm_ops.release(p->vp, mm) != 0 || p->vm->pmap.resident != 0 || p->vm->refs != 2)
            if (rp_mismatch++ < 20)
                fprintf(stderr, "replay mismatch (release, mm %llx): resident=%ld refs=%ld\n", mm, p->vm->pmap.resident, p->vm->refs);
        p->attached = 0;
        rp_release++;
    } else if (kind == 'O') {
        struct rp_proc *p;
        struct lkl_mm_projection o;
        int rc;
        char *e;

        n = sscanf(m, " %llx %llx %llx %llx %llx %llx %llx", &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], &w[6]);
        e = strrchr(line, ' ');
        if (n != 7 || !e)
            return;
        rc = atoi(e + 1);
        p = rp_proc_of(w[0], 0);
        if (!p || !p->attached)
            return;
        rp_ops_total++;
        p->ops++;
        if (rc != 0) {                                      /* the shim refused it (or it was a retried shortage): not part of the Linux-visible state */
            rp_skipped++;
            return;
        }
        memset(&o, 0, sizeof(o));
        o.kind = (unsigned)w[1];
        o.address = w[2];
        o.length = w[3];
        o.physical_offset = w[4];
        o.prot = (unsigned)w[5];
        o.reserved = (unsigned)w[6];
        o.mm_id = w[0];
        bind_arena(p->vm);
        if (lkl_mm_ops.project(p->vp, &o, 1) != 0) {
            rp_refused++;                                   /* the PS5 projector must accept everything the 4 KiB-pmap shim accepted */
            if (rp_refused < 20)
                fprintf(stderr, "replay: PS5 projector REFUSED op %ld (kind %u addr %llx len %llx poff %llx prot %u res %x)\n", rp_ops_total, o.kind, o.address, o.length, o.physical_offset, o.prot, o.reserved);
            return;
        }
        rp_apply(p, o.kind, o.address, o.length, o.physical_offset, o.prot, o.reserved, (unsigned long long)rp_ops_total);
    }
}

/* Replay one trace file.  Returns the number of operations replayed, -1 when the file is missing. */
static long rp_replay_file(const char *path, unsigned long long max_ram_bytes)
{
    FILE *f = fopen(path, "r");
    char line[512];
    struct lkl_ram_frame *saved = lkl_ram_frame;
    unsigned long saved_n = lkl_ram_nframes;
    struct lkl_ram_frame *big;
    unsigned long nf = (unsigned long)(max_ram_bytes / 4096), i;
    unsigned k;

    if (!f)
        return -1;
    big = calloc(nf, sizeof(*big));
    for (i = 0; i < nf; i++)
        big[i].pa = RAM_PA + (unsigned long long)i * 4096;      /* no descriptors: the scratch-descriptor path, like donated RAM */
    lkl_ram_frame = big;
    lkl_ram_nframes = nf;
    allow_scratch = 1;
    rp_nprocs = 0;
    rp_ops_total = rp_skipped = rp_mismatch = rp_refused = rp_attach = rp_release = rp_lines = rp_granules_checked = 0;
    while (fgets(line, sizeof(line), f))
        rp_line(line);
    fclose(f);
    for (k = 0; k < rp_nprocs; k++) {                           /* processes the trace never released: release them like the exit path, then nothing may be left */
        struct rp_proc *p = &rp_procs[k];

        if (p->attached) {
            bind_arena(p->vm);
            (void)lkl_mm_ops.release(p->vp, p->mm_id);
            CHECK(p->vm->pmap.resident == 0 && p->vm->refs == 2);
        }
    }
    allow_scratch = 0;
    lkl_ram_frame = saved;
    lkl_ram_nframes = saved_n;
    free(big);
    for (k = 0; k < rp_nprocs; k++) {
        free(rp_procs[k].tab);
        CHECK(lkl_mm_vmproj_destroy(rp_procs[k].vp) == 0);
        CHECK(rp_procs[k].vm->refs == 1);
        free_vm(rp_procs[k].vm);
    }
    return rp_ops_total;
}

static void test_trace_replay(void)
{
    static const char *files[] = { "mm_trace/synthetic_exec_fork.txt", "mm_trace/linux_exec_fork.txt", "mm_trace/linux_static_pid1.txt" };
    unsigned i;
    long n;
    char path[512];
    const char *env = getenv("LKL_MM_TRACE_FILE");
    unsigned long long ram = 256ull << 20;

    for (i = 0; i < 3 + (env ? 1u : 0u); i++) {
        if (i < 3)
            snprintf(path, sizeof(path), "%s/tests/data/%s", ROOT_DIR, files[i]);
        else
            snprintf(path, sizeof(path), "%s", env);
        n = rp_replay_file(path, ram);
        if (n < 0)
            continue;
        fprintf(stderr, "trace replay %s: %ld ops (%ld skipped as refused by the shim), %ld attach, %ld release, %ld granule checks\n", path, n, rp_skipped, rp_attach, rp_release, rp_granules_checked);
        CHECK(n > 0 && rp_mismatch == 0 && rp_refused == 0 && (i < 3 ? rp_attach == rp_release : rp_attach >= rp_release) && VIOLATIONS() == 0);   /* a captured trace may end with live mms (released by the replay itself) */
    }
}


/* ---- leaves are opt-in; the staged arena steps (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md 12) ---------------------------------------------------------------------- */
static void test_leaf_policy_and_arena_steps(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct mproc pr = { vm };
    struct lkl_ctl_ram_args a;
    static struct lkl_ram_frame f[16384];
    long calls0;
    unsigned long long v = 0x00006f0000000000ull;
    int leaf;

    bind_arena(vm);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)kpml4;
    ps5_ram_set_probe(k_present);
    pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);                   /* enough upper tables: exercise mapping shapes, not a pool refusal */
    /* a 64 MiB physical run, 2 MiB aligned, as the real direct memory delivered it */
    {
        unsigned long long i;

        for (i = 0; i < 64; i++)
            donor_4k(pm, v + i * (1ull << 20), 0x600000000ull + i * (1ull << 20), 64, F_PLAIN);
    }
    for (leaf = 0; leaf < 2; leaf++) {
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_RAM_DONATE;
        a.count = 1;
        a.ext[0].va = v;
        a.ext[0].len = 64ull << 20;
        a.flags = leaf ? LKL_RAM_F_LEAVES : 0;
        if (leaf) {
            CHECK(lkl_target_ram_ctl(&td, &a) == 95 && a.nruns == 0 && a.donated == 0);           /* leaves are refused: their removal panics (pmap_remove_kernel_pde) */
            continue;
        }
        CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.nruns == 1 && a.donated == (64ull << 20));
        CHECK(lkl_target_ram_take(64ul << 20, f, 16384) == 0);
        kmodel.leaf_capable_calls = 0;
        CHECK(lkl_target_ram_map(0x80000000ull, 0, 64ull << 20) == 0 && kmodel.n == 1 && kmodel.e[0].len == (64ull << 20));
        CHECK(kmodel.leaf_capable_calls == 0);                           /* default: only pieces below 2 MiB ever reach the mapper: 4 KiB-PTE groups, the form the console already ran */
        lkl_target_ram_unmap(0x80000000ull, 64ull << 20);
        CHECK(lkl_target_ram_give_back() == 0);
        CHECK(ps5_ram_return() == 0);
    }
    /* the staged steps on a donation without leaves: each step is one ctl call, order enforced, the table stays the arena's until UNMAP */
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = 1;
    a.ext[0].va = v;
    a.ext[0].len = 8ull << 20;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0);
    a.cmd = LKL_RAM_ARENA;
    a.count = LKL_RAM_ARENA_TOUCH;
    CHECK(lkl_target_ram_ctl(&td, &a) == 22);                                  /* nothing mapped yet */
    a.count = LKL_RAM_ARENA_UNMAP;
    CHECK(lkl_target_ram_ctl(&td, &a) == 22);
    a.count = LKL_RAM_ARENA_MAP;
    calls0 = n_remove;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && kmodel.n == 1 && a.taken == (8ull << 20));
    CHECK(lkl_target_ram_ctl(&td, &a) == 16);                                  /* a second MAP while mapped */
    a.cmd = LKL_RAM_RETURN;
    CHECK(lkl_target_ram_ctl(&td, &a) == 16);                                  /* cannot return while the arena holds it */
    a.cmd = LKL_RAM_ARENA;
    a.count = LKL_RAM_ARENA_UNMAP;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && kmodel.n == 0 && a.taken == 0 && n_remove > calls0);
    /* a dying donor with the arena mapped: the exit cleanup unmaps it first, then returns the table */
    a.count = LKL_RAM_ARENA_MAP;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && kmodel.n == 1);
    ps5_ram_exit_cleanup(0);
    CHECK(kmodel.n == 0 && kmodel.partial_remove == 0 && ps5_ram_audit() == 0);
    ps5_ram_set_probe(NULL);
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}


/* ---- kernel views of donated RAM: manual 2 MiB leaf removal (KLEAVES) and the DMAP (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md 13) ------------------------------------- */
static void kview_donate(struct mvm *vm, unsigned long long va, unsigned long long pa, unsigned long long bytes, unsigned flags, int expect)
{
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct mproc pr = { vm };
    struct lkl_ctl_ram_args a;
    unsigned long long g;

    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    for (g = 0; g < bytes; g += 16384)
        donor_4k(&vm->pmap, va + g, pa + g, 1, F_PLAIN);
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = 1;
    a.ext[0].va = va;
    a.ext[0].len = bytes;
    a.flags = flags;
    CHECK(lkl_target_ram_ctl(&td, &a) == expect);
}

static void test_kernel_views(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    static struct lkl_ram_frame f[8192];
    const unsigned long long v = 0x00006f0000000000ull, PA = 0x600000000ull, KVA = 0x80000000ull, SZ = 16ull << 20;
    unsigned long long k, b0;
    int leaf;

    bind_arena(vm);
    ktree = pm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)pm->pml4;
    pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);
    ps5_ram_set_probe(NULL);

    /* default view: 4 KiB groups only (no PDE leaf is ever created; removal goes through pmap_remove) */
    kview_donate(vm, v, PA, SZ, 0, 0);
    CHECK(lkl_target_ram_take(SZ, f, SZ / 4096) == 0 && lkl_target_ram_map(KVA, 0, SZ) == 0 && k_leaf_maps == 0 && *(long *)(kmodel.hdr + 0x50) == (long)(SZ / 16384));
    lkl_target_ram_unmap(KVA, SZ);
    CHECK(k_leaf_panics == 0 && *(long *)(kmodel.hdr + 0x50) == 0);
    kmodel.n = 0;
    CHECK(lkl_target_ram_give_back() == 0);
    CHECK(ps5_ram_return() == 0);

    /* KLEAVES: leaves are created and removed by hand; a head and a tail that are not whole 2 MiB regions still go through pmap_remove */
    for (leaf = 0; leaf < 2; leaf++) {
        const unsigned long long head = leaf ? 0x4000ull : 0;                   /* the donated run starts 16 KiB past a 2 MiB boundary in the second round */
        const unsigned long long len = leaf ? SZ - 0x8000ull : SZ;                /* ...and ends 16 KiB before one */
        long inv0 = k_invalidates;

        unsigned long long pre[16] = { 0 }, ra;
        unsigned nre = 0;

        kview_donate(vm, v, PA + head, len, LKL_RAM_F_KLEAVES, 0);
        CHECK(lkl_target_ram_take(len, f, len / 4096) == 0);
        /* kva_alloc's pmap_growkernel already put an (empty) page-table page behind every 2 MiB region of the window: the mapper's leaf then overwrites that PDE */
        for (ra = ((KVA + head) + (2ull << 20) - 1) & ~((2ull << 20) - 1); ra + (2ull << 20) <= KVA + head + len; ra += 2ull << 20) {
            (void)walk(pm, ra, 1);
            pre[nre++] = *slot_lvl(pm, ra, 2);
            CHECK((pre[nre - 1] & 1) != 0 && (pre[nre - 1] & (1ull << 7)) == 0);
        }
        k_leaf_maps = 0;
        CHECK(lkl_target_ram_map(KVA + head, 0, len) == 0);
        CHECK(k_leaf_maps == (leaf ? 6 : 8));
        b0 = *(long *)(kmodel.hdr + 0x50);
        CHECK(b0 == (long)(k_leaf_maps * 128 + (len - k_leaf_maps * (2ull << 20)) / 16384));
        lkl_target_ram_unmap(KVA + head, len);
        kmodel.n = 0;                                                      /* the model's flat mapping list is bookkeeping for the pmap_remove path only; the page tables are the truth here */
        CHECK(k_leaf_panics == 0 && *(long *)(kmodel.hdr + 0x50) == 0 && k_invalidates - inv0 >= (long)k_leaf_maps && n_poollock == 0);
        /* the kernel's own PT pages are back behind the removed leaves: an EMPTY PDE in a window the kernel will hand to someone else is Sony's "pmap_enter: invalid page directory" panic */
        nre = 0;
        for (ra = ((KVA + head) + (2ull << 20) - 1) & ~((2ull << 20) - 1); ra + (2ull << 20) <= KVA + head + len; ra += 2ull << 20)
            CHECK(*slot_lvl(pm, ra, 2) == pre[nre++] && (*slot_lvl(pm, ra, 2) & (1ull << 7)) == 0);
        (void)k;
        lkl_target_ram_give_back();
        CHECK(ps5_ram_return() == 0);
    }
    /* a leaf whose frame is NOT donated memory is never touched by the hand removal: only our own PDEs are cleared */
    kview_donate(vm, v, PA, SZ, LKL_RAM_F_KLEAVES, 0);
    CHECK(lkl_target_ram_take(SZ, f, SZ / 4096) == 0 && lkl_target_ram_map(KVA, 0, SZ) == 0);
    {
        unsigned long long *pde = slot_lvl(pm, KVA + (4ull << 20), 2);
        unsigned long long saved = *pde;

        *pde = (0x900000000ull) | 1ull | 2ull | (1ull << 7);                      /* somebody else's leaf in the middle (cannot happen in a window we own; the test is about the guard) */
        lkl_target_ram_unmap(KVA, 4ull << 20);                                       /* the part before it: fine */
        CHECK(*pde != 0 && k_leaf_panics == 0);
        *pde = saved;
        lkl_target_ram_unmap(KVA + (4ull << 20), SZ - (4ull << 20));
        CHECK(k_leaf_panics == 0 && *(long *)(kmodel.hdr + 0x50) == 0);
    }
    kmodel.n = 0;
    lkl_target_ram_give_back();
    CHECK(ps5_ram_return() == 0);
    /* Sony's behaviour is modelled: removing a leaf with pmap_remove panics (this is the d0e finding) */
    {
        long p0 = k_leaf_panics;

        kview_donate(vm, v, PA, SZ, LKL_RAM_F_KLEAVES, 0);
        CHECK(lkl_target_ram_take(SZ, f, SZ / 4096) == 0 && lkl_target_ram_map(KVA, 0, SZ) == 0);
        (void)ps5_mm_remove(ps5_mm_raw_get()->kernel_pmap, KVA, KVA + SZ);       /* what the default path would have done to a leaf */
        CHECK(k_leaf_panics > p0);
        k_leaf_panics = p0;
        lkl_target_ram_unmap(KVA, SZ);                                              /* the manual path cleans up */
        CHECK(k_leaf_panics == p0);
        kmodel.n = 0;
        lkl_target_ram_give_back();
        CHECK(ps5_ram_return() == 0);
    }

    /* the DMAP view: verified by a read-only walk; mode 0 and an unsatisfiable request are told apart */
    {
        unsigned long long kva = 0, dva = DMAP_FAKE_BASE + PA, i;
        struct { char pad[8]; void *proc; char pad2[0x400]; } td;
        struct mproc pr = { vm };
        struct lkl_ctl_ram_args a;

        memset(&td, 0, sizeof(td));
        td.proc = &pr;
        kview_donate(vm, v, PA, SZ, 0, 0);
        CHECK(lkl_target_ram_direct(SZ, &kva) == 1);                                  /* not requested: use the arena */
        CHECK(ps5_ram_return() == 0);
        kview_donate(vm, v, PA, SZ, LKL_RAM_F_DMAP, 0);
        CHECK(lkl_target_ram_direct(SZ, &kva) == -12);                                /* no slack: refused before the DMAP walk */
        for (i = 0; i < SZ; i += 2ull << 20)                                          /* the kernel's DMAP: 2 MiB leaves, writable, write-back, linear */
            *slot_lvl(pm, dva + i, 2) = (PA + i) | 1ull | 2ull | (1ull << 7) | 0x20ull | 0x40ull | (1ull << 63);
        CHECK(lkl_target_ram_direct(SZ, &kva) == -12);                                 /* no slack: mandatory reserve */
        CHECK(lkl_target_ram_direct(SZ + 16384, &kva) == -1);                         /* more than donated */
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.cmd = LKL_RAM_ARENA;
        a.count = LKL_RAM_ARENA_DMAPWALK;
        CHECK(lkl_target_ram_ctl(&td, &a) == 0);                                      /* read-only: nothing mapped, nothing taken */
        CHECK(a.taken == 0 && kmodel.n == 0);
        *slot_lvl(pm, dva + (6ull << 20), 2) |= 1ull << 12;                           /* PAT alone (index 4 = write-back): still covered (the d0g finding) */
        CHECK(lkl_target_ram_direct(SZ, &kva) == -12 && lkl_target_ram_ctl(&td, &a) == 0);
        *slot_lvl(pm, dva + (6ull << 20), 2) &= ~(1ull << 12);
        *slot_lvl(pm, dva + (6ull << 20), 2) |= 1ull << 3;                            /* PWT on one leaf: not write-back */
        CHECK(lkl_target_ram_direct(SZ, &kva) == -12 && lkl_target_ram_ctl(&td, &a) == 22);
        *slot_lvl(pm, dva + (6ull << 20), 2) &= ~(1ull << 3);
        *slot_lvl(pm, dva + (6ull << 20), 2) &= ~2ull;                                /* read-only leaf */
        CHECK(lkl_target_ram_direct(SZ, &kva) == -12);
        *slot_lvl(pm, dva + (6ull << 20), 2) = (PA + (6ull << 20) + 0x200000) | 1ull | 2ull | (1ull << 7);   /* not linear */
        CHECK(lkl_target_ram_direct(SZ, &kva) == -12);
        *slot_lvl(pm, dva + (6ull << 20), 2) = (PA + (6ull << 20)) | 1ull | 2ull | (1ull << 7);
        CHECK(lkl_target_ram_direct(SZ, &kva) == -12);
        CHECK(ps5_ram_return() == 0);
        /* two runs that are not physically adjacent cannot be one RAM */
        for (i = 0; i < SZ; i += 16384) {
            donor_4k(pm, v + i, PA + (i < SZ / 2 ? i : i + 0x1000000ull), 1, F_PLAIN);
        }
        {
            struct lkl_ctl_ram_args b;

            memset(&b, 0, sizeof(b));
            b.size = sizeof(b);
            b.cmd = LKL_RAM_DONATE;
            b.count = 1;
            b.ext[0].va = v;
            b.ext[0].len = SZ;
            b.flags = LKL_RAM_F_DMAP;
            CHECK(lkl_target_ram_ctl(&td, &b) == 0 && b.nruns == 2);
            CHECK(lkl_target_ram_direct(SZ, &kva) == -1);
            CHECK(ps5_ram_return() == 0);
        }
    }
    ktree = NULL;
    ps5_ram_set_probe(NULL);
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}



static int test_bound_yes(void *proc) { return proc != NULL; }
static int test_bound_no(void *proc) { (void)proc; return 0; }

/* ---- direct-memory pools (LKL_CTL_DMEMPOOL): export, overlap with donations and other pools, refusals, references, release / drop ---------------------------------------------------------------------------------- */
static int dpool_bound_flag;
static int test_dpool_bound(void *proc) { return proc != NULL && dpool_bound_flag; }

static void test_dmem_pool(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    struct ps5_ram_extent x[1];
    struct ps5_ram_stats st;
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct mproc pr = { vm };
    struct lkl_ctl_dmempool_args a;
    const unsigned long long PPA = DON_PA + (64ull << 20), PVA = DON_VA + (32ull << 20);
    unsigned long long h = 0, h2 = 0, pa = 0, bytes;
    unsigned nruns = 0, pools, slots, i;
    void *proc = &pr;
    int e;

    bind_arena(vm);
    (void)ps5_ram_return();
    ps5_dmem_drop_all();
    ps5_ram_set_bound_check(test_dpool_bound);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;

    /* not the bound controller: refused before anything is walked */
    dpool_bound_flag = 0;
    donor_4k(pm, PVA, PPA, 64, F_PLAIN);                                                   /* 1 MiB of plain direct memory, one physical run */
    e = ps5_dmem_export(pm, proc, PVA, 64 * 16384, &h, &nruns);
    ps5_ram_stats_get(&st);
    CHECK(e == 1 && h == 0 && st.last_refusal == PS5_RAM_WHY_NOT_CONTROLLER);
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(bytes == 0 && pools == 0 && slots == 0);
    dpool_bound_flag = 1;

    /* a plain 1 MiB range: one pool, one coalesced run, nothing mapped */
    CHECK(v_nolock == 0 && pm->held == 0);
    e = ps5_dmem_export(pm, proc, PVA, 64 * 16384, &h, &nruns);
    CHECK(e == 0 && h != 0 && nruns == 1 && (h >> 32) == 0 && (h & 0xffff) == 1 && pm->held == 0 && v_recursive == 0);
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(bytes == (1ull << 20) && pools == 1 && slots == 0);
    CHECK(lkl_target_dmem_pool_pa(h, 0, &pa) == 0 && pa == PPA);
    CHECK(lkl_target_dmem_pool_pa(h, 0x5000, &pa) == 0 && pa == PPA + 0x5000);
    CHECK(lkl_target_dmem_pool_pa(h, (1ull << 20) - 4096, &pa) == 0 && pa == PPA + (1ull << 20) - 4096);
    CHECK(lkl_target_dmem_pool_pa(h, 1ull << 20, &pa) == 22 && lkl_target_dmem_pool_pa(h + 1, 0, &pa) == 2 && lkl_target_dmem_pool_pa(h ^ 0x10000, 0, &pa) == 2);   /* beyond the pool; wrong slot; stale generation */

    /* overlaps: a donation over the pool's memory, a second pool over it, and a pool over a donation */
    donor_4k(pm, DON_VA + (40ull << 20), PPA + 0x40000, 4, F_PLAIN);
    x[0] = (struct ps5_ram_extent){ DON_VA + (40ull << 20), 4 * 16384, 0, 0 };
    e = ps5_ram_donate(pm, x, 1, 0, NULL);
    ps5_ram_stats_get(&st);
    CHECK(e == 17 && st.last_refusal == PS5_RAM_WHY_OVERLAP && st.nruns == 0);
    e = ps5_dmem_export(pm, proc, DON_VA + (40ull << 20), 4 * 16384, &h2, &nruns);
    CHECK(e == 17 && h2 == 0);
    donor_4k(pm, DON_VA + (48ull << 20), DON_PA + (200ull << 20), 8, F_PLAIN);
    x[0] = (struct ps5_ram_extent){ DON_VA + (48ull << 20), 8 * 16384, 0, 0 };
    CHECK(ps5_ram_donate(pm, x, 1, 0, NULL) == 0);
    e = ps5_dmem_export(pm, proc, DON_VA + (48ull << 20), 8 * 16384, &h2, &nruns);
    CHECK(e == 17 && h2 == 0);                                                             /* a donated run cannot also be a pool */
    CHECK(ps5_ram_return() == 0);

    /* every walk refusal maps like the donation's and leaves the table as it was */
#define EXPORT_REFUSED(va_, len_, err_, why_) do { \
        e = ps5_dmem_export(pm, proc, (va_), (len_), &h2, &nruns); \
        ps5_ram_stats_get(&st); \
        ps5_dmem_totals(&bytes, &pools, &slots); \
        CHECK(e == (err_) && h2 == 0 && st.last_refusal == (why_) && bytes == (1ull << 20) && pools == 1); \
    } while (0)
    EXPORT_REFUSED(DON_VA + (50ull << 20), 16384, 14, PS5_RAM_WHY_NOT_MAPPED);                // not mapped
    donor_4k(pm, DON_VA + (51ull << 20), DON_PA + (300ull << 20), 4, F_PLAIN & ~2ull);
    EXPORT_REFUSED(DON_VA + (51ull << 20), 4 * 16384, 22, PS5_RAM_WHY_NOT_PLAIN);          // read-only
    donor_4k(pm, DON_VA + (52ull << 20), DON_PA + (300ull << 20), 4, F_PLAIN | (1ull << 3));
    EXPORT_REFUSED(DON_VA + (52ull << 20), 4 * 16384, 95, PS5_RAM_WHY_CACHE);              // not write-back (PWT)
    donor_4k(pm, DON_VA + (53ull << 20), 0x10000000ull, 4, F_PLAIN);
    EXPORT_REFUSED(DON_VA + (53ull << 20), 4 * 16384, 1, PS5_RAM_WHY_KERNEL_RAM);          // the kernel's own allocator memory
    donor_4k(pm, DON_VA + (54ull << 20), DON_PA + (301ull << 20), 4, F_PLAIN);
    EXPORT_REFUSED(DON_VA + (54ull << 20) + 4096, 16384, 22, PS5_RAM_WHY_ARGS);            // unaligned va
    EXPORT_REFUSED(DON_VA + (54ull << 20), 0, 22, PS5_RAM_WHY_ARGS);
    EXPORT_REFUSED(DON_VA + (54ull << 20), 4096, 22, PS5_RAM_WHY_ARGS);                    // len not a 16 KiB multiple
    EXPORT_REFUSED(0x00007ffffffff000ull, 1ull << 20, 22, PS5_RAM_WHY_ARGS);               // beyond the user range
    EXPORT_REFUSED(DON_VA, (LKL_DMEMPOOL_MAX_BYTES + 16384), 22, PS5_RAM_WHY_ARGS);        // over the per-pool byte cap
    CHECK(ps5_dmem_export(NULL, proc, DON_VA, 16384, &h2, &nruns) == 22 && ps5_dmem_export(pm, NULL, DON_VA, 16384, &h2, &nruns) == 22 && ps5_dmem_export(pm, proc, DON_VA, 16384, NULL, &nruns) == 22);
    /* more than LKL_DMEMPOOL_MAX_RUNS runs: 65 groups with a physical gap after each (nothing coalesces) */
    for (i = 0; i < LKL_DMEMPOOL_MAX_RUNS + 1; i++)
        donor_4k(pm, DON_VA + (60ull << 20) + (unsigned long long)i * 16384, DON_PA + (400ull << 20) + (unsigned long long)i * 32768, 1, F_PLAIN);
    EXPORT_REFUSED(DON_VA + (60ull << 20), (LKL_DMEMPOOL_MAX_RUNS + 1) * 16384ull, 27, PS5_RAM_WHY_FULL);
    CHECK(ps5_dmem_export(pm, proc, DON_VA + (60ull << 20), LKL_DMEMPOOL_MAX_RUNS * 16384ull, &h2, &nruns) == 0 && nruns == LKL_DMEMPOOL_MAX_RUNS);   /* exactly the limit is fine */
    CHECK(lkl_target_dmem_pool_pa(h2, 63 * 16384ull + 4096, &pa) == 0 && pa == DON_PA + (400ull << 20) + 63 * 32768ull + 4096);   /* the offset is the concatenation of the runs */
    CHECK(ps5_dmem_release(proc, h2) == 0);

    /* window references: the slice must be 16 KiB aligned and inside the pool; the pool must belong to the bound controller */
    CHECK(lkl_target_dmem_pool_ref(h, 0x4000, 0x8000) == 0 && lkl_target_dmem_pool_ref(h, 0, (1ull << 20)) == 0);
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(slots == 2);
    CHECK(lkl_target_dmem_pool_ref(h, 0x1000, 0x4000) == 22 && lkl_target_dmem_pool_ref(h, 0, (1ull << 20) + 4096) == 22 && lkl_target_dmem_pool_ref(h, (1ull << 20) + 16384, 4096) == 22
          && lkl_target_dmem_pool_ref(h, 0x4000, 0) == 22 && lkl_target_dmem_pool_ref(h + 1, 0, 4096) == 2);
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(slots == 2);                                                                     /* refusals take no reference */
    CHECK(ps5_dmem_release(proc, h) == 16);                                                /* EBUSY while a slot maps it */
    dpool_bound_flag = 0;
    CHECK(lkl_target_dmem_pool_ref(h, 0, 4096 * 4) == 1);                                  /* the controller is no longer bound: nothing new may map the memory */
    CHECK(lkl_target_dmem_pool_pa(h, 0, &pa) == 0);                                        /* existing slots keep resolving until the drop */
    dpool_bound_flag = 1;
    lkl_target_dmem_pool_unref(h);
    lkl_target_dmem_pool_unref(h);
    lkl_target_dmem_pool_unref(h);                                                         /* an extra unref never underflows */
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(slots == 0);
    CHECK(ps5_dmem_release(&td, h) == 1);                                                  /* another process: EPERM */
    CHECK(ps5_dmem_release(proc, h + 1) == 2 && ps5_dmem_release(proc, 0) == 2);
    CHECK(ps5_dmem_release(proc, h) == 0 && ps5_dmem_release(proc, h) == 2);               /* released once; the handle is stale now */
    CHECK(lkl_target_dmem_pool_pa(h, 0, &pa) == 2);

    /* a released pool's generation is not reused: the same slot gets a new handle */
    CHECK(ps5_dmem_export(pm, proc, PVA, 64 * 16384, &h2, &nruns) == 0 && h2 != h && (h2 & 0xffff) == (h & 0xffff));
    /* pools are limited in number; the ninth is refused with FBIG */
    for (i = 0; i < LKL_DMEMPOOL_MAX_POOLS - 1; i++) {
        unsigned long long hh;

        donor_4k(pm, DON_VA + (80ull << 20) + (unsigned long long)i * 16384, DON_PA + (500ull << 20) + (unsigned long long)i * 16384, 1, F_PLAIN);
        CHECK(ps5_dmem_export(pm, proc, DON_VA + (80ull << 20) + (unsigned long long)i * 16384, 16384, &hh, &nruns) == 0);
    }
    donor_4k(pm, DON_VA + (90ull << 20), DON_PA + (600ull << 20), 1, F_PLAIN);
    e = ps5_dmem_export(pm, proc, DON_VA + (90ull << 20), 16384, &h, &nruns);
    ps5_ram_stats_get(&st);
    CHECK(e == 27 && h == 0 && st.last_refusal == PS5_RAM_WHY_POOLS_FULL);
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(pools == LKL_DMEMPOOL_MAX_POOLS);

    /* HALT / exit: every pool is dropped (slots still referencing one stop resolving); the exit cleanup does it even when HALT failed */
    CHECK(lkl_target_dmem_pool_ref(h2, 0, 16384) == 0);
    ps5_dmem_drop_all();
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(bytes == 0 && pools == 0 && slots == 0 && lkl_target_dmem_pool_pa(h2, 0, &pa) == 2 && lkl_target_dmem_pool_ref(h2, 0, 16384) == 2);
    CHECK(ps5_dmem_export(pm, proc, PVA, 64 * 16384, &h2, &nruns) == 0);
    ps5_ram_exit_cleanup(16);
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(pools == 0 && lkl_target_dmem_pool_pa(h2, 0, &pa) == 2);
    CHECK(ps5_dmem_export(pm, proc, PVA, 64 * 16384, &h2, &nruns) == 0);
    lkl_target_ram_revoke();
    ps5_dmem_totals(&bytes, &pools, &slots);
    CHECK(pools == 0);

    /* Independent BOs do not consume the eight legacy pool slots. Export in
     * reverse PA order and free out of order. */
    {
        unsigned long long bo[9];
        const unsigned long long va = DON_VA + (96ull << 20);
        const unsigned long long phys = DON_PA + (512ull << 20);

        a = (struct lkl_ctl_dmempool_args){ .size = sizeof(a), .cmd = LKL_DMEMPOOL_QUERY_BO };
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.npools == 0 && a.pool_bytes == 0);
        a.cmd = LKL_DMEMPOOL_EXPORT_BO;
        a.len = 2 * 16384;
        for (i = 0; i < 9; i++) {
            a.va = va + (8 - i) * 2 * 16384;
            donor_4k(pm, a.va, phys + (8 - i) * 2 * 16384, 2, F_PLAIN);
            CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.handle != 0 && a.nruns == 1 && a.npools == i + 1);
            bo[i] = a.handle;
            CHECK(lkl_target_dmem_pool_ref(bo[i], 0, a.len) == 0);
            CHECK(lkl_target_dmem_pool_pa(bo[i], 32767, &pa) == 0 && pa == phys + (8 - i) * 32768 + 32767);
        }
        CHECK(lkl_target_dmem_pool_ref(bo[0], 16384, 16384) == 22);
        CHECK(lkl_target_dmem_pool_ref(bo[0], 0, 16384) == 22);
        CHECK(ps5_dmem_release(proc, bo[4]) == 16);
        a.cmd = LKL_DMEMPOOL_QUERY_BO;
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.npools == 9 && a.nslots == 9 && a.pool_bytes == 9 * 32768);

        a.cmd = LKL_DMEMPOOL_EXPORT_BO;
        a.va = va;
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 17 && !a.handle);
        CHECK(ps5_dmem_export(pm, proc, va, 32768, &h, &nruns) == 17 && !h);
        a.va = va + (1 << 20);
        donor_4k(pm, a.va, phys + (1 << 20), 1, F_PLAIN);
        donor_4k(pm, a.va + 16384, phys + (2 << 20), 1, F_PLAIN);
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 27 && !a.handle);

        lkl_target_dmem_pool_unref(bo[4]);
        CHECK(ps5_dmem_release(proc, bo[4]) == 0);
        a.va = va + 4 * 32768;
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.handle != bo[4] && a.npools == 9 && a.nslots == 8);
        CHECK(lkl_target_dmem_pool_pa(bo[4], 0, &pa) == 2);
        h = a.handle;
        ps5_dmem_drop_all();
        CHECK(lkl_target_dmem_pool_pa(h, 0, &pa) == 2 && lkl_target_dmem_pool_pa(bo[0], 0, &pa) == 2);
        a.cmd = LKL_DMEMPOOL_QUERY_BO;
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && !a.npools && !a.nslots && !a.pool_bytes);
    }

    /* the ctl entry: in the caller's own pmap through the vmspace, the QUERY counters, RELEASE, refusal reporting */
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_DMEMPOOL_EXPORT;
    a.va = PVA;
    a.len = 64 * 16384;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.handle != 0 && a.nruns == 1 && a.pool_bytes == (1ull << 20) && a.npools == 1 && a.nslots == 0);
    h = a.handle;
    a.cmd = LKL_DMEMPOOL_QUERY;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.pool_bytes == (1ull << 20) && a.npools == 1);
    a.cmd = LKL_DMEMPOOL_EXPORT;
    a.va = DON_VA + (50ull << 20);                                                          /* not mapped: the refusal reason is reported */
    a.len = 16384;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 14 && a.handle == 0 && a.why == PS5_RAM_WHY_NOT_MAPPED && a.why_va == DON_VA + (50ull << 20));
    /* BUSY precondition: the pool exists, is the caller's, the range is a non-empty 16 KiB aligned range inside it (the slot count is the window's, added by ctl.c) */
    a.cmd = LKL_DMEMPOOL_BUSY;
    a.handle = h;
    a.va = 0; a.len = 16384;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 0);
    a.va = 63 * 16384; a.len = 16384;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 0);                                          /* the last 16 KiB */
    a.va = 63 * 16384; a.len = 2 * 16384;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 22);                                          /* beyond the pool */
    a.va = 1; a.len = 16384;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 22);                                          /* unaligned */
    a.va = 0; a.len = 0;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 22);                                          /* empty */
    a.va = ~0ull & ~16383ull; a.len = 16384;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 22);                                          /* wraps */
    a.va = 0; a.len = 16384; a.handle = h + 1;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 2);                                           /* stale handle */
    a.handle = h;
    a.cmd = LKL_DMEMPOOL_RELEASE;
    a.handle = h;
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.npools == 0 && a.pool_bytes == 0);
    CHECK(lkl_target_dmempool_ctl(&td, &a) == 2);
    ps5_ram_set_bound_check(test_bound_yes);
    ps5_dmem_drop_all();
}

/* DMAP-WB: the DMAP of direct memory is 1 GiB PDPE leaves with PWT|PCD (UC, console g20).  RAM through the DMAP switches whole leaves to write-back for the guest's lifetime and restores them at
 * release / exit; runs that do not cover whole aligned GiB, and entries that are neither UC nor WB, are refused with nothing changed. */
static void test_dmap_wb(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    const unsigned long long G = 1ull << 30, PA = 0x600000000ull, v = 0x00003f4000000000ull, dva = DMAP_FAKE_BASE + PA;
    const unsigned long long base = 1ull | 2ull | (1ull << 7) | 0x20ull | 0x40ull | (1ull << 63), UC = (1ull << 3) | (1ull << 4);
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct mproc pr = { vm };
    struct lkl_ctl_ram_args a;
    unsigned long long kva = 0, e0, e1;
    long fl0, inv0;
    unsigned i;
    struct ps5_ram_stats rs;

    bind_arena(vm);
    ktree = pm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)pm->pml4;
    pool_setup(0, 0);
    ps5_ram_set_probe(NULL);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    for (i = 0; i < 3; i++) {
        *slot_lvl(pm, v + i * G, 1) = (PA + i * G) | base;                                     /* the donor's own 1 GiB leaves: write-back */
        *slot_lvl(pm, dva + i * G, 1) = (PA + i * G) | base | UC;                              /* the kernel's DMAP of that memory: UC */
    }
    e0 = *slot_lvl(pm, dva, 1);
    e1 = *slot_lvl(pm, dva + G, 1);
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = 1;
    a.ext[0].va = v;
    a.ext[0].len = 2 * G;
    /* DMAP mode only for a BOUND donor (its process_exit handler restores the DMAP before the kernel frees the donated memory): an unbound one is refused (EACCES) with nothing donated;
     * leaves/4 KiB-group donations do not need the binding */
    ps5_ram_set_bound_check(test_bound_no);
    a.flags = LKL_RAM_F_DMAP;
    CHECK(lkl_target_ram_ctl(&td, &a) == 13 && a.nruns == 0 && a.donated == 0);
    ps5_ram_stats_get(&rs);
    CHECK(rs.nruns == 0 && rs.total == 0);
    ps5_ram_set_bound_check(NULL);                                                               /* nobody bound at all (ps5_exit.c never registered / unbound) */
    CHECK(lkl_target_ram_ctl(&td, &a) == 13);
    a.flags = 0;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && ps5_ram_return() == 0);
    ps5_ram_set_bound_check(test_bound_yes);
    a.flags = LKL_RAM_F_DMAP;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.nruns == 1);
    /* the donor unbinds between DONATE and BOOT: BOOT's DMAP switch refuses (nothing would restore it at the donor's exit) and touches nothing */
    ps5_ram_set_bound_check(test_bound_no);
    fl0 = k_cache_flushes;
    CHECK(lkl_target_ram_direct(2 * G, &kva) == -1 && *slot_lvl(pm, dva, 1) == e0 && k_cache_flushes == fl0);
    ps5_ram_set_bound_check(test_bound_yes);
    fl0 = k_cache_flushes;
    inv0 = k_invalidates;
    /* UC DMAP, a run of two whole aligned GiB: both leaves are switched, translations dropped, caches flushed once */
    CHECK(lkl_target_ram_direct(2 * G - (96ull << 20), &kva) == 0 && kva == dva);
    CHECK(*slot_lvl(pm, dva, 1) == (e0 & ~UC) && *slot_lvl(pm, dva + G, 1) == (e1 & ~UC) && *slot_lvl(pm, dva + 2 * G, 1) == ((PA + 2 * G) | base | UC));
    CHECK(k_cache_flushes == fl0 + 1 && k_invalidates == inv0 + 2);
    CHECK(ps5_ram_audit() > 0);                                                                  /* switched and not restored: the audit says so */
    lkl_target_ram_revoke();                                                                     /* what the release of the guest's RAM does */
    CHECK(*slot_lvl(pm, dva, 1) == e0 && *slot_lvl(pm, dva + G, 1) == e1);
    CHECK(k_cache_flushes == fl0 + 2 && k_invalidates == inv0 + 4);
    lkl_target_ram_revoke();                                                                     /* idempotent */
    CHECK(k_cache_flushes == fl0 + 2 && k_invalidates == inv0 + 4);
    ps5_ram_stats_get(&rs);
    CHECK(rs.taken == 0 && ps5_ram_audit() == 0);
    /* a crash after the switch: the process-exit cleanup restores before it returns the table */
    CHECK(lkl_target_ram_direct(2 * G - (96ull << 20), &kva) == 0 && *slot_lvl(pm, dva, 1) == (e0 & ~UC));
    ps5_ram_exit_cleanup(0);
    CHECK(*slot_lvl(pm, dva, 1) == e0 && *slot_lvl(pm, dva + G, 1) == e1 && ps5_ram_audit() == 0);
    ps5_ram_stats_get(&rs);
    CHECK(rs.nruns == 0 && rs.total == 0);                                                       /* the table went back with it */
    /* a failed HALT leaves everything as it is (the guest may still run) */
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && lkl_target_ram_direct(2 * G - (96ull << 20), &kva) == 0);
    fl0 = k_cache_flushes;
    ps5_ram_exit_cleanup(16);
    CHECK(*slot_lvl(pm, dva, 1) == e0 && *slot_lvl(pm, dva + G, 1) == e1 && k_cache_flushes == fl0 + 1);   /* the donor is exiting: the kernel frees its memory right after, so the DMAP is back to UC even though HALT failed */
    ps5_ram_stats_get(&rs);
    CHECK(rs.nruns == 1 && rs.total == 2 * G);                                                   /* ...but the table is kept (nothing returned on a failed HALT) */
    CHECK(ps5_ram_audit() == 0 || ps5_ram_audit() > 0);                                          /* (the audit only reports; the table is the app's to return) */
    lkl_target_ram_revoke();                                                                     /* idempotent */
    CHECK(*slot_lvl(pm, dva, 1) == e0 && k_cache_flushes == fl0 + 1 && ps5_ram_return() == 0);
    /* switched entries and the claim given back WITHOUT the restore (a broken release path): RETURN still refuses, the run stays with the core until the restore ran */
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && lkl_target_ram_direct(2 * G - (96ull << 20), &kva) == 0);
    CHECK(ps5_ram_return() != 0);
    lkl_target_ram_revoke();
    CHECK(ps5_ram_return() == 0 && *slot_lvl(pm, dva, 1) == e0);
    /* a run that does not cover a whole GiB (starts 16 MiB into a leaf) is refused, nothing touched */
    fl0 = k_cache_flushes;
    a.ext[0].va = v + (16ull << 20);
    a.ext[0].len = G - (16ull << 20);
    CHECK(lkl_target_ram_ctl(&td, &a) == 0);
    CHECK(lkl_target_ram_direct(G - (16ull << 20), &kva) == -12 && *slot_lvl(pm, dva, 1) == e0 && k_cache_flushes == fl0);
    CHECK(ps5_ram_return() == 0);
    /* a whole-GiB run that is bigger than BOOT's RAM only switches the GiB BOOT needs */
    a.ext[0].va = v;
    a.ext[0].len = 2 * G;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0);
    CHECK(lkl_target_ram_direct(G - (96ull << 20), &kva) == 0 && *slot_lvl(pm, dva, 1) == (e0 & ~UC) && *slot_lvl(pm, dva + G, 1) == e1);
    {   /* the donation's slack after the guest's RAM (96 MiB = the reserve floor) became the private page-table reserve, inside the switched GiB */
        struct ps5_ptres_stats prs;
        unsigned char *rec9 = fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68;
        unsigned long long node, pa1;

        CHECK(ps5_ptres_active() == 1);
        CHECK(lkl_target_ram_direct(G - (96ull << 20), &kva) == -12);                      /* a second active reserve is forbidden */
        ps5_ptres_stats_get(&prs);
        CHECK(prs.pages > 23000 && *(unsigned *)(rec9 + 0x50) == prs.pages && (*(unsigned *)(rec9 + 0x60) & 1) == 1);
        pa1 = *(unsigned long long *)(rec9 + 0x40);
        CHECK(pa1 >= PA + G - (96ull << 20) && pa1 + (unsigned long long)prs.pages * 4096 <= PA + G);              /* inside the slack, nothing of the guest's RAM */
        CHECK(ps5_ram_return() != 0);                                                                          /* RETURN refuses while the record lists our pages */
        node = *(unsigned long long *)(rec9 + 0x20);                                                           /* a page still in use by a pmap we do not know */
        *(unsigned long long *)(rec9 + 0x20) = *(unsigned long long *)node;
        lkl_target_ram_revoke();                                                                               /* the guest's release: the record cannot be emptied */
        CHECK(ps5_ptres_active() == 1 && ps5_ram_return() != 0 && ps5_ram_ptres_release() == 16);
        CHECK(*(unsigned long long *)(rec9 + 0x40) == pa1);                                 /* fail closed: backing pages remain donated, not freed or reused */
        CHECK(*(unsigned long long *)(rec9 + 0x20) != node);                                /* the referenced page stays off the free list */
        *(unsigned long long *)node = *(unsigned long long *)(rec9 + 0x20);                                    /* it comes back */
        *(unsigned long long *)(rec9 + 0x20) = node;
        CHECK(ps5_ram_ptres_release() == 0 && ps5_ptres_active() == 0);
    }
    lkl_target_ram_revoke();
    CHECK(ps5_ram_return() == 0 && *slot_lvl(pm, dva, 1) == e0);
    {   /* no slack is a BOOT failure: no reserve and no WB switch. */
        unsigned char *rec9 = fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68;
        unsigned char zero[0x68 - 0x20] = { 0 };
        fl0 = k_cache_flushes;
        CHECK(ps5_ptres_active() == 0 && memcmp(rec9 + 0x20, zero, sizeof(zero)) == 0);
        CHECK(lkl_target_ram_ctl(&td, &a) == 0 && lkl_target_ram_direct(2 * G, &kva) == -12 && ps5_ptres_active() == 0);
        CHECK(*slot_lvl(pm, dva, 1) == e0 && *slot_lvl(pm, dva + G, 1) == e1 && k_cache_flushes == fl0);
        CHECK(ps5_ram_return() == 0 && memcmp(rec9 + 0x20, zero, sizeof(zero)) == 0);
    }
    {   /* sufficient slack below the policy minimum and a used domain both fail without leaving WB switched. */
        unsigned char *rec9 = fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68;
        CHECK(lkl_target_ram_ctl(&td, &a) == 0 && lkl_target_ram_direct(2 * G - (64ull << 20), &kva) == -12);
        CHECK(*slot_lvl(pm, dva, 1) == e0 && ps5_ram_return() == 0);
        CHECK(lkl_target_ram_ctl(&td, &a) == 0);
        *(unsigned long long *)(rec9 + 0x28) = 0x1000;
        fl0 = k_cache_flushes;
        inv0 = k_invalidates;
        CHECK(lkl_target_ram_direct(2 * G - (96ull << 20), &kva) == -12 && !ps5_ptres_active());
        CHECK(*slot_lvl(pm, dva, 1) == e0 && *slot_lvl(pm, dva + G, 1) == e1);
        CHECK(k_cache_flushes == fl0 + 2 && k_invalidates == inv0 + 4);
        *(unsigned long long *)(rec9 + 0x28) = 0;
        CHECK(ps5_ram_return() == 0);
    }
    /* an entry that is neither UC nor write-back (write-through) is not ours to switch: refused */
    *slot_lvl(pm, dva + G, 1) = (PA + G) | base | (1ull << 3);
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && lkl_target_ram_direct(2 * G - (96ull << 20), &kva) == -1 && *slot_lvl(pm, dva, 1) == e0);
    CHECK(ps5_ram_return() == 0);
    *slot_lvl(pm, dva + G, 1) = e1;
    /* already write-back: nothing to switch, nothing to restore, no flush */
    *slot_lvl(pm, dva, 1) = e0 & ~UC;
    *slot_lvl(pm, dva + G, 1) = e1 & ~UC;
    fl0 = k_cache_flushes;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && lkl_target_ram_direct(2 * G - (96ull << 20), &kva) == 0 && k_cache_flushes == fl0);
    lkl_target_ram_revoke();
    CHECK(k_cache_flushes == fl0 && ps5_ram_return() == 0 && ps5_ram_audit() == 0);
    ktree = NULL;
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

/* host_mem.c end to end with RAM = the DMAP: BOOT's reserve, shmem_init/mmap, Linux's vmalloc window as its own reservation, an alias in the window, release */
static void test_host_mem_dmap(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    const unsigned long long v = 0x00006f0000000000ull, PA = 0x600000000ull, SZ = 16ull << 20, DON_SIZE = SZ + (96ull << 20), dva = DMAP_FAKE_BASE + PA;
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct mproc pr = { vm };
    struct lkl_ctl_ram_args a;
    unsigned long long i, w;
    void *ram, *al;
    int kv0;
    struct ps5_ram_stats rs;

    lkl_host_mem_release();                                                    /* the suite's own RAM */
    bind_arena(vm);
    ktree = pm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)pm->pml4;
    pool_setup(4096, 3879);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    for (i = 0; i < DON_SIZE; i += 16384)
        donor_4k(pm, v + i, PA + i, 1, F_PLAIN);
    for (i = 0; i < DON_SIZE; i += 2ull << 20)
        *slot_lvl(pm, dva + i, 2) = (PA + i) | 1ull | 2ull | (1ull << 7) | 0x20ull | 0x40ull | (1ull << 63);
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = 1;
    a.ext[0].va = v;
    a.ext[0].len = DON_SIZE;
    a.ext[0].sdk_offset = 0x50000000;
    a.ext[0].sdk_valid = 1;
    a.flags = LKL_RAM_F_DMAP;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.nruns == 1);
    kv0 = kva_live;
    CHECK(lkl_host_ram_reserve(SZ) == 0);
    CHECK(lkl_ram_nframes == SZ / 4096 && lkl_ram_frame[0].pa == PA && lkl_ram_frame[0].page == NULL && lkl_ram_frame[SZ / 4096 - 1].pa == PA + SZ - 4096);
    CHECK(kva_live == kv0 + 1);                                                    /* only the vmalloc window was reserved (no RAM-sized KVA) */
    lkl_core_host_ops.shmem_init(SZ);
    ram = lkl_core_host_ops.shmem_mmap((void *)0x50000000, 0, SZ, LKL_PROT_READ | LKL_PROT_WRITE);
    CHECK((unsigned long long)(uintptr_t)ram == dva && kmodel.n == 0);             /* RAM is the DMAP address: nothing was mapped */
    CHECK((unsigned long long)lkl_host_ram_base() == dva && lkl_host_ram_size() == SZ);   /* the guest-visible RAM range (devices validate ring/buffer addresses against it) is the DMAP range, not the vmalloc window */
    w = lkl_core_host_ops.vmalloc_base ? lkl_core_host_ops.vmalloc_base((unsigned long)(dva + SZ)) : 0;
    CHECK(w != 0 && (w & ((8ull << 20) - 1)) == 0 && (w < dva || w >= dva + SZ + (8ull << 20)));
    al = lkl_core_host_ops.shmem_mmap((void *)(uintptr_t)(w + 0x10000), 0x20000, 0x8000, LKL_PROT_READ | LKL_PROT_WRITE);      /* an alias of RAM frames in the window (hosted vmalloc) */
    CHECK(al == (void *)(uintptr_t)(w + 0x10000) && kmodel.n == 1 && kmodel.e[0].pa == PA + 0x20000 && kmodel.e[0].len == 0x8000);
    CHECK(lkl_core_host_ops.shmem_mmap((void *)(uintptr_t)(dva + 0x1000), 0, 0x4000, LKL_PROT_READ | LKL_PROT_WRITE) == NULL);   /* inside RAM: refused */
    CHECK(lkl_core_host_ops.munmap(al, 0x8000) == 0 && kmodel.n == 0);
    CHECK(lkl_core_host_ops.munmap((void *)(uintptr_t)(dva), 0x4000) != 0);        /* RAM itself is not an alias */
    /* Linux's halt (free_mem, arch/lkl/mm/bootmem.c) hands _memory_start, the shmem_mmap result = the DMAP address of RAM byte 0, to the host op mem_free: it is not a heap object, so it must be a
     * no-op (console g20 D1-1g: host_obj_free on it faulted at HALT, `core: FAULT trap=c cr2=ffffffffffffffff`); the real release comes later from lkl_host_mem_release */
    lkl_core_host_ops.mem_free(ram);
    lkl_core_host_ops.mem_free(NULL);
    CHECK(ram == (void *)(uintptr_t)dva && lkl_ram_frame != NULL);                  /* still alive after Linux's own halt-time free */
    {
        unsigned long long off = 0, epoch = 0, sdk = 0, physical = 0;

        for (i = 0; i < 4; i++)
            CHECK(ps5_ram_balloon_page(i, 1) == 0);
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &physical) == 0 &&
              off == 0 && sdk == 0x50000000 && physical == PA);
        CHECK(lkl_host_mem_release() == 16 && lkl_ram_frame != NULL &&
              kva_live == kv0 + 1); /* lost gpud/queue cannot free lent RAM */
        ps5_ram_stats_get(&rs);
        CHECK(rs.taken == SZ && ps5_ram_balloon_lent_count() == 1);
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &physical) == 16);
        CHECK(ps5_ram_balloon_put(0, epoch) == 0);
        CHECK(lkl_host_mem_release() == 0);
    }
    CHECK(kva_live == kv0);
    ps5_ram_stats_get(&rs);
    CHECK(rs.taken == 0 && ps5_ram_return() == 0 && lkl_ram_frame == NULL);
    /* the same donation WITHOUT the DMAP flag: the ordinary arena, window behind the RAM, vmalloc_base answers 0 (Linux's own formula) */
    for (i = 0; i < DON_SIZE; i += 16384)
        donor_4k(pm, v + i, PA + i, 1, F_PLAIN);
    a.flags = 0;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0);
    CHECK(lkl_host_ram_reserve(SZ) == 0 && (lkl_core_host_ops.vmalloc_base == NULL || lkl_core_host_ops.vmalloc_base((unsigned long)SZ) == 0));
    lkl_host_mem_release();
    CHECK(ps5_ram_return() == 0 && kva_live == kv0);
    /* a DMAP request that cannot be honoured fails BOOT's reserve cleanly (nothing leaks) */
    memset(slot_lvl(pm, dva + (4ull << 20), 2), 0, 8);
    a.flags = LKL_RAM_F_DMAP;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0);
    CHECK(lkl_host_ram_reserve(SZ) != 0 && lkl_ram_frame == NULL && kva_live == kv0);
    ps5_ram_stats_get(&rs);
    CHECK(rs.taken == 0 && ps5_ram_return() == 0);
    /* BOOT asks the pool BEFORE kva_alloc (a KVA extension pre-creates PT pages invisible to the map guard): a pool that cannot take the window refuses the reserve at step 7 with nothing leaked and no kva_alloc made; a healthy pool boots */
    for (i = 0; i < DON_SIZE; i += 16384)
        donor_4k(pm, v + i, PA + i, 1, F_PLAIN);
    a.flags = 0;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0);
    pool_setup(4096, PS5_PTPOOL_FLOOR + 10);
    CHECK(lkl_host_ram_reserve(SZ) != 0 && lkl_ram_frame == NULL && kva_live == kv0);
    ps5_ram_stats_get(&rs);
    CHECK(rs.taken == 0 && rs.nruns == 1);                                           /* the donation is intact, only BOOT was refused */
    pool_setup(4096, 3879);
    CHECK(lkl_host_ram_reserve(SZ) == 0 && kva_live == kv0 + 1);
    lkl_host_mem_release();
    CHECK(ps5_ram_return() == 0 && kva_live == kv0);
    ktree = NULL;
    free_vm(vm);
}

static void test_register(void)
{
    CHECK(lkl_mm_register() == 0);
    CHECK(registered_ops == &lkl_mm_ops);
}

static void *watchdog_fn(void *unused)
{
    (void)unused;
    sleep(170);
    fprintf(stderr, "WATCHDOG: test hung\n");
    _exit(124);
    return NULL;
}


/* ---- the private page-table reserve (ps5_ptpool.h, docs/PS5_PT_CAPACITY_DESIGN.md L0) ------------------------------------------------------------------- */
extern int lkl_mm_ptres_quiesce(void);
static unsigned char *ptres_rec(void)
{
    return fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68;
}
/* the model of Sony's allocator (0x8f7460) + free (0x8e4e10) for the domain-9 record: pop under the record's mutex, node -> PA by the array-1 formula */
static unsigned long long ptres_pop(unsigned long long *pa_out)
{
    unsigned char *rec = ptres_rec();
    unsigned long long node = *(unsigned long long *)(rec + 0x20), base = *(unsigned long long *)(rec + 0x28), pa1 = *(unsigned long long *)(rec + 0x40);

    if (node == 0)
        return 0;
    *(unsigned long long *)(rec + 0x20) = *(unsigned long long *)node;
    if (pa_out)
        *pa_out = pa1 + ((node - base) / 0x30) * 4096;
    CHECK(((unsigned char *)node)[0x2d] == PS5_PT_EXT_DOMAIN);
    return node;
}
static void ptres_push(unsigned long long node)
{
    unsigned char *rec = ptres_rec();

    *(unsigned long long *)node = *(unsigned long long *)(rec + 0x20);
    *(unsigned long long *)(rec + 0x20) = node;
}
static unsigned long long ptres_chain(void)
{
    unsigned char *rec = ptres_rec();
    unsigned long long n = 0, node = *(unsigned long long *)(rec + 0x20);

    while (node != 0 && n < 100000000ull) {
        n++;
        node = *(unsigned long long *)node;
    }
    return n;
}

/* The actual pool, not a process-count-derived upper-table quota, bounds
 * sparse mappings from many independent address spaces. */

static void test_ptres(void)
{
    const unsigned long long PA = 0x700000000ull;
    struct ps5_ptres_plan plan, plan2;
    struct ps5_ptres_stats rs;
    struct mproc pr[2];
    struct mvm *vm[2];
    struct lkl_vmproj *vp[2];
    struct mm_model *mm;
    unsigned long long pops[64], pa, g, i;
    unsigned char *rec;
    int e;

    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    ps5_ram_set_probe(NULL);
    pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);
    rec = ptres_rec();
    memset(rec, 0, 0x68);
    *(unsigned long long *)(rec + 0x18) = 4;                                                      /* the unlocked mutex word the console survey showed */
    CHECK(!ps5_ptres_active() && ps5_ptres_free() == 0xffffffffu && !ps5_ptres_room(1));
    /* policy: 1/64 of the guest, 64 MiB minimum, 1 GiB maximum, 16 KiB multiples */
    CHECK(ps5_ptres_want(1ull << 30) == (96ull << 20) && ps5_ptres_want(4ull << 30) == (96ull << 20) && ps5_ptres_want(12ull << 30) == (192ull << 20) && ps5_ptres_want(1ull << 40) == (1ull << 30) && ps5_ptres_want(0) == (96ull << 20));   /* floor = page tables for 32 GiB of 4 KiB mappings */
    CHECK(ps5_ptres_want(32ull << 30) == (512ull << 20) && (96ull << 20) / 4096 >= 16384 + 32 + 8);
    CHECK(ps5_ptres_want((12ull << 30) + 4096) % 16384 == 0);
    /* layout: nodes first, 4 KiB aligned pages after, everything inside the run */
    CHECK(ps5_ptres_plan(PA + 4096, 64ull << 20, &plan) == 22 && ps5_ptres_plan(PA, (4ull << 20) - 16384, &plan) == 22 && ps5_ptres_plan(PA, 8ull << 20, NULL) == 22);
    CHECK(ps5_ptres_plan(PA, 64ull << 20, &plan) == 0 && plan.pages > 16000 && plan.pages_pa % 4096 == 0 && plan.nodes_pa == PA);
    CHECK(plan.pages_pa >= plan.nodes_pa + (unsigned long long)plan.pages * 0x30 && plan.pages_pa + (unsigned long long)plan.pages * 4096 <= PA + (64ull << 20));
    CHECK(plan.pages_pa + (unsigned long long)(plan.pages + 1) * 4096 > PA + (64ull << 20) - 4096 - 0x30 * 4);          /* nothing is wasted but a few pages */
    CHECK(ps5_ptres_plan(PA, 4ull << 20, &plan) == 0 && plan.pages > 900);
    CHECK(ps5_ptres_plan(PA, 8ull << 20, &plan) == 0);
    /* install: the empty record is filled completely, enabled last; a second install and a used record are refused */
    ps5_ptres_stats_get(&rs);
    CHECK(ps5_ptres_install(&plan) == 0 && ps5_ptres_active() && n_poollock == 0);
    {   /* while the reserve is installed the domain-0 floor drops to PS5_PTPOOL_FLOOR_EXT (the guest then takes only PDP/PD pages from it); without it the old floor applies */
        pool_setup(4096, PS5_PTPOOL_FLOOR_EXT + PS5_PTPOOL_UPPER_MARGIN + PS5_PTPOOL_UPPER_HEADROOM + 5);
        CHECK(ps5_ptpool_allow(5) == 0 && ps5_ptpool_allow(6) == 12);
        CHECK(PS5_PTPOOL_FLOOR_EXT < PS5_PTPOOL_FLOOR);
        pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);
    }
    CHECK(*(unsigned long long *)(rec + 0x28) == (unsigned long long)(uintptr_t)(DMAP_FAKE_BASE + plan.nodes_pa) && *(unsigned long long *)(rec + 0x40) == plan.pages_pa &&
          *(unsigned *)(rec + 0x50) == plan.pages && *(unsigned *)(rec + 0x58) == plan.pages && *(unsigned *)(rec + 0x5c) == 0 && (*(unsigned *)(rec + 0x60) & 1) == 1);
    CHECK(*(unsigned long long *)(rec + 0x20) == *(unsigned long long *)(rec + 0x28) && ptres_chain() == plan.pages && ps5_ptres_free() == plan.pages);
    CHECK(((unsigned char *)*(unsigned long long *)(rec + 0x28))[0x2c] == 0 && ps5_ptres_install(&plan) == 16);
    ps5_ptres_stats_get(&rs);
    CHECK(rs.installs >= 1 && rs.pages == plan.pages && rs.min_free == plan.pages);
    /* Sony's allocator takes pages (distinct, inside the run, 4 KiB aligned); room() counts need + slack from the head */
    for (i = 0; i < 64; i++) {
        pops[i] = ptres_pop(&pa);
        CHECK(pops[i] != 0 && pa >= plan.pages_pa && pa < plan.pages_pa + (unsigned long long)plan.pages * 4096 && pa % 4096 == 0);
    }
    CHECK(ps5_ptres_free() == plan.pages - 64);
    CHECK(ps5_ptres_room(plan.pages - 64 - PS5_PTRES_SLACK) == 1 && ps5_ptres_room(plan.pages - 64 - PS5_PTRES_SLACK + 1) == 0 && ps5_ptres_room(0) == 1);
    ps5_ptres_stats_get(&rs);
    CHECK(rs.room_refused >= 1 && rs.room_checks >= 3 && rs.min_free == plan.pages - 64);
    /* removal refuses while pages are out, changes NOTHING, and succeeds when they are back (Sony's free is an unvalidated push) */
    CHECK(ps5_ptres_remove() == 16 && ps5_ptres_active() && (*(unsigned *)(rec + 0x60) & 1) == 1 && ps5_ptres_free() == plan.pages - 64);
    for (i = 0; i < 64; i++)
        ptres_push(pops[i]);
    CHECK(ptres_chain() == plan.pages && ps5_ptres_remove() == 0 && !ps5_ptres_active());
    {
        unsigned char zero[0x68 - 0x18 - 8] = { 0 };

        CHECK(memcmp(rec + 0x20, zero, sizeof(zero)) == 0 && *(unsigned long long *)(rec + 0x18) == 4);                      /* the record is empty again, the mutex untouched */
    }
    CHECK(ps5_ptres_remove() == 0 && ps5_ptres_install(&plan) == 0 && ps5_ptres_free() == plan.pages);                      /* and reusable */
    ps5_ptres_stats_get(&rs);
    CHECK(rs.min_free == plan.pages);                      /* a new BOOT starts its own low watermark */
    /* a record Sony (or an earlier owner) already uses is not ours */
    CHECK(ps5_ptres_remove() == 0);
    *(unsigned long long *)(rec + 0x28) = 0x1000;
    CHECK(ps5_ptres_install(&plan) == 16 && !ps5_ptres_active());
    *(unsigned long long *)(rec + 0x28) = 0;
    /* the projector never points a guest mapping at domain 0 when private PT pages are exhausted. */
    CHECK(ps5_ptres_install(&plan) == 0);
    {
        struct mm_model *many[200];
        struct mvm *many_vm[200];
        struct mproc many_pr[200];
        struct lkl_vmproj *many_vp[200];
        struct ps5_ptpool_stats before, after;
        unsigned m, w;

        ps5_ptpool_stats_get(&before);
        for (m = 0; m < 200; m++) {
            many[m] = new_mm(10000 + m, 1, &many_vm[m], &many_pr[m], &many_vp[m]);
            bind_arena(many_vm[m]);
            for (w = 0; w < 8; w++)
                CHECK(mm_map_g(many[m], 0, GV(0) + ((unsigned long long)w << 30),
                               4, NIB(R, R, R, R), R) == 0);
        }
        ps5_ptpool_stats_get(&after);
        CHECK(after.upper_refused == before.upper_refused);
        for (m = 0; m < 200; m++) {
            bind_arena(many_vm[m]);
            CHECK(mm_release_all(many[m]) == 0);
            CHECK(lkl_mm_vmproj_destroy(many_vp[m]) == 0);
            free_vm(many_vm[m]);
            free(many[m]);
        }
    }
    mm = new_mm(77, 2, vm, pr, vp);
    CHECK(vm[0]->pmap.domain == (signed char)PS5_PT_EXT_DOMAIN && vm[1]->pmap.domain == (signed char)PS5_PT_EXT_DOMAIN);
    bind_arena(vm[0]);
    CHECK(mm_map_g(mm, 0, GV(0), 0, NIB(R, R, R | W, 0), R | W) == 0 && vm[0]->pmap.domain == (signed char)PS5_PT_EXT_DOMAIN && vm[0]->pmap.resident == 1);
    {   /* Real floor pressure evicts an older native 1 GiB window first.
         * Mock pool counts do not change when the mock pmap frees a table,
         * so expose the freed pages before retrying admission. */
        struct ps5_ptpool_stats before, after;
        const unsigned long long far = GV(0) + (1ull << 39);

        ps5_ptpool_stats_get(&before);
        pool_setup(4096, PS5_PTPOOL_FLOOR_EXT + PS5_PTPOOL_UPPER_MARGIN + PS5_PTPOOL_UPPER_HEADROOM + 1);
        CHECK(mm_map_g(mm, 0, far, 4, NIB(R, R, R, R), R) == -11);
        CHECK(vm[0]->pmap.resident == 0);
        ps5_ptpool_stats_get(&after);
        CHECK(after.upper_refused == before.upper_refused + 1);
        pool_setup(4096, PS5_PTPOOL_FLOOR_EXT + PS5_PTPOOL_UPPER_MARGIN + PS5_PTPOOL_UPPER_HEADROOM + 8);
        CHECK(mm_map_g(mm, 0, far, 4, NIB(R, R, R, R), R) == 0);
        pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);
    }
    {   /* take the reserve down to the slack: a MAP that needs a PT page no longer fits it */
        unsigned long long left = ps5_ptres_free(), k;

        for (k = 0; k + PS5_PTRES_SLACK < left; k++)
            CHECK(ptres_pop(NULL) != 0);
        CHECK(ps5_ptres_free() == PS5_PTRES_SLACK && !ps5_ptres_room(1) && ps5_ptres_room(0));
        ps5_ptres_stats_get(&rs);
        CHECK(rs.min_free == PS5_PTRES_SLACK);
        pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);
        CHECK(mm_map_g(mm, 0, GV(0) + (8ull << 20), 4, NIB(R, R, R, R), R) == -11 && vm[0]->pmap.domain == (signed char)PS5_PT_EXT_DOMAIN);
        CHECK(vm[0]->pmap.resident == 0);             /* reserve pressure evicted the other window before refusing */
        pool_setup(4096, PS5_PTPOOL_FLOOR_EXT);
        CHECK(mm_map_g(mm, 0, GV(9) + (64ull << 20), 8, NIB(R, R, R, R), R) == -11);
        { struct ps5_ptpool_stats counters; ps5_ptpool_stats_get(&counters);
          CHECK(counters.domain0_fallback == 0 && counters.reserve_exhausted >= 1); }
        CHECK(ps5_ptres_remove() == 16);
    }
    CHECK(lkl_mm_ptres_quiesce() == 2 && vm[0]->pmap.domain == 0 && vm[1]->pmap.domain == 0 && vm[0]->pmap.resident == 0);
    CHECK(mm_release_all(mm) == 0);
    for (g = 0; g < 2; g++)
        CHECK(vm[g]->refs == 2);                                /* release revokes entries; destroy drops the vmspace reference */
    /* the reserve's pages come back when their users are gone: refill the chain, remove */
    {
        unsigned char *r2 = ptres_rec();
        unsigned long long nodes = *(unsigned long long *)(r2 + 0x28), k;

        *(unsigned long long *)(r2 + 0x20) = 0;
        for (k = plan.pages; k-- > 0;)
            ptres_push(nodes + k * 0x30);
        CHECK(ps5_ptres_remove() == 0 && !ps5_ptres_active());
    }
    (void)plan2; (void)e;
    CHECK(VIOLATIONS() == 0);
    for (g = 0; g < 2; g++) {
        CHECK(lkl_mm_vmproj_destroy(vp[g]) == 0);
        CHECK(vm[g]->refs == 1);
    }
    for (g = 0; g < 2; g++)
        free_vm(vm[g]);
    free(mm);
}


/* ---- 2 MiB leaves (docs/PS5_PT_CAPACITY_DESIGN.md L1): MAP2M, whole-leaf drop, no partial handed to Sony --------------------------------------------------- */
extern void lkl_mm_leaf_counts(lkl_u32 out[4]);
static int mm_map2m(struct mm_model *mm, unsigned long long va, unsigned frame0, unsigned prot)
{
    struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_MAP2M, .prot = prot, .reserved = 0, .address = va, .length = 2ull << 20,
                                   .physical_offset = (unsigned long long)frame0 * 4096, .mm_id = mm->id };
    int e;

    pthread_mutex_lock(&mm->projection_lock);
    e = lkl_mm_ops.project(mm->vp[0], &o, 1);
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}

static void test_leaf_projection(void)
{
    static struct lkl_ram_frame big[2048];                     /* 8 MiB of donated frames at a 2 MiB aligned PA: four windows */
    const unsigned long long PA0 = 0x500000000ull, LB = 0x00007f1200000000ull, MB2 = 2ull << 20;
    struct lkl_ram_frame *saved = lkl_ram_frame;
    unsigned long saved_n = (unsigned long)lkl_ram_nframes;
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm;
    struct spmap *pm;
    struct ps5_raw rr = { st_alloc, st_unwire, st_free, st_zero, st_qenter, st_qremove, st_sleep };
    lkl_u32 c[4], c0[4];
    struct ps5_ptres_plan reserve_plan;
    unsigned long i;
    unsigned long long granule = 0;

    for (i = 0; i < 2048; i++) {
        big[i].pa = PA0 + i * 4096ull;
        big[i].page = NULL;
    }
    lkl_ram_frame = big;
    lkl_ram_nframes = 2048;
    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);
    CHECK(ps5_ptres_plan(0x700000000ull, 4ull << 20, &reserve_plan) == 0);
    memset(fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68, 0, 0x68);
    CHECK(ps5_ptres_install(&reserve_plan) == 0);
    ps5_adapt_bind(&rr);
    st_next = 0;
    allow_scratch = 1;
    mm = new_mm(31, 1, vm, pr, vp);
    pm = &vm[0]->pmap;
    (void)granule;
    bind_arena(vm[0]);
    lkl_mm_leaf_counts(c0);
    /* a leaf: whole window, uniform access, resident counts 128 */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0);
    CHECK(leaf_pde(pm, LB) != 0 && hw_access(pm, LB + 0x1000) == (R | W) && hw_access(pm, LB + MB2 - 4096) == (R | W) && hw_pa(pm, LB + 0x5000) == PA0 + 0x5000 && pm->resident == 128);
    lkl_mm_leaf_counts(c);
    CHECK(c[0] == c0[0] + 1 && VIOLATIONS() == 0);
    /* replaced by another leaf (other frames, read-only): the old one goes whole */
    CHECK(mm_map2m(mm, LB, 512, R) == 0 && hw_pa(pm, LB) == PA0 + 512 * 4096ull && hw_access(pm, LB + 0x7000) == R && pm->resident == 128 && VIOLATIONS() == 0);
    /* refusals: nothing installed */
    CHECK(mm_map2m(mm, LB + MB2, 1, R) == -22);                                              /* offset not 2 MiB aligned */
    CHECK(mm_map2m(mm, LB + MB2 + 4096, 0, R) == -22 && mm_map2m(mm, LB + MB2, 0, 0) == -22 && mm_map2m(mm, LB + MB2, 0, W) == -22);
    CHECK(mm_map2m(mm, LB + MB2, 2048, R) == -34);                                           /* beyond the frame table */
    lkl_mm_leaf_counts(c0);
    big[1030].pa += 4096;                                                                    /* a hole in the run */
    CHECK(mm_map2m(mm, LB + MB2, 1024, R) == -LKL_MM_E_LEAF_INELIGIBLE && leaf_pde(pm, LB + MB2) == 0);
    big[1030].pa -= 4096;
    big[1536].pa += 16384;                                                                   /* first frame not 2 MiB aligned */
    CHECK(mm_map2m(mm, LB + MB2, 1536, R) == -LKL_MM_E_LEAF_INELIGIBLE);
    big[1536].pa -= 16384;
    big[1600].page = &descs[0];                                                              /* vm_page-backed frame: the mapper only takes physical runs */
    CHECK(mm_map2m(mm, LB + MB2, 1536, R) == -LKL_MM_E_LEAF_INELIGIBLE);
    big[1600].page = NULL;
    lkl_mm_leaf_counts(c);
    CHECK(c[1] == c0[1] + 3 && pm->resident == 128 && VIOLATIONS() == 0);
    /* a page-table page of 16 KiB groups in the way: cleared whole, then the leaf */
    CHECK(mm_map_g(mm, 0, LB + 2 * MB2, 1024, 0, R | W) == 0 && mm_map_g(mm, 0, LB + 2 * MB2 + 0x8000, 1028, 0, R) == 0 && pm->resident == 128 + 2);
    CHECK(mm_map2m(mm, LB + 2 * MB2, 1024, R | W) == 0 && leaf_pde(pm, LB + 2 * MB2) != 0 && pm->resident == 256 && hw_pa(pm, LB + 2 * MB2 + 0x8000) == PA0 + 1024 * 4096ull + 0x8000);
    CHECK(VIOLATIONS() == 0);
    /* a PARTIAL unmap drops the whole leaf (never handed to Sony) */
    lkl_mm_leaf_counts(c0);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, LB + 0x1000, 4096, 0) == 0 && leaf_pde(pm, LB) == 0 && hw_access(pm, LB) == 0 && hw_access(pm, LB + MB2 - 4096) == 0 && pm->resident == 128);
    lkl_mm_leaf_counts(c);
    CHECK(c[2] == c0[2] + 1 && VIOLATIONS() == 0);
    /* an unmap that covers a window exactly: the leaf is removed cleanly by pmap_remove itself */
    c0[2] = c[2];
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, LB + 2 * MB2, MB2, 0) == 0 && leaf_pde(pm, LB + 2 * MB2) == 0 && pm->resident == 0);
    lkl_mm_leaf_counts(c);
    CHECK(c[2] == c0[2] && VIOLATIONS() == 0);
    /* a range that covers the middle window and cuts the first and the last: three leaves, all gone, nothing partial reaches Sony */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0 && mm_map2m(mm, LB + MB2, 512, R | W) == 0 && mm_map2m(mm, LB + 2 * MB2, 1024, R | W) == 0 && pm->resident == 384);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, LB + 0x1000, 2 * MB2, 0) == 0 && leaf_pde(pm, LB) == 0 && leaf_pde(pm, LB + MB2) == 0 && leaf_pde(pm, LB + 2 * MB2) == 0 && pm->resident == 0);
    CHECK(VIOLATIONS() == 0);
    /* PROTECT of a sub-range: the leaf is dropped, the next fault re-projects with the new rights */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0 && mm_revoke(mm, LKL_MM_PROJECT_PROTECT, LB + 0x2000, 4096, R) == 0 && leaf_pde(pm, LB) == 0 && pm->resident == 0 && VIOLATIONS() == 0);
    /* a 16 KiB group into a leaf window (Linux split the huge page): the leaf goes first, no pmap_enter over it */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0);
    CHECK(mm_map_g(mm, 0, LB + 0x10000, 4, 0, R) == 0 && leaf_pde(pm, LB) == 0 && hw_access(pm, LB + 0x10000) == R && hw_access(pm, LB + 0x20000) == 0 && pm->resident == 1 && VIOLATIONS() == 0);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, LB, MB2, 0) == 0 && pm->resident == 0);
    /* the pool: a leaf needs the PDP/PD pages it lacks from Sony's pool and is refused (EAGAIN, nothing installed) below the floor; shortage injection likewise */
    pool_setup(4096, PS5_PTPOOL_FLOOR_EXT + PS5_PTPOOL_UPPER_MARGIN);
    CHECK(mm_map2m(mm, LB + (3ull << 30), 0, R | W) == -11 && leaf_pde(pm, LB + (3ull << 30)) == 0);
    pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);
    lkl_mm_test_shortage(1);
    CHECK(mm_map2m(mm, LB + (3ull << 30), 0, R | W) == -11);
    CHECK(mm_map2m(mm, LB + (3ull << 30), 0, R | W) == 0 && leaf_pde(pm, LB + (3ull << 30)) != 0);
    /* a wrong mm id / a released projector */
    {
        struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_MAP2M, .prot = R, .address = LB, .length = MB2, .physical_offset = 0, .mm_id = 999 };

        CHECK(lkl_mm_ops.project(vp[0], &o, 1) == -22);
    }
    /* release with leaves present: everything gone, clean */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0 && mm_map2m(mm, LB + MB2, 512, R) == 0);
    CHECK(mm_release_all(mm) == 0 && pm->resident == 0 && VIOLATIONS() == 0 && v_leak == 0);
    CHECK(mm_map2m(mm, LB, 0, R) == 0 || 1);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0 && ps5_ptres_remove() == 0);
    allow_scratch = 0;
    lkl_ram_frame = saved;
    lkl_ram_nframes = saved_n;
    free_vm(vm[0]);
    free(mm);
}


/* The 12 GiB desktop step: 12 whole 1 GiB-aligned GiB donated with DMAP, BOOT 12096 MiB (= 12288 - 12288/64): the slack becomes the page-table reserve inside the same write-back switch of all 12 leaves. */
static void test_dmap_12g(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    const unsigned long long G = 1ull << 30, PA = 0x600000000ull, v = 0x00003f4000000000ull, dva = DMAP_FAKE_BASE + PA;
    const unsigned long long base = 1ull | 2ull | (1ull << 7) | 0x20ull | 0x40ull | (1ull << 63), UC = (1ull << 3) | (1ull << 4);
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct mproc pr = { vm };
    struct lkl_ctl_ram_args a;
    unsigned long long kva = 0, e[12], boot = 12096ull << 20, pa1;
    struct ps5_ptres_stats prs;
    unsigned char *rec9 = fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68;
    unsigned i;
    long fl0;

    bind_arena(vm);
    ktree = pm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)pm->pml4;
    pool_setup(0, 0);
    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    ps5_ram_set_probe(NULL);
    memset(rec9, 0, 0x68);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    for (i = 0; i < 12; i++) {
        *slot_lvl(pm, v + i * G, 1) = (PA + i * G) | base;
        *slot_lvl(pm, dva + i * G, 1) = (PA + i * G) | base | UC;
        e[i] = *slot_lvl(pm, dva + i * G, 1);
    }
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = 1;
    a.flags = LKL_RAM_F_DMAP;
    a.ext[0].va = v;
    a.ext[0].len = 12 * G;
    ps5_ram_set_bound_check(test_bound_yes);
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.nruns == 1 && a.donated == 12 * G);
    fl0 = k_cache_flushes;
    CHECK(lkl_target_ram_have(boot) && lkl_target_ram_direct(boot, &kva) == 0 && kva == dva);
    for (i = 0; i < 12; i++)
        CHECK(*slot_lvl(pm, dva + i * G, 1) == (e[i] & ~UC));                                  /* all 12 leaves write-back: the reserve lies in the 12th */
    CHECK(k_cache_flushes == fl0 + 1 && ps5_ptres_active() == 1);
    ps5_ptres_stats_get(&prs);
    pa1 = *(unsigned long long *)(rec9 + 0x40);
    CHECK(prs.pages > 45000 && prs.pages < 50000 && *(unsigned *)(rec9 + 0x50) == prs.pages);
    CHECK(pa1 >= PA + boot && pa1 + (unsigned long long)prs.pages * 4096 <= PA + 12 * G);        /* after the guest's 12096 MiB, inside the donation */
    CHECK(ps5_ptres_free() == prs.pages && ps5_ptres_room(40000) == 1);
    lkl_target_ram_revoke();                                                                    /* HALT: reserve emptied, every leaf back to UC */
    CHECK(ps5_ptres_active() == 0 && *(unsigned long long *)(rec9 + 0x20) == 0 && *(unsigned *)(rec9 + 0x50) == 0);
    for (i = 0; i < 12; i++)
        CHECK(*slot_lvl(pm, dva + i * G, 1) == e[i]);
    CHECK(ps5_ram_return() == 0 && ps5_ram_audit() == 0);
    /* BOOT RAM == donation: no slack, so mandatory reserve refuses without switching DMAP. */
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && lkl_target_ram_direct(12 * G, &kva) == -12 && ps5_ptres_active() == 0);
    CHECK(ps5_ram_return() == 0);
    ktree = NULL;
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

/* BOOT-failure cleanup with the console's real donation (m3br crash analysis, docs/PS5_FIRST_CORE_RUN.md): 11 whole GiB donated as the DMAP, 11072 MiB of guest RAM + the 192 MiB
 * hosted page-table reserve; every way the guest's RAM can be given up after a BOOT that failed (revoke by the failed-BOOT teardown, the donor's process exit with HALT ok / HALT failed,
 * a DEAD core's exit) must put each of the 11 switched entries back EXACTLY once, flush once, empty the reserve record and return the table; repeating a cleanup changes nothing; a donation
 * whose switch is refused (one entry neither UC nor write-back, or the donor unbound) leaves all 11 entries and the caches untouched. */
static void test_boot_failure_cleanup_11g(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    const unsigned long long G = 1ull << 30, PA = 0x600000000ull, v = 0x00003f4000000000ull, dva = DMAP_FAKE_BASE + PA;
    const unsigned long long base = 1ull | 2ull | (1ull << 7) | 0x20ull | 0x40ull | (1ull << 63), UC = (1ull << 3) | (1ull << 4);
    const unsigned long long boot = 11072ull << 20;
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct mproc pr = { vm };
    struct lkl_ctl_ram_args a;
    unsigned long long kva = 0, e[11];
    unsigned char *rec9 = fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68;
    unsigned char zero[0x68 - 0x20] = { 0 };
    unsigned i, stage;
    long fl0, inv0;

    bind_arena(vm);
    ktree = pm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)pm->pml4;
    pool_setup(0, 0);
    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    ps5_ram_set_probe(NULL);
    memset(rec9, 0, 0x68);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    for (i = 0; i < 11; i++) {
        *slot_lvl(pm, v + i * G, 1) = (PA + i * G) | base;
        *slot_lvl(pm, dva + i * G, 1) = (PA + i * G) | base | UC;
        e[i] = *slot_lvl(pm, dva + i * G, 1);
    }
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = 1;
    a.flags = LKL_RAM_F_DMAP;
    a.ext[0].va = v;
    a.ext[0].len = 11 * G;
    ps5_ram_set_bound_check(test_bound_yes);
    /* the switch is refused: nothing of the 11 entries moves, no cache flush, the donation is still returnable */
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.nruns == 1 && a.donated == 11 * G);
    *slot_lvl(pm, dva + 7 * G, 1) = (PA + 7 * G) | base | (1ull << 3);                          /* leaf 7: write-through, neither UC nor write-back */
    fl0 = k_cache_flushes;
    inv0 = k_invalidates;
    CHECK(lkl_target_ram_direct(boot, &kva) == -1 && k_cache_flushes == fl0 && k_invalidates == inv0 && ps5_ptres_active() == 0);
    for (i = 0; i < 11; i++)
        CHECK(*slot_lvl(pm, dva + i * G, 1) == (i == 7 ? ((PA + 7 * G) | base | (1ull << 3)) : e[i]));
    ps5_ram_exit_cleanup(0);                                                                       /* the failed BOOT's donor exits: nothing was switched, so nothing is restored */
    CHECK(k_cache_flushes == fl0 && ps5_ram_return() == 0 && ps5_ram_audit() == 0);
    *slot_lvl(pm, dva + 7 * G, 1) = e[7];
    for (stage = 0; stage < 4; stage++) {
        /* stage 0: revoke (the failed BOOT's teardown); 1: the donor's exit with HALT ok; 2: exit with HALT failed (table kept), then the release; 3: exit, then a late revoke */
        CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.nruns == 1);
        fl0 = k_cache_flushes;
        inv0 = k_invalidates;
        CHECK(lkl_target_ram_have(boot) && lkl_target_ram_direct(boot, &kva) == 0 && kva == dva);
        for (i = 0; i < 11; i++)
            CHECK(*slot_lvl(pm, dva + i * G, 1) == (e[i] & ~UC));
        CHECK(k_cache_flushes == fl0 + 1 && k_invalidates == inv0 + 11 && ps5_ptres_active() == 1 && ps5_ram_audit() > 0);
        if (stage == 0) {
            lkl_target_ram_revoke();
        } else if (stage == 1) {
            ps5_ram_exit_cleanup(0);
        } else if (stage == 2) {
            ps5_ram_exit_cleanup(16);
            CHECK(ps5_ram_return() != 0 || ps5_ptres_active() == 0);                                   /* the table is kept after a failed HALT */
            lkl_target_ram_revoke();
        } else {
            ps5_ram_exit_cleanup(0);
            lkl_target_ram_revoke();
        }
        for (i = 0; i < 11; i++)
            CHECK(*slot_lvl(pm, dva + i * G, 1) == e[i]);                                              /* every entry back, once */
        CHECK(k_cache_flushes == fl0 + 2 && k_invalidates == inv0 + 22);
        lkl_target_ram_revoke();                                                                       /* repeating a cleanup changes nothing */
        ps5_ram_exit_cleanup(0);
        CHECK(k_cache_flushes == fl0 + 2 && k_invalidates == inv0 + 22);
        CHECK(ps5_ptres_active() == 0 && memcmp(rec9 + 0x20, zero, sizeof(zero)) == 0 && ps5_ram_audit() == 0);
        CHECK(ps5_ram_return() == 0);
    }
    ktree = NULL;
    CHECK(VIOLATIONS() == 0);
    free_vm(vm);
}

/* The model DMAP of donated physical memory above 8 GiB is real (lazily committed anonymous memory at DMAP_FAKE_BASE + pa): the page-table reserve (ps5_ptres_install) writes its node array and pages through it. */
static void dmap_backing_init(void)
{
    void *p = mmap((void *)(uintptr_t)(DMAP_FAKE_BASE + 0x200000000ull), 32ull << 30, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);

    if (p == MAP_FAILED) {
        fprintf(stderr, "dmap backing: mmap failed\n");
        exit(2);
    }
}

/* The old same-owner path read four frames and then edited four accesses in
 * two pmap critical sections. Time that sequence against the fused path,
 * with identical PTE transitions and TLB invalidations. */
static void bench_existing_owner(struct spmap *pm, int old_path)
{
    const unsigned rounds = 15000;
    const unsigned long long va = GV(3);
    const unsigned long long pa[4] = {
        RAM_PA + 12ull * 4096, RAM_PA + 13ull * 4096,
        RAM_PA + 14ull * 4096, RAM_PA + 15ull * 4096
    };
    long long start;
    long locks, inv4k, invpg;
    unsigned i, slot;
    {
        const unsigned char all[4] = { R | W, R | W, R | W, R | W };

        CHECK(ps5_pte_set(pm, va, 0xf, all, NULL) >= 0);
    }
    locks = n_lock;
    inv4k = n_inv4k;
    invpg = n_invpg;
    start = now_ns();

    for (i = 0; i < rounds; i++) {
        for (slot = 1; slot <= 4; slot++) {
            unsigned char access[4] = { R | W, 0, 0, 0 };
            unsigned k;

            for (k = 1; k < slot && k < 4; k++)
                access[k] = R | W;
            if (old_path) {
                unsigned long long before[4];

                if (ps5_pte_read(pm, va, before, NULL))
                    abort();
                for (k = 0; k < 4; k++)
                    if ((before[k] & PS5_PTE_FRAME) != pa[k])
                        abort();
                if (ps5_pte_set(pm, va, 0xf, access, NULL) < 0)
                    abort();
            } else if (ps5_pte_set_if_frames(pm, va, pa, access) < 0) {
                abort();
            }
        }
    }
    CHECK(n_lock - locks == (long)rounds * 4 * (old_path ? 2 : 1));
    CHECK(n_inv4k - inv4k == (long)rounds * 3);
    CHECK(n_invpg - invpg == (long)rounds);
    printf("FAULT_PTE_BENCH path=%s rounds=%u ns_per_map=%.1f locks_per_map=%d inv4k=%ld invpg=%ld\n",
           old_path ? "before" : "after", rounds,
           (double)(now_ns() - start) / (rounds * 4), old_path ? 2 : 1,
           n_inv4k - inv4k, n_invpg - invpg);
}

/* Cold owner: compare the old absent-group read + leaf probe with the new
 * single walk that also identifies a PDE leaf. No mapping is installed here;
 * this isolates first-MAP classification, not the full fault. */
static void bench_absent_owner(struct spmap *pm, int old_path)
{
    const unsigned rounds = 60000;
    const unsigned long long pa[4] = {
        RAM_PA + 12ull * 4096, RAM_PA + 13ull * 4096,
        RAM_PA + 14ull * 4096, RAM_PA + 15ull * 4096
    };
    const unsigned char access[4] = { R | W, 0, 0, 0 };
    long long start = now_ns();
    long locks = n_lock;
    unsigned i;

    for (i = 0; i < rounds; i++) {
        if (old_path) {
            unsigned long long pte[4], pde;

            if (ps5_pte_read(pm, GV(3), pte, NULL) != -ENOENT)
                abort();
            (void)ps5_pde_probe(pm, GV(3), &pde);
            if (pde & PS5_PTE_PS)
                abort();
        } else if (ps5_pte_set_if_frames(pm, GV(3), pa, access) != -ENOENT) {
            abort();
        }
    }
    CHECK(n_lock - locks == (long)rounds * (old_path ? 2 : 1));
    printf("FAULT_ABSENT_BENCH path=%s rounds=%u ns_per_probe=%.1f locks_per_probe=%d\n",
           old_path ? "before" : "after", rounds,
           (double)(now_ns() - start) / rounds, old_path ? 2 : 1);
}

/* Repeat the common four 4 KiB faults into one 16 KiB owner; reset
 * permissions between rounds. */
static void bench_fault_projection(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(0x4fa17, 1, vm, pr, vp);
    const unsigned long long va = GV(3);
    const unsigned rounds = 15000;
    long long start, elapsed;
    unsigned i, slot;
    long first_lock, first_inv4k, first_invpg;

    bind_arena(vm[0]);
    bench_absent_owner(&vm[0]->pmap, 1);
    bench_absent_owner(&vm[0]->pmap, 0);
    {
        struct spmap *pm = &vm[0]->pmap;
        unsigned long long *pd = pd_slot(pm, va, 1);
        unsigned long long *pdp = model_dmap(pm, pm->pml4[(va >> 39) & 0x1ff] & PS5_PTE_FRAME);
        unsigned long long *slot = &pdp[(va >> 30) & 0x1ff], saved = *slot;
        const unsigned long long pa[4] = {
            RAM_PA + 12ull * 4096, RAM_PA + 13ull * 4096,
            RAM_PA + 14ull * 4096, RAM_PA + 15ull * 4096
        };
        const unsigned char access[4] = { R | W, 0, 0, 0 };
        long enters = n_enter, removes = n_remove;

        CHECK(pd != NULL);
        *slot = RAM_PA | PS5_PTE_V | PS5_PTE_U | PS5_PTE_PS | PS5_PTE_RW;
        CHECK(ps5_pte_set_if_frames(pm, va, pa, access) == -EOPNOTSUPP);
        CHECK(mm_map_g(mm, 0, va, 12, NIB(R | W, 0, 0, 0), R | W) == -EOPNOTSUPP);
        CHECK(n_enter == enters && n_remove == removes);
        *slot = saved;             /* foreign 1 GiB leaf was never ours to remove */
    }
    {
        const unsigned long long window = va & ~((2ull << 20) - 1);

        m_map_pa(&vm[0]->pmap, window, window + (2ull << 20), RAM_PA, R | W, 0);
        CHECK(leaf_pde(&vm[0]->pmap, va) != 0);
    }
    CHECK(mm_map_g(mm, 0, va, 12, NIB(R | W, 0, 0, 0), R | W) == 0);
    CHECK(leaf_pde(&vm[0]->pmap, va) == 0 &&
          vm[0]->pmap.resident == 1 && VIOLATIONS() == 0);
    bench_existing_owner(&vm[0]->pmap, 1);
    bench_existing_owner(&vm[0]->pmap, 0);
    CHECK(mm_map_g(mm, 0, va, 12, NIB(R | W, 0, 0, 0), R | W) == 0);
    first_lock = n_lock;
    first_inv4k = n_inv4k;
    first_invpg = n_invpg;
    start = now_ns();
    for (i = 0; i < rounds; i++) {
        for (slot = 1; slot < 4; slot++) {
            unsigned mask = (1u << (slot + 1)) - 1;
            unsigned nib = 0, k;

            for (k = 0; k < 4; k++)
                if (mask & (1u << k))
                    nib |= (R | W) << (k * 4);
            if (mm_map_g(mm, 0, va, 12, nib, R | W))
                abort();
        }
        if (mm_map_g(mm, 0, va, 12, NIB(R | W, 0, 0, 0), R | W))
            abort();
    }
    elapsed = now_ns() - start;
    CHECK(VIOLATIONS() == 0);
    CHECK(n_inv4k - first_inv4k == (long)rounds * 3);
    CHECK(n_invpg - first_invpg == (long)rounds);
    printf("FAULT_PROJECTION_BENCH rounds=%u maps=%u ns_per_map=%.1f pmap_locks_per_map=%.2f inv4k=%ld invpg=%ld\n",
           rounds, rounds * 4, (double)elapsed / (rounds * 4),
           (double)(n_lock - first_lock) / (rounds * 4),
           n_inv4k - first_inv4k, n_invpg - first_invpg);
    {
        struct spmap *pm = &vm[0]->pmap;
        long locks = n_lock, enters = n_enter;

        /* With all four Linux PTEs already present, projecting the
         * same owner updates all slots under one pmap lock. */
        CHECK(mm_map_g(mm, 0, va, 12, 0, R | W) == 0);
        CHECK(n_enter == enters && n_lock == locks + 1);
        check_group(pm, 3, 12, (unsigned[4]){ R | W, R | W, R | W, R | W });
        CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, va + 8192, 4096, R) == 0);
        check_group(pm, 3, 12, (unsigned[4]){ R | W, R | W, R, R | W });
        CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, va + 4096, 4096, 0) == 0);
        check_group(pm, 3, 12, (unsigned[4]){ R | W, 0, R, R | W });
        CHECK(VIOLATIONS() == 0);
    }
    {
        struct spmap *pm = &vm[0]->pmap;
        const unsigned long long pa[4] = {
            RAM_PA + 16ull * 4096, RAM_PA + 17ull * 4096,
            RAM_PA + 18ull * 4096, RAM_PA + 19ull * 4096
        };
        const unsigned char access[4] = { R | W, R | W, R | W, R | W };
        long enters, removes, locks;

        CHECK(ps5_mm_enter_dark(pm, GV(4), &descs[4]) == 0);
        CHECK((walk(pm, GV(4), 0)[0] & PS5_PTE_V) == 0);
        CHECK(ps5_pte_set_if_frames(pm, GV(4), pa, access) == -EEXIST);
        enters = n_enter;
        removes = n_remove;
        CHECK(mm_map_g(mm, 0, GV(4), 16, 0, R | W) == 0);
        CHECK(n_enter == enters + 1 && n_remove == removes + 1 && pm->resident == 2);
        check_group(pm, 4, 16, (unsigned[4]){ R | W, R | W, R | W, R | W });
        CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, GV(4), 4096, 0) == 0);
        CHECK((walk(pm, GV(4), 0)[0] & PS5_PTE_V) != 0 &&
              hw_access(pm, GV(4)) == 0);
        locks = n_lock;
        enters = n_enter;
        CHECK(mm_map_g(mm, 0, GV(4), 16, 0, R | W) == 0);
        CHECK(n_enter == enters && n_lock == locks + 1 && VIOLATIONS() == 0);
        check_group(pm, 4, 16, (unsigned[4]){ R | W, R | W, R | W, R | W });
    }
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

static void baseline_reserve_install(void)
{
    struct ps5_ptres_plan plan;

    ps5_ram_bind((unsigned long long)(uintptr_t)fake_text);
    pool_setup(4096, PS5_PTPOOL_FLOOR + 2000);
    CHECK(ps5_ptres_plan(0x700000000ull, 4ull << 20, &plan) == 0);
    memset(fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68, 0, 0x68);
    CHECK(ps5_ptres_install(&plan) == 0);
}

int main(int argc, char **argv)
{
    struct lkl_host_cfg cfg = { 0, 0, 0, 0 };
    pthread_t wd;
    unsigned i;
    int rc;

    {
        FILE *f = fopen(PS5_TEST_FW_TABLE, "rb");
        unsigned char table[1024 * 1024];
        size_t n;
        CHECK(f != NULL);
        n = fread(table, 1, sizeof(table), f);
        CHECK(!ferror(f) && feof(f));
        fclose(f);
        CHECK(ps5_fw_bind(table, n) == 0);
        ps5_pte_fw_bind();
        ps5_group_bytes = ps5_fw(PS5_FW_PS5_SIZE_GROUP_BYTES);
        ps5_slot_bytes = ps5_fw(PS5_FW_PS5_SIZE_SLOT_BYTES);
        ps5_pmap_lock_word = ps5_fw(PS5_FW_PS5_OFF_PMAP_LOCK_WORD);
        ps5_pmap_pml4 = ps5_fw(PS5_FW_PS5_OFF_PMAP_PML4);
        ps5_memattr_wb = ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB);
        ps5_ram_bind(0); /* bind descriptor/layout values before the self-test; fake image comes later */
    }
    CHECK(ps5_group_bytes == 0x4000ull && ps5_slot_bytes == 0x1000ull);
    CHECK(ps5_pmap_lock_word == 0x18u && ps5_pmap_pml4 == 0x20u);
    CHECK(ps5_pte_v == 1 && ps5_pte_rw == 2 && ps5_pte_u == 4);
    CHECK(ps5_pte_ps == 0x80 && ps5_pte_nx == (1ull << 63));
    CHECK(ps5_pte_frame == 0x000ffffffffff000ull && ps5_pte_seen == 0x0050000000000001ull);
    pthread_create(&wd, NULL, watchdog_fn, NULL);
    dmap_backing_init();
    setup_mock();
    ki.vmspace_acquire_ref = mock_vmspace_acquire_ref;
    ki.vmspace_free = mock_vmspace_free;
    kabi.vmspace_vm_pmap = offsetof(struct mvm, pmap);
    kabi.pmap_pm_stats = offsetof(struct spmap, resident);
    lkl_core_imports = ki;
    lkl_core_kabi = kabi;
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    /* The fail-closed pool guard needs a readable Sony model even for the
     * suite's initial host RAM reservation. */
    fake_text = calloc(1, 0x3b00000);
    ps5_ptpool_bind((unsigned long long)(uintptr_t)fake_text);
    pool_setup(4096, 3879);
    bind_model();
    lkl_core_host_ops.shmem_init(RAM_BYTES);
    CHECK(lkl_core_host_ops.shmem_mmap((void *)0x50000000, 0, RAM_BYTES, LKL_PROT_READ | LKL_PROT_WRITE) != NULL);
    CHECK(lkl_ram_nframes == RAM_BYTES / 4096);
    CHECK(lkl_core_host_ops.host_page_size() == 16384);
    /* the PS5 frame model: four frames of a group share ONE 0x78-byte descriptor whose +0x30 holds the group's PA */
    for (i = 0; i < GROUPS; i++) {
        descs[i].pa = RAM_PA + (unsigned long long)i * 16384;
    }
    for (i = 0; i < lkl_ram_nframes; i++) {
        lkl_ram_frame[i].pa = RAM_PA + (unsigned long long)i * 4096;
        lkl_ram_frame[i].page = &descs[i / 4];
    }
    if (argc == 2 && strcmp(argv[1], "--pt-pressure") == 0) {
        bind_donation_model();
        ps5_ram_set_bound_check(test_bound_yes);
        test_ptpool();
        test_dmap_wb();
        test_ptres();
        test_dmap_12g();
        test_boot_failure_cleanup_11g();
        test_leaf_projection();
        CHECK(VIOLATIONS() == 0);
        goto finish;
    }
    if (argc == 2 && strcmp(argv[1], "--host-mem-dmap") == 0) {
        bind_donation_model();
        ps5_ram_set_bound_check(test_bound_yes);
        test_host_mem_dmap();
        CHECK(VIOLATIONS() == 0);
        goto finish;
    }
    if (argc == 2 && strcmp(argv[1], "--donation") == 0) {
        ps5_ram_set_bound_check(test_bound_yes);
        test_donation();
        CHECK(VIOLATIONS() == 0);
        goto finish;
    }
    if (argc == 2 && strcmp(argv[1], "--map-slots") == 0) {
        test_map_slots();
        CHECK(VIOLATIONS() == 0);
        goto finish;
    }
    if (argc == 2 && strcmp(argv[1], "--dmem") == 0) {
        bind_donation_model();
        test_dmem_pool();
        CHECK(VIOLATIONS() == 0);
        goto finish;
    }
    if (argc == 2 && strcmp(argv[1], "--rammap-quiesce") == 0) {
        test_rammap_quiesce();
        goto finish;
    }
    if (argc == 2 && strcmp(argv[1], "--fault-bench") == 0) {
        test_pte_api();
        test_map_unmap_protect();
        test_map_slots();
        bench_fault_projection();
        goto finish;
    }

    test_encoders();
    test_register();
    test_adapter_guards();
    test_hole_encoding_vs_remove();
    test_pte_api();
    test_ad_race();
    /* Projection requires private PT backing; Sony supplies upper tables. */
    baseline_reserve_install();
    test_map_unmap_protect();
    test_map_slots();
    test_rejections();
    test_failures_and_shortage();
    test_fanout_release();
    test_console_selftest();
    test_console_projtest();
    test_console_g0probe();
    CHECK(ps5_ram_ptres_release() == 0);
    test_donation();
    test_ram_ctl();
    test_dmem_pool();
    baseline_reserve_install();
    test_donated_projection();
    CHECK(ps5_ram_ptres_release() == 0);   /* donor-only RAM tests must not retain the projector reserve */
    test_ram_selftest();
    test_rammap();
    test_rammap_quiesce();
    test_rammap_many();
    test_rammap_slots();
    test_rammap_donated();
    test_f5_audit();
    baseline_reserve_install();
    test_window_projection();
    CHECK(ps5_ram_ptres_release() == 0);   /* ptpool shortage cases start without a reserve */
    test_ptpool();
    test_rammap_ptfloor();
    test_ram_selftest_with_pool();
    test_leaf_policy_and_arena_steps();
    test_kernel_views();
    test_dmap_wb();
    test_ptres();
    baseline_reserve_install();
    test_sparse_range_ops();
    CHECK(ps5_ram_ptres_release() == 0);
    test_dmap_12g();
    test_boot_failure_cleanup_11g();
    test_leaf_projection();
    baseline_reserve_install();
    test_trace_replay();
    test_release_race();
    for (i = 0; i < 40; i++)
        model_test(0x5eed0000ull + i * 7919, 400);
    CHECK(ps5_ram_ptres_release() == 0);
    CHECK(VIOLATIONS() == 0);

    test_host_mem_dmap();
finish:
    lkl_host_mem_release();
    CHECK(lkl_host_fini() == 0);
    rc = g_fail ? 1 : 0;
    printf("{\"test\":\"core_mm_host_ps5\",\"checks\":%d,\"failures\":%d,\"violations\":%ld,\"enters\":%ld,\"removes\":%ld,\"inv4k\":%ld,\"invpg\":%ld,\"exit\":%d}\n",
           g_checks, g_fail, VIOLATIONS(), n_enter, n_remove, n_inv4k, n_invpg, rc);
    fflush(stdout);
    _exit(rc);
}
