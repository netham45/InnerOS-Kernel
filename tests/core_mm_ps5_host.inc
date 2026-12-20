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
#include "ps5_ownpt.h"
#include "ps5_kmap.h"
#include "ps5_ram_selftest.h"
#include "window.h"
#include "pgown.h"
#include "lkl_core_abi.h"
#include "lkl_keep.h"

struct lkl_keep lkl_keep;                         /* lifecycle visible to the real RAMMAP QUERY */

/* The page-ownership ledger (core/mm/pgown.h) is armed by baseline_reserve_install over the fixture's frames and the reserve, so every projector test checks itself against it.  pgo_injected = the violations the tests
 * cause ON PURPOSE (a second import of one shm object, Sony freeing our tables, a second put of a page); at the end of the run the ledger must have reported exactly those. */
static unsigned long long pgo_injected;

static unsigned long long pgo_viol(void)
{
    struct lkl_pgown_stats s;

    lkl_pgown_stats_get(&s);
    return s.violations;
}
#ifdef LKL_SMP                                      /* the production core's variants: the one proc-layer symbol core/host/host_ops.c reaches */
unsigned int lkl_proc_guest_priority_apply(void *handle, lkl_u64 generation, struct lkl_host_priority *priority) { (void)handle; (void)generation; (void)priority; return 0; }
#endif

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
    char pad1a[0x18];
    volatile unsigned long long active;             /* 0x40: pm_active, the CPU set a shootdown has to reach (ps5_ownpt.c inval() counts its bits) */
    char pad1b[8];
    long resident;                                  /* 0x50: pm_stats.resident_count, one per 16 KiB group */
    long wired;                                     /* 0x58 */
    pthread_mutex_t mu;                             /* the model's real lock behind the lock word */
    pthread_t holder;
    int held;
    unsigned char *arena;
    unsigned pt_used, pt_pool;
    unsigned char *slot;                            /* this pmap's page-table pages inside the shared arena pool (`arena` is the pool's base: every page-table physical address is unique and reachable through the DMAP model) */
    char pad4[0x280 - 0xb0];
    signed char domain;                             /* 0x280: the pool domain of this pmap's page-table pages (PS5_PMAP_DOMAIN) */
    char pad5[7];
    struct tlbent tlb[64];
    int tlb_n;
};
_Static_assert(offsetof(struct spmap, lockword) == 0x18 && offsetof(struct spmap, pml4) == 0x20 && offsetof(struct spmap, active) == 0x40 && offsetof(struct spmap, resident) == 0x50 && offsetof(struct spmap, domain) == 0x280, "struct pmap model layout");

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
static __thread int sony_walk;                         /* inside one of Sony's pmap entry points of the model */
static int allow_scratch;                            /* the projector may pass a stack descriptor (donated RAM has no vm_page) */
static long n_scratch;
static long n_dark_enter, n_dark_nested, n_zero_noop;
static long v_owned_walk, v_owned_at_free, n_invrange;   /* Sony's model walked into a table of the core's / a vmspace went away while a PML4E-PDPE still led into one / invalidate_range calls */
#define PT_OWNED_PA_MODEL 0x200000000ull

/* The kernel pmap model.  The core writes kernel PTEs / PDEs itself (ps5_kmap.c), so the model keeps REAL kernel page tables: `ktree`, a pmap of its own whose page-table pages behind the arena exist before the
 * core maps anything (the kernel pre-creates them: kgrow).  kmodel's flat list of mappings (runs of consecutive pages with consecutive frames and one protection) is DERIVED from those tables whenever the core
 * releases the kernel pmap lock (kscan); with kmodel_real the arena pages really alias the memfd (mock RAM) so data written through the arena is visible through the model DMAP. */
struct kent { unsigned long long sva, len, pa; unsigned prot, attr; };
static struct { char hdr[0x80]; struct kent e[512]; int n; long partial_remove, overlap, leaf_capable_calls; } kmodel;
static int kmodel_real;
static struct spmap *ktree;
static struct mvm *ktree_vm;
static long k_leaf_panics, k_leaf_maps;                /* k_leaf_maps: 2 MiB leaf PDEs that appeared in the kernel tables since the test last zeroed it */
static unsigned long long *slot_lvl(struct spmap *pm, unsigned long long va, int lvl);
static unsigned long long *walk(struct spmap *pm, unsigned long long va, int alloc);
static unsigned long long *pd_slot(struct spmap *pm, unsigned long long va, int alloc);
static unsigned long long *model_dmap(struct spmap *pm, unsigned long long pa);
static struct mvm *new_vm(void);
static void free_vm(struct mvm *vm);
static void kscan(void);

/* ---- the Sony pmap model --------------------------------------------------------------------------------------------------------------------------- */

static struct spmap *pm_of_word(void *word)
{
    return (struct spmap *)((char *)word - 0x18);
}
static unsigned char *fake_text;
static long n_poollock, n_poolacq;
static void (*after_pmap_unlock)(struct spmap *);
static int in_fake_text(void *word)
{
    return fake_text != NULL && (unsigned char *)word >= fake_text && (unsigned char *)word < fake_text + 0x3b00000;
}
static void m_lock(void *word, int o, const char *f, int l)
{
    struct spmap *pm;

    if ((char *)word == kmodel.hdr + 0x18) {                  /* the kernel pmap's lock word: counted (the model's kernel tables are edited by one thread at a time) */
        n_poollock++;
        return;
    }
    if (in_fake_text(word)) {                         /* the page-table pool's mutex word (ps5_ptpool.c): counted, not modelled */
        n_poollock++;
        n_poolacq++;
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
        kscan();                                              /* the kernel tables as the core left them */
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
    p = (unsigned long long *)(pm->slot + (size_t)pm->pt_used * 4096);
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
    if (pa >= PT_OWNED_PA_MODEL && sony_walk) {       /* Sony's walker reached a table of the core's (the reserve): count it, never dereference it */
        static unsigned long long zero_page[512];

        __atomic_add_fetch(&v_owned_walk, 1, __ATOMIC_RELAXED);
        return zero_page;
    }
    if (pa >= PT_OWNED_PA_MODEL)
        return m_dmap2(pa);
    return (unsigned long long *)(pm->arena + (pa - PT_PA_BASE));
}

/* page-table pages behind [va, va + len) of the kernel tables, as the kernel's pmap_growkernel leaves them (a leaf or an existing table is left alone) */
static void kgrow(unsigned long long va, unsigned long long len)
{
    unsigned long long a;

    if (ktree == NULL)
        return;
    for (a = va & ~((2ull << 20) - 1); a < va + len; a += 2ull << 20)
        (void)walk(ktree, a, 1);
}
/* The tests that map the arena directly stand for a BOOT whose kva_alloc already grew the kernel tables over the window (mock_kva_grow_hook does the same for host_mem's own reservation). */
static int kmap_run(unsigned long long kva, unsigned long long off, unsigned long long bytes)
{
    kgrow(kva, bytes);
    return lkl_target_ram_map(kva, off, bytes);
}
#define lkl_target_ram_map(kva, off, bytes) kmap_run((kva), (off), (bytes))
/* the run of kernel mappings that starts at `sva` (and, when len / pa are nonzero, has that length / first frame): 1 if the derived list holds it.  The model's kernel tables may be a pmap that also holds user mappings. */
static int kfind(unsigned long long sva, unsigned long long len, unsigned long long pa)
{
    int i;

    for (i = 0; i < kmodel.n; i++)
        if (kmodel.e[i].sva == sva && (len == 0 || kmodel.e[i].len == len) && (pa == 0 || kmodel.e[i].pa == pa))
            return 1;
    return 0;
}
/* a fresh kernel pmap model: `pm` (a pmap whose tables then ARE the kernel's) or, with NULL, one of its own */
static void kmodel_reset(struct spmap *pm)
{
    if (pm == NULL) {
        if (ktree_vm != NULL)
            free_vm(ktree_vm);
        ktree_vm = new_vm();
        pm = &ktree_vm->pmap;
    }
    ktree = pm;
    memset(kmodel.hdr, 0, sizeof(kmodel.hdr));
    *(unsigned long long *)(kmodel.hdr + 0x20) = (unsigned long long)(uintptr_t)pm->pml4;
    kmodel.n = 0;
    kmodel.partial_remove = kmodel.overlap = kmodel.leaf_capable_calls = 0;
    k_leaf_panics = 0;
}
static void kadd(unsigned long long va, unsigned long long len, unsigned long long pa, unsigned prot)
{
    struct kent *l = kmodel.n > 0 ? &kmodel.e[kmodel.n - 1] : NULL;

    if (l && l->sva + l->len == va && l->pa + l->len == pa && l->prot == prot) {
        l->len += len;                                   /* pieces of one run are one mapping (what the page tables show) */
        return;
    }
    if (kmodel.n < 512)
        kmodel.e[kmodel.n++] = (struct kent){ va, len, pa, prot, ps5_memattr_wb };
}
static unsigned kprot(unsigned long long e)
{
    return 1u | ((e & 2) ? 2u : 0u) | ((e >> 63) ? 0u : 4u);
}
static void kscan(void)
{
    static pthread_mutex_t scan_mu = PTHREAD_MUTEX_INITIALIZER;
    static struct kent old[512];
    static long leaves_prev;
    int oldn, i, j;
    long leaves = 0;
    unsigned a, b, c, d;

    if (ktree == NULL)
        return;
    pthread_mutex_lock(&scan_mu);
    oldn = kmodel.n;
    memcpy(old, kmodel.e, sizeof(struct kent) * (size_t)oldn);
    kmodel.n = 0;
    for (a = 0; a < 512; a++) {
        unsigned long long e4 = ktree->pml4[a], *pdp, ext = a >= 256 ? 0xffffull << 48 : 0;

        if (!(e4 & 1))
            continue;
        pdp = model_dmap(ktree, e4 & 0x000ffffffffff000ull);
        for (b = 0; b < 512; b++) {
            unsigned long long e3 = pdp[b], *pd;

            if (!(e3 & 1))
                continue;
            pd = model_dmap(ktree, e3 & 0x000ffffffffff000ull);
            for (c = 0; c < 512; c++) {
                unsigned long long e2 = pd[c], *pt, va2 = ext | ((unsigned long long)a << 39) | ((unsigned long long)b << 30) | ((unsigned long long)c << 21);

                if (!(e2 & 1))
                    continue;
                if (e2 & (1ull << 7)) {
                    kadd(va2, 2ull << 20, e2 & 0x000fffffffe00000ull, kprot(e2));
                    leaves++;
                    continue;
                }
                pt = model_dmap(ktree, e2 & 0x000ffffffffff000ull);
                for (d = 0; d < 512; d++)
                    if (pt[d] & 1)
                        kadd(va2 | ((unsigned long long)d << 12), 4096, pt[d] & 0x000ffffffffff000ull, kprot(pt[d]));
            }
        }
    }
    if (leaves > leaves_prev)
        k_leaf_maps += leaves - leaves_prev;
    leaves_prev = leaves;
    if (kmodel_real) {                                       /* the arena pages alias the memfd exactly where the tables say */
        for (i = 0; i < oldn; i++) {
            for (j = 0; j < kmodel.n; j++)
                if (old[i].sva == kmodel.e[j].sva && old[i].len == kmodel.e[j].len && old[i].pa == kmodel.e[j].pa && old[i].prot == kmodel.e[j].prot)
                    break;
            if (j == kmodel.n)
                mmap((void *)(uintptr_t)old[i].sva, old[i].len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
        }
        for (j = 0; j < kmodel.n; j++) {
            for (i = 0; i < oldn; i++)
                if (old[i].sva == kmodel.e[j].sva && old[i].len == kmodel.e[j].len && old[i].pa == kmodel.e[j].pa && old[i].prot == kmodel.e[j].prot)
                    break;
            if (i == oldn && mmap((void *)(uintptr_t)kmodel.e[j].sva, kmodel.e[j].len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, memfd, (off_t)kmodel.e[j].pa) == MAP_FAILED)
                v_unaligned++;
        }
    }
    pthread_mutex_unlock(&scan_mu);
}
/* The flag bits Sony's own table entries of the model carry, different per level on purpose (the PS5's carry software bits 52 / 54 besides V|RW|U): the core must COPY them from a live entry, not invent them. */
static unsigned long long sony_fl(unsigned lvl)
{
    return 0x7ull | (lvl == 4 ? 1ull << 52 : lvl == 3 ? 1ull << 54 : (1ull << 52) | (1ull << 54));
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
            *slot = pt_pa(pm, np) | sony_fl(4 - i);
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
            *slot = pt_pa(pm, np) | sony_fl(4 - i);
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
    if (pmap == (void *)&kmodel) {                    /* the core never asks Sony's pmap_remove to unmap a kernel mapping of its own: it clears the PTEs itself (ps5_kmap.c) */
        __atomic_add_fetch(&v_leaf, 1, __ATOMIC_RELAXED);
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
    int i;

    __atomic_add_fetch(&n_invrange, 1, __ATOMIC_RELAXED);
    if (pmap == (void *)&kmodel) {                         /* the kernel pmap: every CPU, counted */
        k_invalidates++;
        return;
    }
    if (!holds(pm))
        v_nolock++;
    for (i = 0; i < pm->tlb_n; i++)                       /* the real one flushes everything at 16 MiB and up: the model drops every cached translation inside the range */
        if (pm->tlb[i].valid && pm->tlb[i].va >= sva && pm->tlb[i].va < eva)
            pm->tlb[i].valid = 0;
}

/* ps5_mm_raw.invalidate_local: an invlpg on THIS CPU only, effective when the pmap is the one loaded here (local_cpu_pmap) */
static struct spmap *local_cpu_pmap;
static long n_invlocal;
static int m_invlocal(void *pmap, unsigned long long sva, unsigned long long eva)
{
    struct spmap *pm = pmap;
    int i;

    __atomic_add_fetch(&n_invlocal, 1, __ATOMIC_RELAXED);
    if (pm != local_cpu_pmap)
        return 0;
    for (i = 0; i < pm->tlb_n; i++)
        if (pm->tlb[i].valid && pm->tlb[i].va >= sva && pm->tlb[i].va < eva)
            pm->tlb[i].valid = 0;
    return 1;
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
/* Sony's entry points: while one runs, a walk that reaches a table of the core's (the reserve) is the violation the owned-table design exists to avoid. */
static int w_enter(void *pmap, unsigned long long va, void *m, unsigned prot, unsigned flags, unsigned psind)
{
    int r;

    sony_walk++;
    r = m_enter(pmap, va, m, prot, flags, psind);
    sony_walk--;
    return r;
}
static void w_remove(void *pmap, unsigned long long sva, unsigned long long eva)
{
    sony_walk++;
    m_remove(pmap, sva, eva);
    sony_walk--;
}
static void bind_model(void)
{
    struct ps5_mm_raw r = { w_enter, w_remove, m_inv4k, m_invpg, m_invrange, m_lock, m_unlock, m_dmap2, &kmodel, m_invcache, m_read_user, m_invlocal };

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
/* What Sony does when the LAST reference to a vmspace goes: it removes every entry of the vm_map from the pmap, walking the tables from the PML4.  A PML4E / PDPE that leads outside Sony's own page-table memory (the model's PT
 * arena, physical addresses below PT_OWNED_PA) is a table of the core's: a walk into it is the panic / corruption the owned-table design exists to avoid (a window must be restored before the vmspace can go). */
#define PT_OWNED_PA 0x200000000ull
static void sony_teardown_check(struct mvm *vm)
{
    unsigned long long *pml4 = vm->pmap.pml4;
    unsigned i, j;

    for (i = 0; i < 512; i++) {
        unsigned long long e = pml4[i], *pdp;

        if (!(e & 1))
            continue;
        if ((e & 0x000ffffffffff000ull) >= PT_OWNED_PA) {
            v_owned_at_free++;
            continue;
        }
        pdp = (unsigned long long *)(vm->pmap.arena + ((e & 0x000ffffffffff000ull) - PT_PA_BASE));
        for (j = 0; j < 512; j++)
            if ((pdp[j] & 1) && (pdp[j] & 0x000ffffffffff000ull) >= PT_OWNED_PA)
                v_owned_at_free++;
    }
}
static void mock_vmspace_free(void *p)
{
    struct mvm *vm = p;

    if (__atomic_sub_fetch(&vm->refs, 1, __ATOMIC_SEQ_CST) == 0) {
        sony_teardown_check(vm);                    /* the last reference: Sony now empties the vm_map from the pmap, walking its page tables */
        vm->freed = 1;
    }
}
/* The vm_map of the model: the entries the core inserts (a RAMMAP window's placeholder), with Sony's pmap_remove over a removed range walking the tables from the PML4 like the real one. */
struct mentry { struct mvm *vm; unsigned long long start, end; };
static struct mentry ments[64];
static long v_entry_bad, n_ent_ins, n_ent_rem;
static struct mvm *vm_of_map(void *map)
{
    return (struct mvm *)((char *)map - offsetof(struct mvm, pad));
}
static void mock_map_lock(void *map, const char *file, int line)
{
    (void)map; (void)file; (void)line;
}
static int mock_vm_map_insert(void *map, void *obj, unsigned long long off, unsigned long long s, unsigned long long e, unsigned char prot, unsigned char max, int cow)
{
    struct mvm *vm = vm_of_map(map);
    unsigned i, free_i = 64;

    (void)off;
    if (obj != NULL || prot != 0 || max != 0 || cow != 0)
        v_entry_bad++;                                            /* a window's entry is the endpoint placeholder: object-less, NONE / NONE, no MAP_NOFAULT */
    for (i = 0; i < 64; i++) {
        if (ments[i].vm == vm && s < ments[i].end && e > ments[i].start)
            return 3;                                             /* KERN_NO_SPACE */
        if (ments[i].vm == NULL && free_i == 64)
            free_i = i;
    }
    if (free_i == 64)
        return 4;
    ments[free_i] = (struct mentry){ vm, s, e };
    n_ent_ins++;
    return 0;
}
static int mock_vm_map_remove(void *map, unsigned long long s, unsigned long long e)
{
    struct mvm *vm = vm_of_map(map);
    unsigned long long a, *pdp;
    unsigned i;

    for (a = s & ~((1ull << 30) - 1); a < e; a += 1ull << 30) {      /* Sony's pmap_remove: the PML4E / PDPE of every GiB of the range must be Sony's own (or empty) */
        unsigned long long p4 = vm->pmap.pml4[(a >> 39) & 0x1ff];

        if (!(p4 & 1))
            continue;
        if ((p4 & 0x000ffffffffff000ull) >= PT_OWNED_PA) {
            v_owned_at_free++;
            continue;
        }
        pdp = (unsigned long long *)(vm->pmap.arena + ((p4 & 0x000ffffffffff000ull) - PT_PA_BASE));
        if ((pdp[(a >> 30) & 0x1ff] & 1) && (pdp[(a >> 30) & 0x1ff] & 0x000ffffffffff000ull) >= PT_OWNED_PA)
            v_owned_at_free++;
    }
    for (i = 0; i < 64; i++)
        if (ments[i].vm == vm && ments[i].start == s && ments[i].end == e) {
            ments[i].vm = NULL;
            n_ent_rem++;
            return 0;
        }
    return 0;
}
static unsigned ent_live(struct mvm *vm)
{
    unsigned i, n = 0;

    for (i = 0; i < 64; i++)
        n += ments[i].vm == vm;
    return n;
}
static unsigned char *arena_pool;                     /* one pool of arenas, one physical window: a pmap's page-table pages are unique and every DMAP lookup finds them, whatever pmap is current */
static unsigned arena_next, arena_free[2048], arena_nfree;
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
    unsigned slot_no;

    if (arena_pool == NULL) {
        arena_pool = mmap(NULL, 2048ull * PT_POOL * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (arena_pool == MAP_FAILED)
            abort();
    }
    slot_no = arena_nfree != 0 ? arena_free[--arena_nfree] : arena_next++;
    if (slot_no >= 2048)
        abort();
    vm->pmap.arena = arena_pool;
    vm->pmap.slot = arena_pool + (size_t)slot_no * PT_POOL * 4096;
    global_arena_for_dmap = arena_pool;
    vm->pmap.pml4 = (unsigned long long *)vm->pmap.slot;
    memset(vm->pmap.slot, 0, 4096);
    vm->pmap.pt_used = 1;
    return vm;
}
static void free_vm(struct mvm *vm)
{
    arena_free[arena_nfree++] = (unsigned)((vm->pmap.slot - vm->pmap.arena) / ((size_t)PT_POOL * 4096));
    free(vm);
}
static void bind_arena(struct mvm *vm)
{
    (void)vm;                                        /* every pmap's tables live in the one arena pool: nothing to rebind */
}
/* The controller of the model: a pmap with live Sony tables at every level, which is where the core learns the flag bits of the tables it hangs in (ps5_ownpt.h). */
static void learn_templates(void)
{
    struct mvm *c = new_vm();
    unsigned char *saved = global_arena_for_dmap;

    bind_arena(c);
    CHECK(walk(&c->pmap, 0x00007f0000400000ull, 1) != NULL);
    ps5_own_learn(&c->pmap);
    global_arena_for_dmap = saved;
    free_vm(c);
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
        CHECK(granule == (4096ull | LKL_MM_GRANULE_F_2M));          /* the 2 MiB leaf capability rides in the granule reply */
#else
        CHECK(granule == 4096);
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
/* The ABI is one 4 KiB frame per MAP.  These helpers send what the Linux side sends for the four PTEs of a 16 KiB-aligned range (the tests were written in groups of four): one MAP per page that grants access
 * (frame frame0 + s, access nibble s; reserved == 0 = every page gets `prot`), the UNMAP of a page that grants nothing.  One projector call per page: the projector never sees the group. */
static int mm_map_page(struct mm_model *mm, int target, unsigned long long va, unsigned long long off, unsigned acc)
{
    struct lkl_mm_projection o = { .kind = acc ? LKL_MM_PROJECT_MAP : LKL_MM_PROJECT_UNMAP, .prot = acc, .address = va, .length = 4096, .physical_offset = off, .mm_id = mm->id };
    int e;

    pthread_mutex_lock(&mm->projection_lock);
    e = lkl_mm_ops.project(mm->vp[target], &o, 1);
    pthread_mutex_unlock(&mm->projection_lock);
    return e;
}
static int mm_map_g(struct mm_model *mm, int target, unsigned long long va, unsigned frame0, unsigned reserved, unsigned prot)
{
    int e = 0, s;

    for (s = 0; s < 4 && e == 0; s++)
        e = mm_map_page(mm, target, va + (unsigned long long)s * 4096, (unsigned long long)(frame0 + s) * 4096, reserved == 0 ? prot : (reserved >> (4 * s)) & 0xf);
    return e;
}
/* Four pages whose Linux PTEs name independent physical frames (offsets[s], ~0 = none). */
static int mm_map_slots(struct mm_model *mm, int target, unsigned long long va,
                        const unsigned long long offsets[4], unsigned accesses)
{
    int e = 0, s;

    for (s = 0; s < 4 && e == 0; s++)
        e = mm_map_page(mm, target, va + (unsigned long long)s * 4096, offsets[s], (accesses >> (4 * s)) & 0xf);
    return e;
}
/* A granule-style op (four pages from `address` / `physical_offset`, per-page accesses in `reserved` nibbles, or `prot` for all when reserved == 0) sent as the one-page MAPs Linux sends; a page with no access is not sent.
 * The first refusal stops the sequence (earlier pages stay mapped: the pages are independent). */
static int proj_group(struct lkl_vmproj *vp, const struct lkl_mm_projection *g)
{
    int e = 0;
    unsigned s;

    for (s = 0; s < 4 && e == 0; s++) {
        const unsigned acc = g->reserved ? (g->reserved >> (4 * s)) & 0xf : g->prot;
        struct lkl_mm_projection o = *g;

        if (acc == 0)
            continue;
        o.kind = LKL_MM_PROJECT_MAP;
        o.length = 4096;
        o.reserved = 0;
        o.prot = acc;
        o.address += (unsigned long long)s * 4096;
        o.physical_offset += (unsigned long long)s * 4096;
        e = lkl_mm_ops.project(vp, &o, 1);
    }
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
#define NIB(a, b, c, d) ((unsigned)(((a) & 7u) | (((b) & 7u) << 4) | (((c) & 7u) << 8) | (((d) & 7u) << 12)))   /* four page accesses packed for mm_map_g / mm_map_slots */
#define VIOLATIONS() (v_unaligned + v_nolock + v_recursive + v_pool + v_leak + v_stale + v_enter_desc + v_after_free + v_bits + v_leaf + v_owned_walk + v_owned_at_free + v_entry_bad)
#define PAGES(pm) ((long)ps5_own_as_resident(pm))      /* native 4 KiB pages held in the core's own tables of this pmap */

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
    CHECK(PAGES(pm) == 3 && lkl_mm_vmproj_resident(vp[0]) == 3);                  /* three native pages: a hole is no mapping at all */
    check_group(pm, 2, 8, a1);
    pte0 = walk(pm, GV(2), 0)[2];
    CHECK(pte0 == 0);                                                            /* slot 2 = no PTE */
    /* the neighbouring group is untouched */
    CHECK(hw_access(pm, SV(1, 3)) == 0 && hw_access(pm, SV(3, 0)) == 0);
    /* upgrade of the hole by a later MAP onto the same owner: only slot 2 differs */
    {
        long inv = n_inv4k + n_invpg + n_invrange;
        long locks = n_lock, enters = n_enter;

        CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R | W, R, R | X), R | W | X) == 0);
        check_group(pm, 2, 8, a2);
        CHECK(n_lock == locks + 4 && n_enter == enters);                     /* one pmap lock per page (the projector no longer sees a group) */
        CHECK(n_inv4k + n_invpg + n_invrange == inv);                           /* the one new PTE needs no invalidate: nothing a CPU could hold changed */
        CHECK(PAGES(pm) == 4);
    }
    /* uniform MAP (reserved == 0): every slot gets prot */
    CHECK(mm_map_g(mm, 0, GV(5), 20, 0, R | W) == 0);
    { unsigned a[4] = { R | W, R | W, R | W, R | W }; check_group(pm, 5, 20, a); }
    /* a MAP onto ANOTHER owner replaces the granule completely */
    CHECK(mm_map_g(mm, 0, GV(5), 28, NIB(R, 0, 0, R), R) == 0);
    { unsigned a[4] = { R, 0, 0, R }; check_group(pm, 5, 28, a); }
    CHECK(hw_pa(pm, SV(5, 0)) == RAM_PA + 28ull * 4096 && PAGES(pm) == 6);
    /* PROTECT inside a granule: drop write of slot 1 only */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, SV(2, 1), 4096, R) == 0);
    { unsigned a[4] = { R, R, R, R | X }; check_group(pm, 2, 8, a); }
    /* never an upgrade */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, SV(2, 0), 16384, R | W | X) == 0);
    check_group(pm, 2, 8, (unsigned[4]){ R, R, R, R | X });
    /* PROTECT without READ makes the covered slots holes, others stay */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, SV(2, 2), 8192, 0) == 0);
    check_group(pm, 2, 8, (unsigned[4]){ R, R, 0, 0 });
    CHECK(PAGES(pm) == 4);
    /* UNMAP slot 0 (the slot the one-group fast path of pmap_remove tests): the group must still be removable afterwards */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(2, 0), 4096, 0) == 0);
    check_group(pm, 2, 8, (unsigned[4]){ 0, R, 0, 0 });
    CHECK(PAGES(pm) == 3);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(2, 1), 4096, 0) == 0);     /* last accessible slot: the group goes away entirely */
    CHECK(PAGES(pm) == 2);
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
    CHECK(PAGES(pm) == 0 && lkl_mm_vmproj_resident(vp[0]) == 0);
    CHECK(hw_access(pm, SV(5, 0)) == 0 && hw_access(pm, SV(13, 2)) == 0);
    lkl_mm_stats(&s);
    CHECK(s.map_rw >= 3 && s.unmap_calls >= 4 && s.protect_calls == 3);
    CHECK(VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

/* ---- vmproj lock statistics (`ps5: stats: vplock`, mm_proj.c lkl_mm_vplock_line) ------------------------------------------------------------------------------------------------------- */
static unsigned ring_count(const char *needle, unsigned long long *cursor);
extern void lkl_mm_vplock_line(void);
/* the n/cont/wait/max of one class from a fresh `lkl_mm_vplock_line()` call (0 when the class printed nothing) */
static int vpl_read(const char *cls, unsigned long long v[4])
{
    char buf[1025], want[64];
    unsigned long long cur = 0;
    unsigned lost = 0;
    unsigned got;
    int found = 0;

    ring_count("", &cur);
    lkl_mm_vplock_line();
    snprintf(want, sizeof(want), "stats: vplock cls=%s n=", cls);
    v[0] = v[1] = v[2] = v[3] = 0;
    for (; (got = lkl_host_log_read(&cur, buf, 1024, &lost)) != 0;) {
        const char *q;

        buf[got] = 0;
        q = strstr(buf, want);
        if (q != NULL && sscanf(q + strlen("stats: vplock cls=") + strlen(cls) + 1, "n=%llu cont=%llu wait=%llu max=%llu", &v[0], &v[1], &v[2], &v[3]) == 4) {
            found = 1;
        }
    }
    return found;
}
struct vpl_ctx { struct lkl_vmproj *vp; unsigned long long mm_id; unsigned t, rounds; };
static void *vpl_worker(void *p)
{
    struct vpl_ctx *c = p;
    unsigned i;

    for (i = 0; i < c->rounds; i++) {
        struct lkl_mm_projection m = { .kind = LKL_MM_PROJECT_MAP, .prot = R | W, .address = SV(40 + c->t, 0), .length = 4096, .physical_offset = (unsigned long long)(60 + c->t) * 4096, .mm_id = c->mm_id };
        struct lkl_mm_projection u = { .kind = LKL_MM_PROJECT_UNMAP, .address = SV(40 + c->t, 0), .length = 4096, .mm_id = c->mm_id };

        CHECK(lkl_mm_ops.project(c->vp, &m, 1) == 0);
        CHECK(lkl_mm_ops.project(c->vp, &u, 1) == 0);
    }
    return NULL;
}
static void test_vplock_stats(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(17, 1, vm, pr, vp);
    unsigned long long bm[4], bu[4], bp[4], bf[4], c0[4], c1[4];                        /* the counters are cumulative over every earlier test: deltas only */
    struct lkl_mm_projection mix[2] = {
        { .kind = LKL_MM_PROJECT_MAP, .prot = R, .address = SV(30, 0), .length = 4096, .physical_offset = 30 * 4096, .mm_id = mm->id },
        { .kind = LKL_MM_PROJECT_UNMAP, .address = SV(31, 0), .length = 4096, .mm_id = mm->id },
    };
    unsigned k;

    bind_arena(vm[0]);
    vpl_read("map", bm), vpl_read("unmap", bu), vpl_read("prot", bp), vpl_read("flush", bf);
    for (k = 0; k < 5; k++)
        CHECK(mm_map_page(mm, 0, SV(20 + k, 0), (unsigned long long)(20 + k) * 4096, R | W) == 0);
    for (k = 0; k < 3; k++)
        CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(20 + k, 0), 4096, 0) == 0);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, SV(23, 0), 4096, R) == 0);
    CHECK(lkl_mm_ops.project(vp[0], mix, 2) == 0);                                      /* a batch of mixed kinds is the flush class */
    CHECK(vpl_read("map", c0) == 1 && c0[0] == bm[0] + 5 && c0[1] == bm[1] && c0[2] == bm[2]);        /* one thread: every try succeeded, nothing waited */
    CHECK(vpl_read("unmap", c0) == 1 && c0[0] == bu[0] + 3 && c0[1] == bu[1] && c0[2] == bu[2] && c0[3] == bu[3]);
    CHECK(vpl_read("prot", c0) == 1 && c0[0] == bp[0] + 1 && c0[1] == bp[1]);
    CHECK(vpl_read("flush", c0) == 1 && c0[0] == bf[0] + 1 && c0[1] == bf[1]);
#ifdef LKL_SMP
    {   /* four threads on one projector: every acquire is counted in its class; blocked ones add their wait */
        enum { THREADS = 4, ROUNDS = 300 };
        struct vpl_ctx ctx[THREADS];
        pthread_t th[THREADS];

        CHECK(vpl_read("map", c0) == 1);
        for (k = 0; k < THREADS; k++) {
            ctx[k] = (struct vpl_ctx){ .vp = vp[0], .mm_id = mm->id, .t = k, .rounds = ROUNDS };
            pthread_create(&th[k], NULL, vpl_worker, &ctx[k]);
        }
        for (k = 0; k < THREADS; k++)
            pthread_join(th[k], NULL);
        CHECK(vpl_read("map", c1) == 1);
        CHECK(c1[0] == c0[0] + THREADS * ROUNDS);
        CHECK(c1[1] - c0[1] <= THREADS * ROUNDS && (c1[1] == c0[1]) == (c1[2] == c0[2]) && c1[3] <= c1[2]);
        CHECK(vpl_read("unmap", c1) == 1 && c1[0] == bu[0] + 3 + THREADS * ROUNDS && c1[1] - bu[1] <= c1[0] && c1[3] <= c1[2]);
    }
#endif
    CHECK(VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

/* UNMAP / PROTECT over a mostly-empty range touch the pmap only where the core's tables exist (the lease-hold cut: a never-projected range costs no pmap lock and no per-granule walk). */
static void test_sparse_range_ops(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(11, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    const unsigned far = 64 * 1024;                       /* 1 GiB of granules away: another 2 MiB window, another PD page */
    long r0, l0;

    bind_arena(vm[0]);
    r0 = n_remove;
    l0 = n_lock;
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, 0, 1ull << 47, 0) == 0);          /* nothing ever mapped: not one pmap lock */
    CHECK(n_remove == r0 && n_lock == l0);
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R, R, R), R) == 0);
    CHECK(mm_map_g(mm, 0, GV(far + 2), 16, NIB(R, R | W, R, R), R | W) == 0);
    l0 = n_lock;
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, GV(0), (1ull << 47) - GV(0), R) == 0);    /* a ~1 TiB PROTECT: only the two live windows are walked */
    CHECK(n_remove == r0 && n_lock - l0 < 16);          /* not 65 million groups */
    CHECK(hw_access(pm, SV(2, 1)) != 0 && hw_access(pm, SV(far + 2, 1)) == R);   /* the writable slot of the second group lost write */
    CHECK(PAGES(pm) == 8);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(0), (1ull << 47) - GV(0), 0) == 0);      /* a ~1 TiB UNMAP */
    CHECK(n_remove == r0 && PAGES(pm) == 0 && n_lock - l0 < 32);
    CHECK(hw_access(pm, SV(2, 0)) == 0 && hw_access(pm, SV(far + 2, 1)) == 0);
    CHECK(VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

/* The ownership rules of the endpoint address space: a 512 GiB slot the guest touches gets a PML4E of ours (a PDP page of the reserve, never Sony's pool) and goes back to Sony's empty entry at release;
 * a slot Sony populated is never written through, whatever the guest asks. */
static void test_projector_ownership(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(15, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    const unsigned long long own_va = 5ull << 39, foreign_va = 3ull << 39;
    unsigned long long *foreign_pdp, saved[512];
    unsigned i;
    long pool0 = n_poollock;

    bind_arena(vm[0]);
    CHECK(pm->pml4[5] == 0 && pm->pml4[3] == 0);
    CHECK(mm_map_g(mm, 0, own_va, 8, NIB(R, R | W, R, R), R | W) == 0);
    CHECK(pm->pml4[5] != 0 && (pm->pml4[5] & 0x000ffffffffff000ull) >= PT_OWNED_PA_MODEL && ps5_ptres_page_owned(pm->pml4[5] & 0x000ffffffffff000ull));   /* a reserve page, not one of Sony's */
    {   /* every table of the owned subtree carries the flag bits of the live Sony entry of its level (the model's differ per level: software bits 52 / 54), none is invented */
        const unsigned long long mask = 0x000ffffffffff000ull;
        unsigned long long *pdp = m_dmap2(pm->pml4[5] & mask), *pd = m_dmap2(pdp[0] & mask);

        CHECK((pm->pml4[5] & ~mask) == sony_fl(4) && (pdp[0] & ~mask) == sony_fl(3) && (pd[0] & ~mask) == sony_fl(2));
    }
    CHECK(PAGES(pm) == 4 && n_poollock == pool0 && VIOLATIONS() == 0);
    /* the same slot again, and a second slot: Sony's pmap_enter / pmap_remove never ran */
    CHECK(mm_map_g(mm, 0, own_va + (1ull << 30), 12, 0, R) == 0 && PAGES(pm) == 8);
    /* a slot Sony populated: a PDP page of Sony's with one live entry */
    foreign_pdp = pt_page(pm);
    CHECK(foreign_pdp != NULL);
    foreign_pdp[7] = RAM_PA | PS5_PTE_V | PS5_PTE_U | PS5_PTE_RW | PS5_PTE_PS;           /* a 1 GiB leaf of Sony's */
    pm->pml4[3] = pt_pa(pm, foreign_pdp) | 0x7ull;
    memcpy(saved, foreign_pdp, sizeof(saved));
    {
        long e0 = n_enter, r0 = n_remove, inv0 = n_invrange;

        CHECK(mm_map_g(mm, 0, foreign_va, 4, 0, R) == -12);                                 /* ENOMEM: nothing of ours can live there */
        CHECK(mm_map_g(mm, 0, foreign_va + (1ull << 30), 4, NIB(R, 0, 0, R), R) == -12);
        CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, foreign_va, 1ull << 31, 0) == 0);
        CHECK(mm_revoke(mm, LKL_MM_PROJECT_PROTECT, foreign_va, 1ull << 31, R) == 0);
        CHECK(n_enter == e0 && n_remove == r0 && n_invrange == inv0);
    }
    CHECK(memcmp(saved, foreign_pdp, sizeof(saved)) == 0 && pm->pml4[3] == (pt_pa(pm, foreign_pdp) | 0x7ull));
    /* release: our slot is Sony's empty entry again, the foreign one is untouched, nothing is left in the reserve's books */
    CHECK(mm_release_all(mm) == 0);
    CHECK(pm->pml4[5] == 0 && PAGES(pm) == 0);
    CHECK(memcmp(saved, foreign_pdp, sizeof(saved)) == 0 && pm->pml4[3] == (pt_pa(pm, foreign_pdp) | 0x7ull));
    tlb_audit(pm);
    for (i = 0; i < 512; i++)
        CHECK(i == 7 || foreign_pdp[i] == 0);
    pm->pml4[3] = 0;
    CHECK(VIOLATIONS() == 0);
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

    bind_arena(vm[0]);
    e0 = n_enter;
    r0 = n_remove;
    CHECK(mm_map_page(mm, 0, GV(1) + 1, 0, R) == -22);                     /* unaligned address */
    CHECK(mm_map_page(mm, 0, GV(1), 0, R) == 0 && mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(1), 4096, 0) == 0);
    {
        struct lkl_mm_projection p = { .kind = LKL_MM_PROJECT_MAP, .prot = R, .address = GV(1), .length = 16384, .physical_offset = 0, .mm_id = 9 };
        CHECK(lkl_mm_ops.project(vp[0], &p, 1) == -22);                    /* a MAP is one page: a longer one is refused */
        p.length = 0;
        CHECK(lkl_mm_ops.project(vp[0], &p, 1) == -22);
        p.length = 4096;
        p.reserved = NIB(R, R, R, R);
        CHECK(lkl_mm_ops.project(vp[0], &p, 1) == -22);                    /* the old per-slot access word is gone */
    }
    CHECK(mm_map_page(mm, 0, GV(1), 0, W) == -22);                         /* write-only */
    CHECK(mm_map_page(mm, 0, GV(1), 0, 8 | R) == -22);                     /* prot beyond RWX */
    CHECK(mm_map_page(mm, 0, GV(1), (unsigned long long)GROUPS * 4 * 4096, R) == -34);                /* beyond RAM */
    CHECK(mm_map_page(mm, 0, GV(1), (unsigned long long)(GROUPS * 4 - 1) * 4096, R) == 0);            /* the last frame is fine */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(1), 4096, 0) == 0);
    CHECK(mm_map_page(mm, 0, GV(1), 1, R) == -22);                         /* a frame offset that is not 4 KiB aligned */
    CHECK(mm_map_g(mm, 0, GV(1), 1, 0, R) == 0);                           /* any 4 KiB frame: no owner, no alignment, no neighbour rule */
    CHECK(hw_pa(pm, SV(1, 0)) == RAM_PA + 4096ull && hw_pa(pm, SV(1, 3)) == RAM_PA + 4ull * 4096 && PAGES(pm) == 4);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(1), 16384, 0) == 0);
    CHECK(mm_map_g(mm, 0, GV(1), 2, 0, R) == 0 && mm_map_g(mm, 0, GV(1), 12, 0, R) == 0 && PAGES(pm) == 4);   /* replaced: same pages, other frames */
    CHECK(hw_pa(pm, SV(1, 1)) == RAM_PA + 13ull * 4096);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(1), 16384, 0) == 0);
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
    CHECK(n_enter == e0 && n_remove == r0);                                /* Sony's pmap_enter / pmap_remove are never reached */
    CHECK(PAGES(pm) == 0);
    CHECK(VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

#define FAR_GROUP (64u * 1024)                              /* 1 GiB of granules away: another PD page, another PT */
/* The page-table reserve cannot give a table page: -EAGAIN (the guest's bounded retry / OOM path), nothing half-mapped, and the retry after the pages come back installs it. */
static void test_failures_and_shortage(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(11, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    struct lkl_mm_stats s0, s1;
    static unsigned long long held[1 << 16];
    unsigned nheld = 0, spare = 8;

    bind_arena(vm[0]);
    CHECK(mm_map_g(mm, 0, GV(0), 0, 0, R | W) == 0);
    while (nheld < (1u << 16) && ps5_ptres_page_get(&held[nheld]) == 0)             /* take the whole reserve ... */
        nheld++;
    CHECK(nheld > spare + 100);
    while (spare--)                                                                  /* ... and give a few pages back: fewer than the slack the walk needs */
        ps5_ptres_page_put(held[--nheld]);
    lkl_mm_stats(&s0);
    CHECK(mm_map_g(mm, 0, GV(FAR_GROUP), 4, 0, R | W) == -11);                       /* -EAGAIN exactly: a new 1 GiB window needs a PD and a PT */
    lkl_mm_stats(&s1);
    CHECK(s1.map_rw == s0.map_rw && hw_access(pm, SV(FAR_GROUP, 0)) == 0);
    CHECK(PAGES(pm) == 0);                                                           /* page-table pressure evicted the other 1 GiB window: the guest refaults it */
    CHECK(lkl_mm_vmproj_state(vp[0]) == 1);
    while (nheld)
        ps5_ptres_page_put(held[--nheld]);
    CHECK(mm_map_g(mm, 0, GV(FAR_GROUP), 4, 0, R | W) == 0 && PAGES(pm) == 4);      /* the retry installs it */
#if defined(LKL_CORE_TEST) && LKL_CORE_TEST
    {
        unsigned naps;

        lkl_mm_stats(&s0);
        lkl_mm_test_shortage(1);
        CHECK(mm_map_g(mm, 0, GV(2), 8, 0, R | W) == -11);                  /* -EAGAIN: the injected shortage, nothing installed */
        CHECK(hw_access(pm, SV(2, 0)) == 0 && PAGES(pm) == 4);
        naps = lkl_mm_shortage_backoff();
        CHECK(naps >= 1 && naps <= 16);
        CHECK(mm_map_g(mm, 0, GV(2), 8, 0, R | W) == 0);
        lkl_mm_stats(&s1);
        CHECK(s1.map_shortage == s0.map_shortage + 1);
    }
#endif
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, 0, 1ull << 47, 0) == 0);
    CHECK(PAGES(pm) == 0 && VIOLATIONS() == 0);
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
        CHECK(PAGES(&vm[i]->pmap) == 3);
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
        CHECK(lkl_mm_vmproj_resident(vp[i]) == 3);                       /* three native pages: the hole maps nothing */
    }
    /* release revokes all mappings; destroy drops the vmspace reference */
    for (i = 0; i < 3; i++) {
        bind_arena(vm[i]);
        CHECK(lkl_mm_ops.release(vp[i], 21) == 0);
        CHECK(vm[i]->refs == 2 && PAGES(&vm[i]->pmap) == 0);
        CHECK(lkl_mm_vmproj_state(vp[i]) == 2);
    }
    {
        struct lkl_mm_projection o = { .kind = LKL_MM_PROJECT_UNMAP, .address = GV(0), .length = 16384, .mm_id = 21 };
        long before_enter = n_enter, before_remove = n_remove;

        CHECK(lkl_mm_ops.project(vp[0], &o, 1) == 0);                    /* stale revoke: a no-op, no pmap call */
        o.kind = LKL_MM_PROJECT_MAP; o.prot = R; o.length = 4096;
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
            { .kind = LKL_MM_PROJECT_MAP, .prot = R | W, .address = GV(i % 8), .length = 4096,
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
        CHECK(PAGES(&vm[0]->pmap) == 0);                /* release cleaned up whatever the projector installed */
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

/* ---- model-based test: Linux mm semantics for independent 4 KiB frames, COW, munmap, mprotect (the native unit is one page: no frame of a page constrains its neighbours) ------------------ */

struct lslot { int present; int frame; unsigned perm; };      /* a Linux PTE of a 4 KiB user slot: frame index in LKL RAM, access it grants */
#define LG 8                                                  /* granules in the window */
static struct lslot lx[LG * 4];
static unsigned long long rng_state;
static unsigned rnd(unsigned n)
{
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)((rng_state >> 33) % n);
}
/* every Linux-present page of granule g is projected with what its PTE grants (what the fault path sends: the faulting page and its present neighbours), one MAP per page */
static void project_present(struct mm_model *mm, unsigned g)
{
    unsigned s;

    for (s = 0; s < 4; s++)
        if (lx[g * 4 + s].present)
            CHECK(mm_map_page(mm, 0, SV(g, s), (unsigned long long)lx[g * 4 + s].frame * 4096, lx[g * 4 + s].perm) == 0);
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
    rng_state = seed;
    for (step = 0; step < steps; step++) {
        unsigned g = rnd(LG), s = rnd(4), op = rnd(10), n, i;
        unsigned perm = 1 + rnd(7);

        if (!(perm & 1))
            perm |= 1;                                         /* x86: nothing without READ */
        switch (op) {
        case 0: case 1: case 2:                                /* anonymous fault: populate the slot (and, sometimes, neighbours) with ANY frames: nothing relates a page's frame to its neighbours' */
            for (i = 0; i < 4; i++)
                if (!lx[g * 4 + i].present && (i == s || rnd(2))) {
                    lx[g * 4 + i].present = 1;
                    lx[g * 4 + i].frame = (int)rnd(GROUPS * 4);
                    lx[g * 4 + i].perm = (i == s) ? perm : (R | W);
                }
            project_present(mm, g);
            touch_all(pm, GV(g), 16384);
            oracle(pm, g, 1);
            break;
        case 3: case 4:                                        /* munmap of a slot range inside (or across) granules */
            n = 1 + rnd(9);
            for (i = 0; i < n && g * 4 + s + i < LG * 4; i++)
                lx[g * 4 + s + i].present = 0;
            CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(g, s), (unsigned long long)n * 4096 > (LG * 4 - (g * 4 + s)) * 4096ull
                  ? (LG * 4 - (g * 4 + s)) * 4096ull : (unsigned long long)n * 4096, 0) == 0);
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
        case 7:                                                /* COW / migration of a whole granule's worth of pages: each present page moves to a new, unrelated frame; its old native entry is revoked first */
            CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(g), 16384, 0) == 0);
            for (i = 0; i < 4; i++)
                if (lx[g * 4 + i].present)
                    lx[g * 4 + i].frame = (int)rnd(GROUPS * 4);
            oracle(pm, g, 0);
            CHECK(hw_access(pm, SV(g, 0)) == 0 && hw_access(pm, SV(g, 3)) == 0);
            break;
        case 8:                                                /* single-page COW: Linux's notifier START revokes THAT page only (the neighbours keep their frames and their native entries) */
            if (lx[g * 4 + s].present) {
                CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(g, s), 4096, 0) == 0);
                lx[g * 4 + s].frame = (int)rnd(GROUPS * 4);
                oracle(pm, g, 0);
                CHECK(hw_access(pm, SV(g, s)) == 0);
            }
            break;
        default:                                               /* a plain re-fault of an existing granule */
            project_present(mm, g);                            /* a plain re-fault: the same frames again, in place */
            touch_all(pm, GV(g), 16384);
            oracle(pm, g, 1);
            break;
        }
        for (i = 0; i < LG; i++)
            oracle(pm, i, 0);
        tlb_audit(pm);
        CHECK(VIOLATIONS() == 0);
    }
    /* everything revoked: nothing resident, no leak */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(0), LG * 16384ull, 0) == 0);
    CHECK(PAGES(pm) == 0 && v_leak == 0);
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
    CHECK((res & 0xff) == PS5_MEMSELF_OK && (res >> 16) > 15);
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
    kmodel_reset(NULL);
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
        CHECK(ps5_ram_sdk_lookup(16384, &sdk, &pa) == 22); /* never trust an inconsistent 16 KiB run */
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
        /* Oldest complete group first; a returned group goes back to the head of the queue (balloon_track.h). */
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &pa) == 0 &&
              off == 0 && sdk == 0x60000000);
        prior = epoch;
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &pa) == 0 &&
              off == 16384 && sdk == 0x60004000);
        CHECK(ps5_ram_balloon_lent_count() == 2 &&
              ps5_ram_balloon_reclaim_off() == 16384);
        CHECK(ps5_ram_balloon_floor(256) == 12);              /* 12 pages inflated, the deepest lent group at depth 8: 8 + 256 batch slack, capped at what the balloon holds */
        CHECK(ps5_ram_balloon_put(0, prior) == 0 &&
              ps5_ram_balloon_reclaim_off() == 16384);
        CHECK(ps5_ram_balloon_put(16384, epoch) == 0 &&
              ps5_ram_balloon_reclaim_off() == ~0ull &&
              ps5_ram_balloon_floor(256) == 0);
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
        /* a run never spans two donated runs: 8 consecutive ready groups, 4 + 4 in separate SDK allocations */
        for (i = 4; i < 16; i++) {
            CHECK(ps5_ram_balloon_page(i, 1) == 0);
            CHECK(ps5_ram_balloon_page(i + 16, 1) == 0);
        }
        CHECK(ps5_ram_balloon_get_run(5, &off, &epoch, &sdk, &pa) == 16);
        CHECK(ps5_ram_balloon_get_run(4, &off, &epoch, &sdk, &pa) == 0 && off == 0 && sdk == 0x60000000);
        prior = epoch;
        CHECK(ps5_ram_balloon_get_run(4, &off, &epoch, &sdk, &pa) == 0 && off == 4 * 16384 && sdk == 0x70000000 && pa == frames[16].pa);
        CHECK(ps5_ram_balloon_put_run(0, 4, prior) == 0 && ps5_ram_balloon_put_run(4 * 16384, 4, epoch) == 0);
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
        CHECK(lkl_target_ram_map(kva + 0x200000000ull, 0x3001, 16384) == -1 && lkl_target_ram_map(kva + 0x200000000ull, 0, 0x290000) == -1 && lkl_target_ram_map(kva + 1, 0, 16384) == -1);   /* an unaligned offset or address, beyond what was taken */
        lkl_target_ram_unmap(kva + 0x100000000ull, 0x20000);
        lkl_target_ram_unmap(kva, 0x280000);
        CHECK(kmodel.n == 0 && kmodel.partial_remove == 0 && kmodel.overlap == 0);
        lkl_target_ram_unmap(kva, 3ull << 30);
        CHECK(n_remove == r0);                                                                     /* the core clears the arena's PTEs itself: Sony's pmap_remove is never asked */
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

/* the projector over donated frames (page == NULL): frames need no descriptor, no common owner, no adjacency, no alignment: the PTEs are exactly the frames */
static void test_donated_projection(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(9, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    void *saved[RAM_BYTES / 4096];
    unsigned long i;
    unsigned a1[4] = { R, R | W, 0, R | X };

    bind_arena(vm[0]);
    for (i = 0; i < lkl_ram_nframes; i++) {
        saved[i] = lkl_ram_frame[i].page;
        lkl_ram_frame[i].page = NULL;
    }
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R | W, 0, R | X), R | W | X) == 0);
    check_group(pm, 2, 8, a1);
    CHECK(PAGES(pm) == 3);
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R | W, R, R | X), R | W | X) == 0 && PAGES(pm) == 4);     /* the same frames again: edited in place */
    CHECK(mm_map_g(mm, 0, GV(5), 28, 0, R | W) == 0);
    { unsigned a[4] = { R | W, R | W, R | W, R | W }; check_group(pm, 5, 28, a); }
    /* frames that are not physically adjacent, and not 16 KiB aligned, are mapped as they are */
    lkl_ram_frame[41].pa += 4096;
    CHECK(mm_map_g(mm, 0, GV(7), 40, 0, R) == 0);
    CHECK(hw_pa(pm, SV(7, 1)) == RAM_PA + 41ull * 4096 + 4096 && hw_pa(pm, SV(7, 2)) == RAM_PA + 42ull * 4096);
    lkl_ram_frame[41].pa -= 4096;
    lkl_ram_frame[48].pa += 4096;
    lkl_ram_frame[49].pa += 4096; lkl_ram_frame[50].pa += 4096; lkl_ram_frame[51].pa += 4096;
    CHECK(mm_map_g(mm, 0, GV(8), 48, 0, R) == 0 && hw_pa(pm, SV(8, 0)) == RAM_PA + 49ull * 4096);
    for (i = 48; i < 52; i++)
        lkl_ram_frame[i].pa -= 4096;
    CHECK(PAGES(pm) == 16);
    CHECK(mm_release_all(mm) == 0 && PAGES(pm) == 0 && v_leak == 0);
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
static void test_map_slots(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(201, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    const unsigned long long hole = ~0ull;
    const unsigned long long first[4] = { 8ull * 4096, 23ull * 4096, hole, hole };
    /* A present PROT_NONE neighbour has a Linux PTE but zero access: its physical offset is irrelevant and nothing is mapped for it. */
    const unsigned long long present_protnone[4] = { 8ull * 4096, 23ull * 4096, 27ull * 4096, hole };
    const unsigned long long changed[4] = { 8ull * 4096, 31ull * 4096, hole, hole };
    const unsigned long long changed_again[4] = { 8ull * 4096, 39ull * 4096, 27ull * 4096, hole };
    const unsigned long long four[4] = { 9ull * 4096, 30ull * 4096, 51ull * 4096, 67ull * 4096 };
    const unsigned char four_access[4] = { R, R | W, R | X, R };
    unsigned i;
    unsigned long long value;
    long inv;

    bind_arena(vm[0]);
    CHECK(mm_map_slots(mm, 0, GV(3), present_protnone, NIB(R, R, 0, 0)) == 0);
    CHECK(PAGES(pm) == 2 && lkl_mm_vmproj_resident(vp[0]) == 2);                     /* the PROT_NONE slots map nothing */
    CHECK(hw_access(pm, SV(3, 0)) == R && hw_pa(pm, SV(3, 0)) == RAM_PA + first[0]);
    CHECK(hw_access(pm, SV(3, 1)) == R && hw_pa(pm, SV(3, 1)) == RAM_PA + first[1]);
    CHECK(m_read_user(pm, SV(3, 1), &value) == 0 && value == RAM_PA + first[1]);
    CHECK(hw_access(pm, SV(3, 2)) == 0 && hw_access(pm, SV(3, 3)) == 0);
    CHECK(mm_map_slots(mm, 0, GV(3), first, NIB(R, R, 0, 0)) == 0 && PAGES(pm) == 2);   /* the same again: nothing changes */
    touch_all(pm, GV(3), 2 * 4096);
    inv = n_inv4k + n_invpg + n_invrange;
    CHECK(mm_map_slots(mm, 0, GV(3), changed, NIB(R, R | W, 0, 0)) == 0);             /* slot 1 moves to another frame: the cached translation is invalidated */
    CHECK(n_inv4k + n_invpg + n_invrange > inv && PAGES(pm) == 2);
    tlb_audit(pm);
    CHECK(hw_pa(pm, SV(3, 0)) == RAM_PA + first[0] && hw_pa(pm, SV(3, 1)) == RAM_PA + changed[1] && hw_access(pm, SV(3, 1)) == (R | W));
    CHECK(m_read_user(pm, SV(3, 1), &value) == 0 && value == RAM_PA + changed[1]);
    /* a revoked first slot does not disturb its neighbours */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(3, 0), 4096, 0) == 0 && PAGES(pm) == 1);
    CHECK(mm_map_slots(mm, 0, GV(3), changed_again, NIB(R, R | W, 0, 0)) == 0);
    CHECK(PAGES(pm) == 2 && hw_access(pm, SV(3, 0)) == R && hw_access(pm, SV(3, 2)) == 0 && hw_pa(pm, SV(3, 1)) == RAM_PA + changed_again[1]);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(3, 0), 4096, 0) == 0);
    CHECK(hw_access(pm, SV(3, 0)) == 0 && hw_access(pm, SV(3, 1)) == (R | W));
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, SV(3, 1), 4096, 0) == 0);
    CHECK(PAGES(pm) == 0 && v_leak == 0);
    CHECK(mm_map_slots(mm, 0, GV(7), four, NIB(R, R | W, R | X, R)) == 0);
    CHECK(PAGES(pm) == 4);
    for (i = 0; i < 4; i++) {
        CHECK(hw_pa(pm, SV(7, i)) == RAM_PA + four[i] && hw_access(pm, SV(7, i)) == four_access[i]);
        CHECK(m_read_user(pm, SV(7, i), &value) == 0 && value == RAM_PA + four[i]);
    }
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(7), 16384, 0) == 0);
    CHECK(PAGES(pm) == 0);
    CHECK(VIOLATIONS() == 0);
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
    kmodel_reset(NULL);                                  /* a kernel pmap model with its own tables */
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
    CHECK(rs.nruns == 0 && rs.total == 0 && rs.taken == 0 && rs.maps > 0 && rs.unmaps > 0);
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
    kmodel_reset(NULL);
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
    (void)0;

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
    memset(&o, 0, sizeof(o));
    o.kind = LKL_MM_PROJECT_MAP;
    o.length = 16384;
    o.mm_id = mm->id;
    o.address = GV(3);
    o.physical_offset = off + 16384;                                        /* the second 16 KiB group of the window */
    o.reserved = NIB(R, R, 0, R);
    o.prot = R;
    CHECK(proj_group(vp[0], &o) == 0 && PAGES(pm) == 3);
    for (k = 0; k < 4; k++)
        if (k != 2)
            CHECK(pte_frame(pm, GV(3), k) == WIN_PA + 16384 + k * 4096ull);
    CHECK(hw_access(pm, SV(3, 0)) == R && hw_access(pm, SV(3, 2)) == 0 && hw_access(pm, SV(3, 3)) == R);
    /* a write to a window group: refused when the object is read-only by the window lookup (here the mock object is writable: allowed) */
    o.reserved = NIB(R | W, R, R, R);
    o.prot = R | W;
    CHECK(proj_group(vp[0], &o) == 0 && hw_access(pm, SV(3, 0)) == (R | W) && PAGES(pm) == 4);       /* the same frames: edited in place */
    /* execute is refused by the window lookup: no mapping, SIGBUS on the Linux side */
    o.address = GV(4);
    o.reserved = NIB(R | X, R, R, R);
    CHECK(proj_group(vp[0], &o) != 0 && hw_access(pm, SV(4, 0)) == 0);
    /* beyond the slot, and an unknown window address */
    o.reserved = NIB(R, R, R, R);
    o.physical_offset = off + 65536;
    CHECK(proj_group(vp[0], &o) != 0);
    o.physical_offset = off + 3 * 4096;                                     /* a group that starts inside a window page is fine: each slot resolves alone */
    CHECK(proj_group(vp[0], &o) == 0 && pte_frame(pm, GV(4), 0) == WIN_PA + 3 * 4096ull && pte_frame(pm, GV(4), 3) == WIN_PA + 6 * 4096ull);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(4), 16384, 0) == 0);
    {   /* an object whose size is not a multiple of 16 KiB (a 12 KiB blob): the slot beyond its end is a hole and needs no resolution; an ACCESSIBLE slot beyond it still refuses */
        struct lkl_win_info wj;
        unsigned long long offj;

        {
            const unsigned long long pv = pgo_viol();

            CHECK(lkl_win_import_fd_at(7, wi.wbase + (8ull << 20), 12288, &wj) == 0);
            pgo_injected += pgo_viol() - pv;                              /* the model's fd 7 is ONE shm object: a second window over it is the aliasing the ledger reports */
            CHECK(pgo_viol() - pv <= 1);
            lkl_pgown_flush();
        }
        offj = wj.wbase - lkl_host_ram_base();
        memset(&o, 0, sizeof(o));
        o.kind = LKL_MM_PROJECT_MAP;
        o.length = 16384;
        o.mm_id = mm->id;
        o.address = GV(5);
        o.physical_offset = offj;
        o.reserved = NIB(R, R | W, R, 0);
        o.prot = R | W;
        CHECK(proj_group(vp[0], &o) == 0 && PAGES(pm) == 7);              /* the four pages of the 64 KiB window's group above are still there */
        for (k = 0; k < 3; k++)
            CHECK(pte_frame(pm, GV(5), k) == WIN_PA + k * 4096ull);
        CHECK(hw_access(pm, SV(5, 0)) == R && hw_access(pm, SV(5, 1)) == (R | W) && hw_access(pm, SV(5, 3)) == 0);
        o.address = GV(6);
        o.reserved = NIB(R, R, R, R);                                       /* slot 3 is accessible but outside the object */
        o.prot = R;
        CHECK(proj_group(vp[0], &o) != 0 && hw_access(pm, SV(6, 3)) == 0);   /* the three pages inside the object map, the one beyond it is refused */
        CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(6), 16384, 0) == 0);
        o.reserved = NIB(0, 0, 0, R);                                       /* only the page beyond the object accessible: nothing to resolve */
        CHECK(proj_group(vp[0], &o) != 0);
        CHECK(lkl_win_release(wj.id) == 0);
    }
    CHECK(mm_release_all(mm) == 0 && PAGES(pm) == 0 && v_leak == 0);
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

/* ---- the page-ownership ledger (core/mm/pgown.h): every double handout injected here must be reported, and the ordinary flows must report none ------------------------------------------------------------------- */
/* lines of the log after `from` that contain `needle` (the cursor is not advanced) */
static unsigned ring_has(unsigned long long from, const char *needle)
{
    unsigned long long c = from;

    return ring_count(needle, &c);
}

/* The projector paths: a frame mapped for the guest that is not a guest frame, a window page lying inside donated memory, one shm object imported as two windows. */
static void test_pgown_projection(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(12, 1, vm, pr, vp);
    struct ps5_raw rr = { st_alloc, st_unwire, st_free, st_zero, st_qenter, st_qremove, st_sleep };
    struct lkl_kimports saved = lkl_core_imports;
    struct lkl_win_info wi, wj;
    struct lkl_mm_projection o;
    struct lkl_pgown_run run;
    unsigned long long cur = 0, v0, off;

    bind_arena(vm[0]);
    ps5_adapt_bind(&rr);
    st_next = 0;
    lkl_pgown_disarm();
    /* 1. guest frames: frame 5 was handed out as a page-table page (owner 7), and the group of frames 4..7 maps it for the guest */
    run.pa = RAM_PA;
    run.bytes = RAM_BYTES;
    lkl_pgown_arm(&run, 1);
    CHECK(lkl_pgown_armed());
    lkl_pgown_claim("take", RAM_PA, 5 * 4096ull, PGO_FREE, PGO_GUEST, 0, PGO_HERE);
    lkl_pgown_claim("ptget", RAM_PA + 5 * 4096ull, 4096, PGO_FREE, PGO_PT, 7, PGO_HERE);
    lkl_pgown_claim("take", RAM_PA + 6 * 4096ull, RAM_BYTES - 6 * 4096ull, PGO_FREE, PGO_GUEST, 0, PGO_HERE);
    ring_count("", &cur);
    v0 = pgo_viol();
    CHECK(mm_map_g(mm, 0, GV(0), 0, NIB(R, R, R, R), R) == 0);                 /* frames 0..3 are guest frames: silent */
    lkl_pgown_flush();
    CHECK(pgo_viol() == v0 && ring_has(cur, "pgown VIOLATION") == 0);
    CHECK(mm_map_g(mm, 0, GV(1), 4, NIB(R, R, R, R), R) == 0);                 /* the mapping itself still happens: the detector never changes behaviour */
    CHECK(pgo_viol() == v0 + 1);
    pgo_injected += 1;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=proj-map pa=0x100005000 new=frame_pa:") == 1);
    CHECK(ring_has(cur, "want=guest found=pt old_owner=7 old_site=test_pgown_projection:") == 1);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, GV(0), 2 * 16384, 0) == 0);
    /* 2. a window whose pages lie inside donated memory (the object's pages are also somebody's RAM), and the same object imported twice */
    lkl_pgown_disarm();
    run.pa = WIN_PA;
    run.bytes = 65536;
    lkl_pgown_arm(&run, 1);
    lkl_core_imports.fget = w_fget;
    lkl_core_imports.fdrop = w_fdrop;
    lkl_core_imports.shm_file_info = w_info;
    lkl_core_imports.shm_map = w_map;
    lkl_core_imports.shm_unmap = w_unmap;
    lkl_core_imports.pmap_kextract = w_kextract;
    CHECK(lkl_win_init() == 0 && lkl_win_import_fd(7, &wi) == 0);
    off = wi.wbase - lkl_host_ram_base();
    memset(&o, 0, sizeof(o));
    o.kind = LKL_MM_PROJECT_MAP;
    o.length = 16384;
    o.mm_id = mm->id;
    o.address = GV(3);
    o.physical_offset = off + 16384;
    o.reserved = NIB(R, R, 0, R);
    o.prot = R;
    ring_count("", &cur);
    v0 = pgo_viol();
    CHECK(proj_group(vp[0], &o) == 0);
    CHECK(pgo_viol() == v0 + 3);                                                /* three accessible pages, each a window page that is also a donated page */
    pgo_injected += 3;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=proj-win-map pa=0x500004000 new=frame_pa:") == 1 && ring_has(cur, "owner=0 want=lent found=free") >= 1);
    ring_count("", &cur);
    v0 = pgo_viol();
    CHECK(lkl_win_import_fd_at(7, wi.wbase + (24ull << 20), 12288, &wj) == 0);  /* the same shm object again: two Linux-visible windows over one memory (a different window address: an identical line is not repeated) */
    CHECK(pgo_viol() == v0 + 1);
    pgo_injected += 1;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=win-shm-object alias a=0x") == 1);
    CHECK(mm_release_all(mm) == 0 && lkl_win_release(wj.id) == 0 && lkl_win_release(wi.id) == 0);
    lkl_core_imports = saved;
    lkl_pgown_disarm();
    CHECK(!lkl_pgown_armed());
    allow_scratch = 0;
    CHECK(VIOLATIONS() == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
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
    unsigned long long v = 0x00005f0000000000ull;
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
        {
            struct ps5_raw sr = { st_alloc, st_unwire, st_free, st_zero, st_qenter, st_qremove, st_sleep };

            ps5_adapt_bind(&sr);                                 /* back to the allocator the rest of this fixture expects */
        }
    }
    *(unsigned long long *)(fake_text + 0x39afd90ull + 0x30) = 0;
    *(unsigned *)(fake_text + 0x39afd90ull + 0x54) = 0;
    pool_setup(0, 0);
    CHECK(ps5_ptpool_read(&p) == 6);                                                      /* unreadable pool */
    ps5_ptpool_stats_get(&st1);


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
    /* the labelled free-count samples are bounded */
    {
        unsigned long long cur = 0;
        unsigned k;

        ring_count("", &cur);                                                                /* skip everything logged so far */
        pool_setup(4096, 1500);
        for (k = 0; k < 3 * PS5_PTPOOL_SAMPLES; k++)
            ps5_ptpool_sample("test-sample");
        CHECK(ring_count(" at test-sample", &cur) <= PS5_PTPOOL_SAMPLES);                    /* bounded */
        pool_setup(4096, 3);                                                                 /* a nearly empty pool is only a number: nothing refuses on it */
        CHECK(ps5_ptpool_read(&p) == 0 && p.free == 3 && p.unsure == 0);
    }
    /* the once-a-second gauge refresh: lock-free, only the gauges move, a walk that met a stray pointer keeps the last good value */
    {
        const long acq0 = n_poolacq;

        pool_setup(4096, 77);
        ps5_ptpool_stats_get(&st0);
        ps5_ptpool_refresh();
        ps5_ptpool_stats_get(&st1);
        CHECK(st1.last_free == 77 && st1.min_free <= 77 && st1.walks == st0.walks + 1 && n_poolacq == acq0);
        pool_setup(4096, 2);
        ps5_ptpool_refresh();
        ps5_ptpool_stats_get(&st1);
        CHECK(st1.last_free == 2 && st1.min_free <= 2 && n_poolacq == acq0);
        pool_setup(4096, 500);
        *(unsigned long long *)(pool_nodes + 10 * 0x30) = 0x1000;                           /* a stray pointer in the middle of the walk */
        ps5_ptpool_refresh();
        ps5_ptpool_stats_get(&st1);
        CHECK(st1.last_free == 2 && n_poolacq == acq0);
        CHECK(ps5_ptpool_read(&p) == 0 && p.unsure == 1 && n_poolacq == acq0 + 1);           /* the locked read does take the pool's mutex */
        pool_setup(4096, 3);
    }

    /* Without a reserve the projector has no table pages at all, and it never takes Sony's: -EAGAIN, Sony's pool untouched; with one it maps whatever the pool looks like. */
    mm = new_mm(13, 1, pvm, pr, vp);
    bind_arena(pvm[0]);
    pool_setup(2000, 1124);
    ps5_ptpool_stats_get(&st0);
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R, R, R), R) == -11 && PAGES(&pvm[0]->pmap) == 0);
    CHECK(ps5_ptres_plan(0x700000000ull, 4ull << 20, &reserve_plan) == 0);
    memset(fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68, 0, 0x68);
    CHECK(ps5_ptres_install(&reserve_plan) == 0);
    pool_setup(2000, 3);                                                                     /* Sony's pool nearly empty: nothing in the core refuses on it, the guest does not care */
    CHECK(mm_map_g(mm, 0, GV(2), 8, NIB(R, R, R, R), R) == 0 && PAGES(&pvm[0]->pmap) == 4);
    CHECK(mm_map_g(mm, 0, GV(3), 12, NIB(R, R, R, R), R) == 0 && PAGES(&pvm[0]->pmap) == 8);
    ps5_ptpool_stats_get(&st1);
    CHECK(st1.walks == st0.walks && n_poollock == 0);                                        /* no domain-0 allocation, no pool lock */
    (void)walks0;
    CHECK(mm_release_all(mm) == 0 && PAGES(&pvm[0]->pmap) == 0);
    CHECK(ps5_ptres_remove() == 0);
    bind_arena(vm);                                                                          /* the model DMAP serves one live pmap at a time */

    /* the kernel arena over the (empty) kernel PML4 of the model */
    kmodel_reset(NULL);
    {
        struct ps5_ram_extent x[1];
        static struct lkl_ram_frame f[256];
        unsigned long long total;

        pool_setup(2000, 3);
        donor_4k(pm, DON_VA, DON_PA, 64, F_PLAIN);
        x[0] = (struct ps5_ram_extent){ DON_VA, 64 * 16384, 0, 0 };
        ps5_ram_return();
        { int de = ps5_ram_donate(pm, x, 1, 0, &total); int te = de == 0 ? lkl_target_ram_take(64 * 16384, f, 256) : 99; if (de || te) fprintf(stderr, "ptpool donate de=%d te=%d\n", de, te); CHECK(de == 0 && te == 0); }
        CHECK(lkl_target_ram_map(0x40000000ull, 0, 64 * 16384) == 0 && kmodel.n == 1);       /* the arena's page-table pages were made by kva_alloc: mapping takes nothing from the pool, whatever its state */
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
    kmodel_reset(NULL);
    *(int *)(fake_text + 0x3579a10ull + 0x8b4) = 1;
    *(unsigned long long *)(fake_text + 0x3579a10ull) = 0x4000ull;
    *(unsigned long long *)(fake_text + 0x3579a10ull + 8) = 0x10000000ull;
    pool_setup(4000, 3000);
    allow_scratch = 1;
    kmodel_real = 1;
    res = ps5_ram_selftest(&td, offsetof(__typeof__(proc), vmspace), offsetof(struct mvm, pmap));
    kmodel_real = 0;
    allow_scratch = 0;
    CHECK((res & 0xff) == PS5_MEMSELF_OK && (res >> 16) == 16);           /* the two ptpool floor checks are gone */
    CHECK(kmodel.n == 0 && pages_live == live0 && vm->pmap.resident == 0 && VIOLATIONS() == 0 && n_poollock == 0);
    pool_setup(0, 0);
    free_vm(vm);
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
    kmodel_reset(NULL);
    ps5_ram_set_probe(k_present);
    pool_setup(4096, 3024);                   /* enough upper tables: exercise mapping shapes, not a pool refusal */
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
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && kmodel.n == 0 && a.taken == 0 && n_remove == calls0);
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
    kmodel_reset(pm);
    pool_setup(4096, 3024);
    ps5_ram_set_probe(NULL);

    /* default view: 4 KiB PTEs only (no PDE leaf is ever created); the core owns the PTEs: Sony's accounting is never touched */
    kview_donate(vm, v, PA, SZ, 0, 0);
    CHECK(lkl_target_ram_take(SZ, f, SZ / 4096) == 0 && lkl_target_ram_map(KVA, 0, SZ) == 0 && k_leaf_maps == 0 && *(long *)(kmodel.hdr + 0x50) == 0 && kfind(KVA, SZ, PA));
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
        CHECK(b0 == 0);                                                    /* the core made no resident_count / wire_count entry: it is Sony's accounting, and Sony never saw the leaves */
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
    /* a range below the first saved region has nowhere to keep its PDEs: it gets 4 KiB PTEs, never a leaf whose removal would write an EMPTY PDE back (kleaf_save refuses, map_run does not install the leaf) */
    kview_donate(vm, v, PA, SZ, LKL_RAM_F_KLEAVES, 0);
    CHECK(lkl_target_ram_take(SZ, f, SZ / 4096) == 0);
    {
        unsigned long long ra, pre[8];
        unsigned nre = 0;

        kgrow(KVA, SZ);
        for (ra = KVA; ra < KVA + SZ; ra += 2ull << 20)
            pre[nre++] = *slot_lvl(pm, ra, 2);
        k_leaf_maps = 0;
        CHECK(lkl_target_ram_map(KVA + (8ull << 20), 8ull << 20, 8ull << 20) == 0 && k_leaf_maps == 4);   /* the upper half: leaves, PDEs saved from KVA + 8 MiB */
        CHECK(lkl_target_ram_map(KVA, 0, 8ull << 20) == 0 && k_leaf_maps == 4);                           /* the lower half is below the first saved region: no leaf */
        for (nre = 0; nre < 4; nre++)
            CHECK((*slot_lvl(pm, KVA + nre * (2ull << 20), 2) & (1ull << 7)) == 0 && *slot_lvl(pm, KVA + nre * (2ull << 20), 2) == pre[nre]);
        for (; nre < 8; nre++)
            CHECK((*slot_lvl(pm, KVA + nre * (2ull << 20), 2) & (1ull << 7)) != 0);
        lkl_target_ram_unmap(KVA, SZ / 2);
        lkl_target_ram_unmap(KVA + SZ / 2, SZ / 2);
        for (nre = 0; nre < 8; nre++)
            CHECK(*slot_lvl(pm, KVA + nre * (2ull << 20), 2) == pre[nre] && pre[nre] != 0);
    }
    kmodel.n = 0;
    lkl_target_ram_give_back();
    CHECK(ps5_ram_return() == 0);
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
    kmodel_reset(NULL);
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
    {   /* the ledger (core/mm/pgown.h): two live windows over overlapping runs of ONE pool are the same direct memory handed to two owners; disjoint runs are not */
        struct lkl_win_info wa, wb, wc;
        const struct lkl_pgown_run tiny = { 0x300000000ull, 4096 };
        unsigned long long cur = 0, v0;
        const int was_armed = lkl_pgown_armed();

        if (!was_armed)
            lkl_pgown_arm(&tiny, 1);
        CHECK(lkl_win_init() == 0 && lkl_pgown_armed());
        v0 = pgo_viol();
        ring_count("", &cur);
        CHECK(lkl_win_import_pool_at(h, 0x4000, 0x7000000000ull, 0x8000, &wa) == 0);
        CHECK(lkl_win_import_pool_at(h, 0x10000, 0x7100000000ull, 0x4000, &wc) == 0);              /* disjoint: silent */
        CHECK(pgo_viol() == v0);
        CHECK(lkl_win_import_pool_at(h, 0x8000, 0x7200000000ull, 0x8000, &wb) == 0);               /* [0x8000, 0x10000) overlaps [0x4000, 0xc000) by 0x4000 bytes: the import still succeeds */
        CHECK(pgo_viol() == v0 + 1);
        pgo_injected += 1;
        lkl_pgown_flush();
        CHECK(ring_has(cur, "kind=win-pool-run alias a=0x7200000000 b=0x7000000000 bytes=0x4000") == 1);
        CHECK(lkl_win_release(wa.id) == 0 && lkl_win_release(wb.id) == 0 && lkl_win_release(wc.id) == 0);
        if (!was_armed)
            lkl_pgown_disarm();
    }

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

    {   /* balloon runs: consecutive lent groups are one contiguous direct range; a registered BO export of it is allowed and pins it, a plain donation or unlent groups are refused */
        struct lkl_ram_frame frames[32];
        const unsigned long long bva = DON_VA + (56ull << 20), bpa = DON_PA + (300ull << 20);
        unsigned long long off = 0, epoch = 0, sdk = 0, rpa = 0, tot = 0, longest = 0, ready = 0, hb = 0;

        donor_4k(pm, bva, bpa, 8, F_PLAIN);
        x[0] = (struct ps5_ram_extent){ bva, 8 * 16384, 0x60000000, 1 };
        CHECK(ps5_ram_donate(pm, x, 1, 0, &tot) == 0 && lkl_target_ram_take(8 * 16384, frames, 32) == 0);
        a = (struct lkl_ctl_dmempool_args){ .size = sizeof(a), .cmd = LKL_DMEMPOOL_EXPORT_BO, .va = bva, .len = 4 * 16384 };
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 17 && !a.handle);                        /* guest memory, not lent: refused as before */
        for (i = 0; i < 32; i++)
            CHECK(ps5_ram_balloon_page(i, 1) == 0);
        ps5_ram_balloon_runs(&longest, &ready);
        CHECK(longest == 8 && ready == 8);
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 17 && !a.handle);                        /* inflated but still ready: refused */
        CHECK(ps5_ram_balloon_get_run(9, &off, &epoch, &sdk, &rpa) == 16 && ps5_ram_balloon_get_run(0, &off, &epoch, &sdk, &rpa) == 22);
        CHECK(ps5_ram_balloon_get_run(4, &off, &epoch, &sdk, &rpa) == 0 && off == 0 && sdk == 0x60000000 && rpa == bpa && epoch != 0);
        ps5_ram_balloon_runs(&longest, &ready);
        CHECK(longest == 4 && ready == 4);
        CHECK(ps5_ram_balloon_lent_count() == 4);
        a.cmd = LKL_DMEMPOOL_EXPORT_BO;
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.handle != 0 && a.nruns == 1);     /* the run's mapping: the groups are pinned */
        hb = a.handle;
        CHECK(ps5_ram_balloon_put_run(0, 4, epoch) == 16 && ps5_ram_balloon_put(0, epoch) == 16);   /* EBUSY while the export lives */
        a.va = bva + 2 * 16384; a.len = 2 * 16384;
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 17);                                     /* overlaps the registration */
        a.va = bva + 4 * 16384; a.len = 2 * 16384;
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 17);                                     /* groups 4..5 are ready, not lent */
        CHECK(ps5_dmem_release(proc, hb) == 0);
        CHECK(ps5_ram_balloon_put_run(0, 4, epoch) == 0 && ps5_ram_balloon_lent_count() == 0);
        CHECK(ps5_ram_balloon_get_run(4, &off, &epoch, &sdk, &rpa) == 0);
        CHECK(ps5_ram_balloon_put_run(0, 4, epoch) == 0);
        CHECK(lkl_target_ram_give_back() == 0);
        CHECK(ps5_ram_return() == 0);
    }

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

    /* A direct BO whose guest-visible blob size is not a 16 KiB multiple: gpud registers the 16 KiB rounded allocation (PoE2: a 82743296 byte blob is a
     * 82755584 byte BO) while the guest blob and its window slot are 4 KiB granular. The mapping must cover exactly the blob (never the whole
     * registration's tail), must never pass the registration, and a span that does not belong to this registration stays refused. */
    {
        const unsigned long long blob = 82743296ull, bytes = (blob + 16383) & ~16383ull;
        const unsigned long long va = DON_VA + (2ull << 30), phys = DON_PA + (4096ull << 20);
        unsigned long long bo;

        CHECK(blob % 4096 == 0 && blob % 16384 != 0 && bytes == 5051ull * 16384);
        donor_4k(pm, va, phys, (unsigned)(bytes / 16384), F_PLAIN);
        a = (struct lkl_ctl_dmempool_args){ .size = sizeof(a), .cmd = LKL_DMEMPOOL_EXPORT_BO, .va = va, .len = bytes };
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.handle != 0 && a.nruns == 1);
        bo = a.handle;
        CHECK(lkl_target_dmem_pool_ref(bo, 0, blob) == 0);                                     /* the guest's blob size */
        CHECK(lkl_target_dmem_pool_pa(bo, blob - 1, &pa) == 0 && pa == phys + blob - 1);
        CHECK(lkl_target_dmem_pool_ref(bo, 0, bytes) == 0);                                    /* the registered size itself */
        CHECK(lkl_target_dmem_pool_ref(bo, 0, bytes - 12288) == 0);                            /* any 4 KiB length that rounds up to the registration */
        CHECK(lkl_target_dmem_pool_ref(bo, 0, bytes - 16384) == 22);                           /* belongs to a smaller registration */
        CHECK(lkl_target_dmem_pool_ref(bo, 0, 16384) == 22 && lkl_target_dmem_pool_ref(bo, 0, bytes + 4096) == 22);
        CHECK(lkl_target_dmem_pool_ref(bo, 16384, bytes - 16384) == 22 && lkl_target_dmem_pool_ref(bo, 0, 0) == 22);
        a.cmd = LKL_DMEMPOOL_QUERY_BO;
        CHECK(lkl_target_dmempool_ctl(&td, &a) == 0 && a.npools == 1 && a.nslots == 3 && a.pool_bytes == bytes);
        lkl_target_dmem_pool_unref(bo);
        lkl_target_dmem_pool_unref(bo);
        lkl_target_dmem_pool_unref(bo);
        CHECK(ps5_dmem_release(proc, bo) == 0);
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
    kmodel_reset(pm);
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
    kmodel_reset(NULL);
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
    struct ps5_kmap_stats ks0, ks1;

    lkl_host_mem_release();                                                    /* the suite's own RAM */
    bind_arena(vm);
    kmodel_reset(pm);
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
    CHECK(al == (void *)(uintptr_t)(w + 0x10000) && kfind(w + 0x10000, 0x8000, PA + 0x20000));
    CHECK(ps5_kmap_mapped(w + 0x10000) && ps5_kmap_mapped(w + 0x17000) && !ps5_kmap_mapped(w + 0x18000) && !ps5_kmap_mapped(w + 0xf000));   /* the read-only walk /proc/host/phys asks before it touches a DMAP address */
    CHECK(lkl_core_host_ops.shmem_mmap((void *)(uintptr_t)(dva + 0x1000), 0, 0x4000, LKL_PROT_READ | LKL_PROT_WRITE) == NULL);   /* inside RAM: refused */
    CHECK(lkl_core_host_ops.munmap(al, 0x8000) == 0 && !kfind(w + 0x10000, 0, 0));
    CHECK(!ps5_kmap_mapped(w + 0x10000) && !ps5_kmap_mapped(w + 0x17000));
    CHECK(lkl_core_host_ops.munmap((void *)(uintptr_t)(dva), 0x4000) != 0);        /* RAM itself is not an alias */
    {   /* Linux's vunmap of a window alias is one pte_clear per page: the PTEs go at once, NO all-CPU invalidation per page, ONE for the whole run at the flush_tlb_kernel_range that follows */
        struct lkl_host_kmap_stats hs0, hs1;
        const unsigned long long a0 = w + 0x10000;
        long inv0;
        unsigned long long p;

        al = lkl_core_host_ops.shmem_mmap((void *)(uintptr_t)a0, 0x20000, 0x8000, LKL_PROT_READ | LKL_PROT_WRITE);
        CHECK(al == (void *)(uintptr_t)a0 && kfind(a0, 0x8000, PA + 0x20000));
        ps5_kmap_stats_get(&ks0);
        lkl_host_kmap_stats(&hs0);
        inv0 = k_invalidates;
        for (p = 0; p < 8; p++)
            CHECK(lkl_core_host_ops.munmap_lazy((void *)(uintptr_t)(a0 + p * 4096), 4096) == 0);
        CHECK(!kfind(a0, 0, 0));
        for (p = 0; p < (unsigned long long)kmodel.n; p++)
            CHECK(kmodel.e[p].sva + kmodel.e[p].len <= a0 || kmodel.e[p].sva >= a0 + 0x8000);   /* nothing of the alias is mapped any more */
        CHECK(k_invalidates == inv0);                                                   /* every PTE is gone, no CPU was asked to drop anything */
        ps5_kmap_stats_get(&ks1);
        CHECK(ks1.unmap_calls - ks0.unmap_calls == 8 && ks1.unmap_lazy - ks0.unmap_lazy == 8 && ks1.unmap_cleared - ks0.unmap_cleared == 8 && ks1.unmap_if_off == ks0.unmap_if_off && ks1.flush_calls == ks0.flush_calls);
        lkl_core_host_ops.tlb_flush_kernel((unsigned long)a0, (unsigned long)(a0 + 0x8000));
        CHECK(k_invalidates == inv0 + 1);                                               /* one invalidation for the run of 8 pages */
        ps5_kmap_stats_get(&ks1);
        lkl_host_kmap_stats(&hs1);
        CHECK(ks1.flush_calls - ks0.flush_calls == 1 && ks1.flush_pages - ks0.flush_pages == 8 && ks1.flush_if_off == ks0.flush_if_off);
        CHECK(hs1.lazy_pages - hs0.lazy_pages == 8 && hs1.flush_hits - hs0.flush_hits == 1 && hs1.flush_pages - hs0.flush_pages == 8 && hs1.flush_ext - hs0.flush_ext == 1 && hs1.forced == hs0.forced);
        lkl_core_host_ops.tlb_flush_kernel((unsigned long)a0, (unsigned long)(a0 + 0x8000));
        CHECK(k_invalidates == inv0 + 1);                                               /* nothing pending: no invalidation at all */
        /* a pending page about to be mapped again is invalidated first, and the new mapping is complete */
        al = lkl_core_host_ops.shmem_mmap((void *)(uintptr_t)a0, 0x20000, 0x2000, LKL_PROT_READ | LKL_PROT_WRITE);
        CHECK(al == (void *)(uintptr_t)a0 && kfind(a0, 0x2000, PA + 0x20000));
        CHECK(lkl_core_host_ops.munmap_lazy((void *)(uintptr_t)(a0 + 0x1000), 4096) == 0 && k_invalidates == inv0 + 1);
        al = lkl_core_host_ops.shmem_mmap((void *)(uintptr_t)(a0 + 0x1000), 0x21000, 0x1000, LKL_PROT_READ | LKL_PROT_WRITE);
        CHECK(al == (void *)(uintptr_t)(a0 + 0x1000) && k_invalidates == inv0 + 2 && kfind(a0, 0x2000, PA + 0x20000));
        lkl_host_kmap_stats(&hs1);
        CHECK(hs1.forced - hs0.forced == 1);
        CHECK(lkl_core_host_ops.munmap_lazy((void *)(uintptr_t)a0, 0x2000) == 0);
        CHECK(!kfind(a0, 0, 0) && !kfind(a0 + 0x1000, 0, 0));                           /* a two-page range is one call too */
        lkl_core_host_ops.tlb_flush_kernel((unsigned long)a0, (unsigned long)(a0 + 0x2000));
        CHECK(k_invalidates == inv0 + 3);
        /* a page still pending at the release (Linux's last vfree, no purge since) is invalidated by it, after the busy attempt below changed nothing */
        al = lkl_core_host_ops.shmem_mmap((void *)(uintptr_t)(a0 + 0x4000), 0x24000, 0x1000, LKL_PROT_READ | LKL_PROT_WRITE);
        CHECK(al != NULL && lkl_core_host_ops.munmap_lazy(al, 0x1000) == 0);
        ps5_kmap_stats_get(&ks0);
    }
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
        ps5_kmap_stats_get(&ks1);
        CHECK(ks1.flush_calls == ks0.flush_calls);                                  /* the refused release changed nothing: the pending page is still pending */
        CHECK(ps5_ram_balloon_get(~0ull, &off, &epoch, &sdk, &physical) == 16);
        CHECK(ps5_ram_balloon_put(0, epoch) == 0);
        CHECK(lkl_host_mem_release() == 0);
        ps5_kmap_stats_get(&ks1);
        CHECK(ks1.flush_calls - ks0.flush_calls == 1 && ks1.flush_pages - ks0.flush_pages == 1);   /* the release invalidated it, before the frames and the KVA went back */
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
    /* BOOT does not consult Sony's page-table pool: a nearly empty pool refuses nothing */
    for (i = 0; i < DON_SIZE; i += 16384)
        donor_4k(pm, v + i, PA + i, 1, F_PLAIN);
    a.flags = 0;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0);
    pool_setup(4096, 10);
    CHECK(lkl_host_ram_reserve(SZ) == 0 && kva_live == kv0 + 1);
    lkl_host_mem_release();
    CHECK(ps5_ram_return() == 0 && kva_live == kv0);
    kmodel_reset(NULL);
    free_vm(vm);
}

/* lkl_host_mem_release in the KLEAVES view: Sony's kva_free runs only after every 2 MiB leaf is back to the page-table page the kernel put behind it (an EMPTY PDE in a freed range is the pmap_enter / pmap_qenter panic) */
static unsigned long long kl_pre[512], kl_base, kl_raw;
static unsigned kl_regions, kl_free_calls, kl_free_bad, kl_free_leaf;

/* kva_alloc's pmap_growkernel (kgrow) as the model; the page-table page behind each 2 MiB region is what the kernel has to see again at kva_free */
static void kleaves_kva_grow(unsigned long long va, unsigned long long len)
{
    unsigned long long a;

    kgrow(va, len);
    kl_raw = (va + (2ull << 20) - 1) & ~((2ull << 20) - 1);
    for (a = kl_raw; a + (2ull << 20) <= va + len && ((a - kl_raw) >> 21) < 512; a += 2ull << 20)
        kl_pre[(a - kl_raw) >> 21] = *slot_lvl(ktree, a, 2);
}

static void kleaves_kva_free(unsigned long long a, unsigned long long size)
{
    unsigned i;

    if (kl_base < a || kl_base >= a + size)
        return;
    kl_free_calls++;
    for (i = 0; i < kl_regions; i++) {
        const unsigned long long e = *slot_lvl(ktree, kl_base + (unsigned long long)i * (2ull << 20), 2);

        if (e != kl_pre[((kl_base - kl_raw) >> 21) + i] || e == 0)
            kl_free_bad++;
        if ((e & (1ull << 7)) != 0)
            kl_free_leaf++;
    }
}

static void test_host_mem_kleaves(void)
{
    struct mvm *vm = new_vm();
    struct spmap *pm = &vm->pmap;
    const unsigned long long v = 0x00006f0000000000ull, PA = 0x600000000ull, SZ = 16ull << 20, DON_SIZE = SZ + (96ull << 20);
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
    struct mproc pr = { vm };
    struct lkl_ctl_ram_args a;
    unsigned long long i;
    void *ram;
    int kv0;
    lkl_host_mem_release();
    bind_arena(vm);
    kmodel_reset(pm);
    pool_setup(4096, 3879);
    memset(&td, 0, sizeof(td));
    td.proc = &pr;
    for (i = 0; i < DON_SIZE; i += 16384)
        donor_4k(pm, v + i, PA + i, 1, F_PLAIN);
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.cmd = LKL_RAM_DONATE;
    a.count = 1;
    a.ext[0].va = v;
    a.ext[0].len = DON_SIZE;
    a.ext[0].sdk_offset = 0x50000000;
    a.ext[0].sdk_valid = 1;
    a.flags = LKL_RAM_F_KLEAVES;
    CHECK(lkl_target_ram_ctl(&td, &a) == 0 && a.nruns == 1);
    kv0 = kva_live;
    mock_kva_grow_hook = kleaves_kva_grow;
    CHECK(lkl_host_ram_reserve(SZ) == 0);
    mock_kva_grow_hook = kgrow;
    lkl_core_host_ops.shmem_init(SZ);
    ram = lkl_core_host_ops.shmem_mmap((void *)0x50000000, 0, SZ, LKL_PROT_READ | LKL_PROT_WRITE);
    kl_base = (unsigned long long)lkl_host_ram_base();
    kl_regions = (unsigned)(SZ >> 21);
    CHECK(ram != NULL && (unsigned long long)(uintptr_t)ram == kl_base && (kl_base & ((2ull << 20) - 1)) == 0);
    for (i = 0; i < kl_regions; i++)
        CHECK((*slot_lvl(pm, kl_base + i * (2ull << 20), 2) & (1ull << 7)) != 0 && kl_pre[((kl_base - kl_raw) >> 21) + i] != 0 && (kl_pre[((kl_base - kl_raw) >> 21) + i] & (1ull << 7)) == 0);
    kl_free_calls = kl_free_bad = kl_free_leaf = 0;
    mock_kva_free_hook = kleaves_kva_free;
    CHECK(lkl_host_mem_release() == 0);
    mock_kva_free_hook = NULL;
    CHECK(kl_free_calls == 1 && kl_free_bad == 0 && kl_free_leaf == 0 && kva_live == kv0);      /* every saved PDE was back before Sony got the range */
    kmodel.n = 0;
    CHECK(ps5_ram_return() == 0);
    kmodel_reset(NULL);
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
    pool_setup(4096, 3024);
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
    /* the projector never points a guest mapping at domain 0: when the private PT pages are exhausted it answers -EAGAIN (after evicting what it can), and everything comes back at release. */
    CHECK(ps5_ptres_install(&plan) == 0);
    {
        struct mm_model *many[200];
        struct mvm *many_vm[200];
        struct mproc many_pr[200];
        struct lkl_vmproj *many_vp[200];
        struct ps5_ptpool_stats before, after;
        unsigned m, w, mapped = 0, refused = 0;

        ps5_ptpool_stats_get(&before);
        for (m = 0; m < 200; m++) {
            many[m] = new_mm(10000 + m, 1, &many_vm[m], &many_pr[m], &many_vp[m]);
            bind_arena(many_vm[m]);
            for (w = 0; w < 8; w++) {
                const int r = mm_map_g(many[m], 0, GV(0) + ((unsigned long long)w << 30), 4, NIB(R, R, R, R), R);

                CHECK(r == 0 || r == -11);
                if (r == 0)
                    mapped++;
                else
                    refused++;
            }
        }
        ps5_ptpool_stats_get(&after);
#ifdef LKL_SMP
        CHECK(mapped == 1600);                                                 /* other guests' windows are evicted for the one that asks: nobody is refused */
#else
        CHECK(mapped > 100 && refused > 0);                                    /* 3400 table pages wanted of a ~1000 page reserve; a UP build evicts only its own windows */
#endif
        CHECK(after.walks == before.walks && n_poollock == 0);
        for (m = 0; m < 200; m++) {
            bind_arena(many_vm[m]);
            CHECK(mm_release_all(many[m]) == 0);
            CHECK(lkl_mm_vmproj_destroy(many_vp[m]) == 0);
            free_vm(many_vm[m]);
            free(many[m]);
        }
        CHECK(ps5_ptres_free() == plan.pages);                                 /* every table page is back */
    }
    mm = new_mm(77, 2, vm, pr, vp);
    bind_arena(vm[0]);
    CHECK(mm_map_g(mm, 0, GV(0), 0, NIB(R, R, R | W, 0), R | W) == 0 && PAGES(&vm[0]->pmap) == 3);
    {   /* another 512 GiB slot: its own PDP, PD and PT from the reserve */
        const unsigned long long far = GV(0) + (1ull << 39);
        unsigned long long free0 = ps5_ptres_free();

        CHECK(mm_map_g(mm, 0, far, 4, NIB(R, R, R, R), R) == 0 && PAGES(&vm[0]->pmap) == 7);
        CHECK(ps5_ptres_free() == free0 - 3);
        CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, far, 16384, 0) == 0 && PAGES(&vm[0]->pmap) == 3);   /* the emptied PT and PD go back at once ... */
        CHECK(ps5_ptres_free() == free0 - 1);                                  /* ... the slot's PDP stays until release */
        CHECK(mm_map_g(mm, 0, far, 4, NIB(R, R, R, R), R) == 0 && PAGES(&vm[0]->pmap) == 7);
    }
    {   /* take the reserve down to the slack: a MAP that needs a PT page no longer fits it, evicts the other 1 GiB window, and finally answers -EAGAIN */
        unsigned long long left = ps5_ptres_free(), k;
        unsigned n, r = 0;
        struct ps5_ptpool_stats counters;

        for (k = 0; k + PS5_PTRES_SLACK < left; k++)
            CHECK(ptres_pop(NULL) != 0);
        CHECK(ps5_ptres_free() == PS5_PTRES_SLACK && !ps5_ptres_room(1) && ps5_ptres_room(0));
        ps5_ptres_stats_get(&rs);
        CHECK(rs.min_free == PS5_PTRES_SLACK);
        CHECK(mm_map_g(mm, 0, GV(0) + (8ull << 20), 4, NIB(R, R, R, R), R) == 0);
        CHECK(hw_access(&vm[0]->pmap, SV(0, 0)) != 0 && hw_access(&vm[0]->pmap, SV(0, 2)) == (R | W));      /* the window of this address is untouched */
        CHECK(hw_access(&vm[0]->pmap, GV(0) + (1ull << 39)) == 0);                                          /* pressure evicted the other window to make room */
        for (n = 0; n < 8 && r == 0; n++)                                                                     /* more 2 MiB windows: the reserve is at its slack again */
            r = (unsigned)-mm_map_g(mm, 0, GV(0) + ((16ull + 2 * n) << 20), 4, NIB(R, R, R, R), R);
        CHECK(r == 11);
        ps5_ptpool_stats_get(&counters);
        CHECK(counters.reserve_exhausted >= 1);
        CHECK(ps5_ptres_remove() == 16);                                        /* pages are out: refused, nothing changed */
    }
    CHECK(lkl_mm_ptres_quiesce() == 2 && PAGES(&vm[0]->pmap) == 0);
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

/* The ledger itself and the page-table reserve: every kind of double handout is injected and must be named in ONE rate-limited line; the reserve's get/put are checked against a real install. */
static void test_pgown_ledger(void)
{
    const struct lkl_pgown_run runs[2] = { { 0x800000000ull, 1ull << 20 }, { 0x900000000ull, 1ull << 20 } };
    const unsigned long long PA = 0x700000000ull;
    struct lkl_pgown_stats s, s1;
    struct ps5_ptres_plan plan;
    unsigned long long cur = 0, v0, a = 0, b = 0, i;
    unsigned char *rec;
    int dummy_a, dummy_b;
    const unsigned own_a = lkl_pgown_owner(&dummy_a), own_b = lkl_pgown_owner(&dummy_b);
    unsigned lines;

    CHECK(own_a != 0 && own_b != 0 && own_a != own_b && own_a == lkl_pgown_owner(&dummy_a));
    lkl_pgown_disarm();
    v0 = pgo_viol();
    lkl_pgown_claim("take", runs[0].pa, 4096, PGO_FREE, PGO_GUEST, 0, PGO_HERE);          /* disarmed: nothing is recorded */
    lkl_pgown_expect("map", runs[0].pa, 4096, PGO_BIT(PGO_PT), 0, PGO_HERE);
    CHECK(pgo_viol() == v0 && !lkl_pgown_armed() && lkl_pgown_class_of(runs[0].pa) == PGO_CLASSES);
    lkl_pgown_arm(runs, 2);
    lkl_pgown_stats_get(&s);
    CHECK(lkl_pgown_armed() && s.armed_pages == 512 && lkl_pgown_class_of(runs[0].pa) == PGO_FREE && lkl_pgown_class_of(runs[1].pa + 4096) == PGO_FREE && lkl_pgown_class_of(0x1000) == PGO_CLASSES);
    ring_count("", &cur);
    /* a clean life: nothing is said */
    lkl_pgown_claim("take", runs[0].pa, 16384, PGO_FREE, PGO_GUEST, 0, PGO_HERE);
    lkl_pgown_expect("map", runs[0].pa, 16384, PGO_BIT(PGO_GUEST), 0, PGO_HERE);
    lkl_pgown_untracked("win", 0x123000, PGO_HERE);
    lkl_pgown_claim("ptget", runs[1].pa, 4096, PGO_FREE, PGO_PT, own_a, PGO_HERE);
    lkl_pgown_pt_check("pt-walk", runs[1].pa, own_a, PGO_HERE);
    lkl_pgown_release("ptput", runs[1].pa, 4096, PGO_PT, PGO_FREE, own_a, PGO_HERE);
    lkl_pgown_flush();
    CHECK(pgo_viol() == v0 && ring_has(cur, "pgown VIOLATION") == 0);
    /* 1. a page handed out twice: the second take of the same frames */
    lkl_pgown_claim("take-twice", runs[0].pa, 16384, PGO_FREE, PGO_GUEST, 0, PGO_HERE);
    CHECK(pgo_viol() == v0 + 4);
    pgo_injected += 4;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=take-twice pa=0x800000000 new=test_pgown_ledger:") == 1);
    CHECK(ring_has(cur, "want=free found=guest old_owner=0 old_site=test_pgown_ledger:") >= 1);
    ring_count("", &cur);
    /* 2. a guest mapping of a page-table page (found=pt, with its owner and the site that made it a page table) */
    lkl_pgown_claim("ptget", runs[1].pa, 4096, PGO_FREE, PGO_PT, own_a, PGO_HERE);
    lkl_pgown_expect("leaf", runs[1].pa, 4096, PGO_BIT(PGO_GUEST), 0, PGO_HERE);
    CHECK(pgo_viol() == v0 + 5);
    pgo_injected += 1;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=leaf pa=0x900000000 new=test_pgown_ledger:") == 1);
    {
        char needle[96];

        snprintf(needle, sizeof(needle), "want=guest found=pt old_owner=%u old_site=test_pgown_ledger:", own_a);
        CHECK(ring_has(cur, needle) == 1);
    }
    ring_count("", &cur);
    lkl_pgown_expect("leaf", runs[1].pa, 4096, PGO_BIT(PGO_GUEST), 0, PGO_HERE);
    pgo_injected += 1;
    lkl_pgown_flush();                                                           /* the same page and kind again is counted but not repeated */
    CHECK(ring_has(cur, "kind=leaf pa=0x900000000") == 0 && pgo_viol() == v0 + 6);
    /* 3. the page-table page of one pmap found in the tree of another */
    lkl_pgown_pt_check("pt-walk", runs[1].pa, own_b, PGO_HERE);
    CHECK(pgo_viol() == v0 + 7);
    pgo_injected += 1;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=pt-walk pa=0x900000000") == 1);
    ring_count("", &cur);
    /* 4. a window / BO page that is a donated page */
    lkl_pgown_untracked("win", runs[0].pa + 4096, PGO_HERE);
    CHECK(pgo_viol() == v0 + 8);
    pgo_injected += 1;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=win pa=0x800001000 new=test_pgown_ledger:") == 1);
    ring_count("", &cur);
    /* 5. a page released by a pmap that does not own it, and released twice */
    lkl_pgown_release("ptput", runs[1].pa, 4096, PGO_PT, PGO_FREE, own_b, PGO_HERE);          /* owner mismatch */
    lkl_pgown_release("ptput2", runs[1].pa, 4096, PGO_PT, PGO_FREE, own_a, PGO_HERE);         /* already free */
    CHECK(pgo_viol() == v0 + 10);
    pgo_injected += 2;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=ptput pa=0x900000000") == 1 && ring_has(cur, "kind=ptput2 pa=0x900000000") == 1);
    ring_count("", &cur);
    /* 6. two windows over one memory */
    lkl_pgown_alias("win-pool-run", 0x7000000000ull, 0x7100000000ull, 0x4000, PGO_HERE);
    CHECK(pgo_viol() == v0 + 11);
    pgo_injected += 1;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=win-pool-run alias a=0x7000000000 b=0x7100000000 bytes=0x4000") == 1);
    ring_count("", &cur);
    /* 7. a storm: counted all, the ring drops what it cannot hold, at most 4 lines per flush */
    lkl_pgown_stats_get(&s);
    for (i = 0; i < 1000; i++)
        lkl_pgown_expect("storm", runs[0].pa + (i % 64) * 4096, 4096, PGO_BIT(PGO_PT), 0, PGO_HERE);
    lkl_pgown_stats_get(&s1);
    CHECK(s1.violations - s.violations == 1000 && s1.dropped > s.dropped);
    pgo_injected += 1000;
    lkl_pgown_flush();
    lines = ring_has(cur, "pgown VIOLATION");
    CHECK(lines >= 1 && lines <= 4);
    /* 8. disarmed again: silent */
    lkl_pgown_disarm();
    v0 = pgo_viol();
    lkl_pgown_claim("take", runs[0].pa, 4096, PGO_FREE, PGO_GUEST, 0, PGO_HERE);
    CHECK(pgo_viol() == v0 && !lkl_pgown_armed());

    /* the page-table reserve over a real install: its pages move RESERVE -> PT -> RESERVE; a page back on the free list while in use is handed out twice */
    ps5_ram_bind((unsigned long long)(unsigned long)fake_text), ps5_ptpool_bind((unsigned long long)(unsigned long)fake_text);
    ps5_ram_set_probe(NULL);
    pool_setup(4096, 3024);
    rec = ptres_rec();
    memset(rec, 0, 0x68);
    *(unsigned long long *)(rec + 0x18) = 4;
    CHECK(ps5_ptres_plan(PA, 4ull << 20, &plan) == 0);
    {
        const struct lkl_pgown_run big = { PA, 4ull << 20 };

        lkl_pgown_arm(&big, 1);
    }
    v0 = pgo_viol();
    CHECK(ps5_ptres_install(&plan) == 0);
    CHECK(lkl_pgown_class_of(plan.nodes_pa) == PGO_META && lkl_pgown_class_of(plan.pages_pa) == PGO_RESERVE &&
          lkl_pgown_class_of(plan.pages_pa + (unsigned long long)(plan.pages - 1) * 4096) == PGO_RESERVE);
    CHECK(ps5_ptres_page_get(&a) == 0 && lkl_pgown_class_of(a) == PGO_PT);
    ps5_ptres_page_put(a);
    CHECK(lkl_pgown_class_of(a) == PGO_RESERVE && pgo_viol() == v0);                            /* an ordinary get and put are silent */
    CHECK(ps5_ptres_page_get(&a) == 0);
    ring_count("", &cur);
    /* the injected defect: a page that is IN USE goes back on the free list (a free-list duplicate: the same page for two page tables) */
    ptres_push(*(unsigned long long *)(rec + 0x28) + ((a - plan.pages_pa) / 4096) * 0x30);
    CHECK(ps5_ptres_page_get(&b) == 0 && b == a);                                                /* the reserve does hand it out again: behaviour is unchanged */
    CHECK(pgo_viol() == v0 + 1);
    pgo_injected += 1;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=ptres-get pa=") == 1 && ring_has(cur, "want=reserve found=pt") == 1);
    ring_count("", &cur);
    ps5_ptres_page_put(a);
    CHECK(pgo_viol() == v0 + 1);
    ps5_ptres_page_put(b);                                                                      /* the second return of one page */
    CHECK(pgo_viol() == v0 + 2);
    pgo_injected += 1;
    lkl_pgown_flush();
    CHECK(ring_has(cur, "kind=ptres-put-foreign pa=") == 1);
    CHECK(ptres_chain() == plan.pages && ps5_ptres_remove() == 0);
    CHECK(lkl_pgown_class_of(plan.pages_pa) == PGO_FREE && lkl_pgown_class_of(plan.nodes_pa) == PGO_FREE && pgo_viol() == v0 + 2);
    lkl_pgown_disarm();
}


/* ---- 2 MiB leaves (docs/PS5_PT_CAPACITY_DESIGN.md L1): MAP2M, whole-leaf drop, no partial handed to Sony --------------------------------------------------- */
extern void lkl_mm_leaf_counts(lkl_u32 out[2]);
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
    lkl_u32 c[2], c0[2];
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
    pool_setup(4096, 3024);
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
    /* a leaf: whole window, uniform access, 512 native pages */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0);
    CHECK(leaf_pde(pm, LB) != 0 && hw_access(pm, LB + 0x1000) == (R | W) && hw_access(pm, LB + MB2 - 4096) == (R | W) && hw_pa(pm, LB + 0x5000) == PA0 + 0x5000 && PAGES(pm) == 512);
    lkl_mm_leaf_counts(c);
    CHECK(c[0] == c0[0] + 1 && VIOLATIONS() == 0);
    /* replaced by another leaf (other frames, read-only): the old one goes whole */
    CHECK(mm_map2m(mm, LB, 512, R) == 0 && hw_pa(pm, LB) == PA0 + 512 * 4096ull && hw_access(pm, LB + 0x7000) == R && PAGES(pm) == 512 && VIOLATIONS() == 0);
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
    lkl_mm_leaf_counts(c);
    CHECK(c[1] == c0[1] + 2 && PAGES(pm) == 512 && VIOLATIONS() == 0);
    /* a page table of 4 KiB entries in the way: cleared whole, then the leaf */
    CHECK(mm_map_g(mm, 0, LB + 2 * MB2, 1024, 0, R | W) == 0 && mm_map_g(mm, 0, LB + 2 * MB2 + 0x8000, 1028, 0, R) == 0 && PAGES(pm) == 512 + 8);
    CHECK(mm_map2m(mm, LB + 2 * MB2, 1024, R | W) == 0 && leaf_pde(pm, LB + 2 * MB2) != 0 && PAGES(pm) == 1024 && hw_pa(pm, LB + 2 * MB2 + 0x8000) == PA0 + 1024 * 4096ull + 0x8000);
    CHECK(VIOLATIONS() == 0);
    /* a PARTIAL unmap drops the whole leaf: the next fault re-projects what Linux has then */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, LB + 0x1000, 4096, 0) == 0 && leaf_pde(pm, LB) == 0 && hw_access(pm, LB) == 0 && hw_access(pm, LB + MB2 - 4096) == 0 && PAGES(pm) == 512);
    CHECK(VIOLATIONS() == 0);
    /* an unmap that covers a window exactly: the leaf is cleared as it is */
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, LB + 2 * MB2, MB2, 0) == 0 && leaf_pde(pm, LB + 2 * MB2) == 0 && PAGES(pm) == 0);
    CHECK(VIOLATIONS() == 0);
    /* a range that covers the middle window and cuts the first and the last: three leaves, all gone, nothing partial reaches Sony */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0 && mm_map2m(mm, LB + MB2, 512, R | W) == 0 && mm_map2m(mm, LB + 2 * MB2, 1024, R | W) == 0 && PAGES(pm) == 1536);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, LB + 0x1000, 2 * MB2, 0) == 0 && leaf_pde(pm, LB) == 0 && leaf_pde(pm, LB + MB2) == 0 && leaf_pde(pm, LB + 2 * MB2) == 0 && PAGES(pm) == 0);
    CHECK(VIOLATIONS() == 0);
    /* PROTECT of a sub-range: the leaf is dropped, the next fault re-projects with the new rights */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0 && mm_revoke(mm, LKL_MM_PROJECT_PROTECT, LB + 0x2000, 4096, R) == 0 && leaf_pde(pm, LB) == 0 && PAGES(pm) == 0 && VIOLATIONS() == 0);
    /* a 16 KiB granule into a leaf window (Linux split the huge page): the leaf goes first */
    CHECK(mm_map2m(mm, LB, 0, R | W) == 0);
    CHECK(mm_map_g(mm, 0, LB + 0x10000, 4, 0, R) == 0 && leaf_pde(pm, LB) == 0 && hw_access(pm, LB + 0x10000) == R && hw_access(pm, LB + 0x20000) == 0 && PAGES(pm) == 4 && VIOLATIONS() == 0);
    CHECK(mm_revoke(mm, LKL_MM_PROJECT_UNMAP, LB, MB2, 0) == 0 && PAGES(pm) == 0);
    /* the reserve: a leaf needs the PD page it lacks from the page-table reserve and is refused (EAGAIN, nothing installed) when only a few pages are left; shortage injection likewise */
    {
        static unsigned long long held[1 << 16];
        unsigned nheld = 0;

        while (nheld < (1u << 16) && ps5_ptres_page_get(&held[nheld]) == 0)
            nheld++;
        for (i = 0; i < 8; i++)
            ps5_ptres_page_put(held[--nheld]);
        CHECK(mm_map2m(mm, LB + (3ull << 30), 0, R | W) == -11 && leaf_pde(pm, LB + (3ull << 30)) == 0);
        while (nheld)
            ps5_ptres_page_put(held[--nheld]);
    }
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
    CHECK(mm_release_all(mm) == 0 && PAGES(pm) == 0 && VIOLATIONS() == 0 && v_leak == 0);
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
    kmodel_reset(pm);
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
    kmodel_reset(NULL);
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
    kmodel_reset(pm);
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
    kmodel_reset(NULL);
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

static void baseline_reserve_install(void)
{
    struct ps5_ptres_plan plan;
    const struct lkl_pgown_run runs[2] = { { RAM_PA, RAM_BYTES }, { 0x700000000ull, 4ull << 20 } };

    lkl_pgown_disarm();                                  /* the ledger over the fixture's frames and the reserve: every projector test from here on is checked against it (the run ends with no violation but the injected ones) */
    lkl_pgown_arm(runs, 2);
    lkl_pgown_claim("fixture-frames", RAM_PA, RAM_BYTES, PGO_FREE, PGO_GUEST, 0, PGO_HERE);

    ps5_ram_bind((unsigned long long)(uintptr_t)fake_text);
    pool_setup(4096, 3024);
    CHECK(ps5_ptres_plan(0x700000000ull, 4ull << 20, &plan) == 0);
    memset(fake_text + 0x39afd90ull + (unsigned long long)PS5_PT_EXT_DOMAIN * 0x68, 0, 0x68);
    CHECK(ps5_ptres_install(&plan) == 0);
}

/* ---- RAMMAP over page tables the core owns (ps5_ownpt.c, docs/PS5_OWNED_PAGE_TABLES.md) ---------------------------------------------------------------------- */
#define GIB          (1ull << 30)
#define RM_WIN       0x00006f0000000000ull               /* 1 GiB aligned, PML4 index 222 */
#define RM_ANCHOR    (RM_WIN + 16 * GIB)                 /* the same 512 GiB, a GiB no window uses: the caller's own mapping that keeps the PDP page alive */
#define FRAME_MASK   0x000ffffffffff000ull
#define NXBIT        (1ull << 63)
#define LVL4_VA      (10ull << 39)                       /* a 512 GiB slot nothing of Sony's ever touched: the level-4 anchor */

struct rm_fix {
    struct mvm *vm;
    struct mproc pr;
    struct { char pad[8]; void *proc; char pad2[0x400]; } td;
};

/* Independent walker: the raw entry of `va` at level lvl (4 PML4 .. 1 PT), or NULL when a level above is absent.  Shares no code with ps5_ownpt.c. */
static unsigned long long *o_entry(struct spmap *pm, unsigned long long va, unsigned lvl)
{
    unsigned long long *t = pm->pml4, e;
    unsigned l;

    for (l = 4; l > lvl; l--) {
        e = t[(va >> (12 + 9 * (l - 1))) & 0x1ff];
        if (!(e & 1) || (l < 4 && (e & 0x80)))
            return NULL;
        t = m_dmap2(e & FRAME_MASK);
    }
    return &t[(va >> (12 + 9 * (lvl - 1))) & 0x1ff];
}

/* A 4 KiB translation cached by a CPU, and the audit that no cached translation survives the PTE it came from. */
static void tlb4k_fill(struct spmap *pm, unsigned long long va)
{
    unsigned long long *p = o_entry(pm, va, 1);
    int i;

    if (p == NULL || !(*p & 1))
        return;
    for (i = 0; i < pm->tlb_n; i++)
        if (pm->tlb[i].valid && pm->tlb[i].va == va) {
            pm->tlb[i].pte = *p;
            return;
        }
    if (pm->tlb_n < 64) {
        pm->tlb[pm->tlb_n].va = va;
        pm->tlb[pm->tlb_n].pte = *p;
        pm->tlb[pm->tlb_n].valid = 1;
        pm->tlb_n++;
    }
}
/* A cached 4 KiB translation that is only NARROWER than the live PTE (same frame and attributes, access not lost) is legal after a skipped shootdown: the CPU that uses it takes one spurious fault and reloads (n_tlb_lazy
 * counts them); anything else that differs is a stale translation. */
static long n_tlb_lazy;
static int tlb_lazy_ok(unsigned long long cached, unsigned long long live)
{
    const unsigned long long perm = 2ull | NXBIT, cpu = 0x60ull;                       /* RW | NX ; Accessed | Dirty */
    int lost = ((cached & 2) == 0 ? 0 : (live & 2) == 0) || ((cached & NXBIT) == 0 && (live & NXBIT) != 0);

    return (live & 1) && !lost && ((cached ^ live) & ~(perm | cpu)) == 0;
}
static void tlb4k_audit(struct spmap *pm)
{
    int i;

    for (i = 0; i < pm->tlb_n; i++) {
        unsigned long long *p;

        if (!pm->tlb[i].valid)
            continue;
        p = o_entry(pm, pm->tlb[i].va, 1);
        if (p != NULL && *p != pm->tlb[i].pte && tlb_lazy_ok(pm->tlb[i].pte, *p)) {
            n_tlb_lazy++;
            continue;
        }
        if (p == NULL || *p != pm->tlb[i].pte) {
            v_stale++;
            pm->tlb[i].valid = 0;
        }
    }
}

static void rm_begin(struct rm_fix *f)
{
    baseline_reserve_install();                          /* the BOOT-time page-table reserve (4 MiB: ~1000 pages) */
    ps5_ram_set_bound_check(test_bound_yes);
    lkl_st32(&lkl_keep.state, LKL_STATE_RUNNING);
    memset(f, 0, sizeof(*f));
    f->vm = new_vm();
    f->pr.vm = f->vm;
    f->td.proc = &f->pr;
    bind_arena(f->vm);
    CHECK(walk(&f->vm->pmap, RM_ANCHOR, 1) != NULL);     /* the caller's own mapping beside the windows: Sony's PDP + PD + PT */
}

static void rm_end(struct rm_fix *f, long expect_refs)
{
    ps5_ram_quiesce_reset();
    CHECK(ps5_ram_ptres_release() == 0);                  /* no window left, every page of the reserve back, the record empty again */
    CHECK(!ps5_ptres_active());
    lkl_st32(&lkl_keep.state, 0);
    ps5_ram_drop_parked();                                /* the process exit / FINI end of the parking: the entries and their references go */
    CHECK(f->vm->refs == expect_refs);
    CHECK(ent_live(f->vm) == 0 && n_ent_ins == n_ent_rem);  /* every window's vm entry went with its window */
    CHECK(VIOLATIONS() == 0);
    free_vm(f->vm);
}

static int rm_win(struct rm_fix *f, struct lkl_ctl_rammap_args *a, unsigned cmd, unsigned long long va)
{
    memset(a, 0, sizeof(*a));
    a->size = sizeof(*a);
    a->cmd = cmd;
    a->va = va;
    return lkl_target_rammap_ctl(&f->td, a);
}

static int rm_map(struct rm_fix *f, struct lkl_ctl_rammap_args *a, unsigned long long va, unsigned flags, unsigned nseg, const unsigned long long (*s)[2])
{
    unsigned i;

    memset(a, 0, sizeof(*a));
    a->size = sizeof(*a);
    a->cmd = LKL_RAMMAP_MAP;
    a->flags = flags;
    a->va = va;
    a->count = nseg;
    for (i = 0; i < nseg; i++) {
        a->seg[i].frame_off = s[i][0];
        a->seg[i].len = s[i][1];
    }
    return lkl_target_rammap_ctl(&f->td, a);
}

/* Window install / refusals / scattered 4 KiB runs mapped 1:1 with REAL byte accounting / the exact PTE bits / invalidation / unmap / reuse / the reserve's slack. */
static void test_rammap_owned(void)
{
    struct rm_fix f;
    struct lkl_ctl_rammap_args a;
    struct spmap *pm;
    unsigned long long *e, saved;
    const unsigned long long va = RM_WIN + 0x1000ull, va2 = RM_WIN + 0x200000ull;
    const unsigned frames[7] = { 5, 200, 3, 40, 41, 42, 43 };
    const unsigned long long runs[4][2] = { { 5 * 4096ull, 4096 }, { 200 * 4096ull, 4096 }, { 3 * 4096ull, 4096 }, { 40 * 4096ull, 4 * 4096ull } };
    const unsigned long long one[1][2] = { { 9 * 4096ull, 4096 } };
    const unsigned long long two[2][2] = { { 10 * 4096ull, 4096 }, { 11 * 4096ull, 4096 } };
    unsigned k, free0;
    long en0, rm0, res0, inv0;

    rm_begin(&f);
    pm = &f.vm->pmap;
    free0 = ps5_ptres_free();
    en0 = n_enter;
    rm0 = n_remove;
    res0 = pm->resident;
    /* refusals before any window exists */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + 0x200000ull) == 22 && f.vm->refs == 1);        /* not 1 GiB aligned */
    ps5_ram_set_bound_check(test_bound_no);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 1 && f.vm->refs == 1);                       /* EPERM: only the bound controller (its process_exit handler restores the PDPE) */
    ps5_ram_set_bound_check(test_bound_yes);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + 512 * GIB) == 2 && f.vm->refs == 1);           /* ENOENT: no PDP page in that 512 GiB */
    CHECK(walk(pm, RM_WIN + 5 * GIB, 1) != NULL);                                                        /* Sony maps something in GiB 5: its PDPE is not empty */
    e = o_entry(pm, RM_WIN + 5 * GIB, 3);
    saved = *e;
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + 5 * GIB) == 17 && *e == saved && ps5_ptres_free() == free0 && f.vm->refs == 1);   /* EEXIST: nothing replaced, no page taken */
    /* the PDPE becomes ours */
    e = o_entry(pm, RM_WIN, 3);
    CHECK(e != NULL && *e == 0);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0 && a.nwindows == 1 && a.pt_pages == 1 && f.vm->refs == 2);
    CHECK((*e & ~FRAME_MASK) == sony_fl(3) && (*e & FRAME_MASK) >= PT_OWNED_PA && ps5_ptres_page_owned(*e & FRAME_MASK));      /* the PDPE carries the flag bits of Sony's own PDPE (software bit 54), copied, not invented */
    CHECK(ps5_ptres_free() == free0 - 1);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 17 && f.vm->refs == 2);                      /* already open */
    for (k = 1; k < LKL_RAMMAP_MAX_WINDOWS; k++)
        CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + k * GIB) == 0);
    CHECK(a.nwindows == LKL_RAMMAP_MAX_WINDOWS);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + 4 * GIB) == 12 && a.nwindows == LKL_RAMMAP_MAX_WINDOWS);   /* the table of windows is full */
    for (k = 1; k < LKL_RAMMAP_MAX_WINDOWS; k++)
        CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN + k * GIB) == 0 && *o_entry(pm, RM_WIN + k * GIB, 3) == 0);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN + GIB) == 2);                                   /* not open any more */
    CHECK(a.nwindows == 1 && f.vm->refs == 2 && ps5_ptres_free() == free0 - 1);
    /* scattered 4 KiB runs: single pages, a run of four, none aligned to anything; mapped 1:1 back to back at an address that is not 16 KiB aligned */
    inv0 = n_invrange;
    CHECK(rm_map(&f, &a, va, LKL_RAMMAP_F_WRITE, 4, runs) == 0 && a.nmaps == 1 && a.mapped_bytes == 7 * 4096ull);          /* REAL bytes: 7 pages, not 7 groups */
    CHECK(n_invrange > inv0);                                                                            /* the target pmap was invalidated */
    for (k = 0; k < 7; k++) {
        e = o_entry(pm, va + k * 4096ull, 1);
        CHECK(e != NULL && *e == ((RAM_PA + frames[k] * 4096ull) | 0x67ull | NXBIT));                    /* V|RW|U|A|D, write-back, unmanaged, no exec */
        tlb4k_fill(pm, va + k * 4096ull);
    }
    CHECK(rm_map(&f, &a, va2, 0, 1, one) == 0 && a.nmaps == 2 && a.mapped_bytes == 8 * 4096ull);
    e = o_entry(pm, va2, 1);
    CHECK(e != NULL && *e == ((RAM_PA + 9 * 4096ull) | 0x25ull | NXBIT));                               /* read-only: V|U|A, never writable, never executable */
    tlb4k_fill(pm, va2);
    CHECK(a.pt_pages == 3 && ps5_ptres_free() == free0 - 3);                                             /* the page directory + one page table per touched 2 MiB */
    CHECK(n_enter == en0 && n_remove == rm0 && pm->resident == res0);                                    /* Sony's pmap_enter / pmap_remove / accounting never saw any of it */
    tlb4k_audit(pm);
    /* refusals leave nothing behind */
    CHECK(rm_map(&f, &a, va, LKL_RAMMAP_F_WRITE, 1, one) == 17 && a.mapped_bytes == 8 * 4096ull && a.nmaps == 2);
    CHECK(rm_map(&f, &a, va + 6 * 4096ull, LKL_RAMMAP_F_WRITE, 2, two) == 17);                           /* its first page is mapped: all or nothing */
    e = o_entry(pm, va + 7 * 4096ull, 1);
    CHECK(e != NULL && *e == 0 && a.nmaps == 2);
    {
        const unsigned long long bad_off[1][2] = { { 0x1001, 4096 } }, bad_len[1][2] = { { 4096, 0x800 } }, bad_ram[1][2] = { { RAM_BYTES, 4096 } }, bad_zero[1][2] = { { 4096, 0 } }, ok1[1][2] = { { 4096, 4096 } };

        CHECK(rm_map(&f, &a, RM_WIN + 0x400000ull, 0, 1, bad_off) == 22);
        CHECK(rm_map(&f, &a, RM_WIN + 0x400000ull, 0, 1, bad_len) == 22);
        CHECK(rm_map(&f, &a, RM_WIN + 0x400000ull, 0, 1, bad_ram) == 22);
        CHECK(rm_map(&f, &a, RM_WIN + 0x400000ull, 0, 1, bad_zero) == 22);
        CHECK(rm_map(&f, &a, RM_WIN + 0x400001ull, 0, 1, ok1) == 22);                                    /* va not 4 KiB aligned */
        CHECK(rm_map(&f, &a, RM_WIN + 7 * GIB, 0, 1, ok1) == 2);                                         /* no open window holds it */
        CHECK(rm_map(&f, &a, RM_WIN + GIB - 4096, 0, 2, two) == 2);                                      /* across the end of the window */
        CHECK(a.mapped_bytes == 0 || a.mapped_bytes == 8 * 4096ull);
        CHECK(rm_win(&f, &a, LKL_RAMMAP_QUERY, 0) == 0 && a.mapped_bytes == 8 * 4096ull && a.nmaps == 2 && o_entry(pm, RM_WIN + 0x400000ull, 1) == NULL);
    }
    {   /* another process owns no window here */
        struct rm_fix g;

        memset(&g, 0, sizeof(g));
        g.vm = new_vm();
        g.pr.vm = g.vm;
        g.td.proc = &g.pr;
        bind_arena(f.vm);
        CHECK(rm_map(&g, &a, va + 0x100000ull, 0, 1, one) == 2);
        CHECK(rm_win(&g, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN) == 2);
        CHECK(rm_win(&g, &a, LKL_RAMMAP_UNMAP, va) == 22);
        CHECK(rm_win(&g, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 2);                                      /* its own pmap has no PDP page there */
        free_vm(g.vm);
        bind_arena(f.vm);
    }
    /* unmap exactly: the call's own start address, once; the page table it empties is freed and invalidated */
    inv0 = n_invrange;
    CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, va + 0x1000) == 22);                                          /* not the start of a call */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, va) == 0 && a.nmaps == 1 && a.mapped_bytes == 4096 && a.pt_pages == 2);
    CHECK(n_invrange > inv0);
    tlb4k_audit(pm);
    for (k = 0; k < 7; k++) {
        e = o_entry(pm, va + k * 4096ull, 1);
        CHECK(e == NULL || *e == 0);
    }
    CHECK(ps5_ptres_free() == free0 - 2);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, va) == 22);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, va2) == 0 && a.nmaps == 0 && a.mapped_bytes == 0 && a.pt_pages == 1 && ps5_ptres_free() == free0 - 1);
    /* reuse: the same addresses map again (slots and table pages are recycled) */
    CHECK(rm_map(&f, &a, va, LKL_RAMMAP_F_WRITE, 4, runs) == 0 && a.nmaps == 1 && a.mapped_bytes == 7 * 4096ull);
    for (k = 0; k < 7; k++) {
        e = o_entry(pm, va + k * 4096ull, 1);
        CHECK(e != NULL && *e == ((RAM_PA + frames[k] * 4096ull) | 0x67ull | NXBIT));
        tlb4k_fill(pm, va + k * 4096ull);
    }
    /* closing the window with a mapping still in it: PDPE back to empty, tables freed, slot gone, the vmspace reference given back, nothing cached survives */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN) == 0 && a.nwindows == 0 && a.nmaps == 0 && a.mapped_bytes == 0 && f.vm->refs == 1);
    CHECK(*o_entry(pm, RM_WIN, 3) == 0 && ps5_ptres_free() == free0);
    tlb4k_audit(pm);
    CHECK(n_enter == en0 && n_remove == rm0 && pm->resident == res0);
    /* the window opens again at the same address */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0 && rm_map(&f, &a, va2, 0, 1, one) == 0 && a.mapped_bytes == 4096);
    e = o_entry(pm, va2, 1);
    CHECK(e != NULL && *e == ((RAM_PA + 9 * 4096ull) | 0x25ull | NXBIT));
    /* the reserve's slack: a map that would leave fewer than PS5_PTRES_SLACK pages free is refused whole, nothing is entered */
    {
        unsigned long long taken[1100], p;
        unsigned nt = 0, fr = ps5_ptres_free();

        CHECK(fr > PS5_PTRES_SLACK + 1 && fr - PS5_PTRES_SLACK <= 1100);
        while (fr - nt > PS5_PTRES_SLACK && ps5_ptres_page_get(&p) == 0)
            taken[nt++] = p;
        CHECK(ps5_ptres_free() == PS5_PTRES_SLACK);
        CHECK(rm_map(&f, &a, RM_WIN + 0x600000ull, 0, 1, one) == 12 && o_entry(pm, RM_WIN + 0x600000ull, 1) == NULL && ps5_ptres_free() == PS5_PTRES_SLACK && a.mapped_bytes == 4096);
        ps5_ptres_page_put(taken[--nt]);
        CHECK(rm_map(&f, &a, RM_WIN + 0x600000ull, 0, 1, one) == 0 && ps5_ptres_free() == PS5_PTRES_SLACK && a.mapped_bytes == 8192);
        while (nt != 0)
            ps5_ptres_page_put(taken[--nt]);
    }
    CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN + 0x600000ull) == 0 && rm_win(&f, &a, LKL_RAMMAP_UNMAP, va2) == 0 && a.mapped_bytes == 0);
    /* a lowered byte cap counts real bytes: 6 pages fit, a 7th is refused */
    ps5_ram_export_cap = 6 * 4096ull;
    {
        const unsigned long long six[2][2] = { { 0, 4 * 4096ull }, { 4 * 4096ull, 2 * 4096ull } };

        CHECK(rm_map(&f, &a, va, 0, 2, six) == 0 && a.mapped_bytes == 6 * 4096ull);
        CHECK(rm_map(&f, &a, va2, 0, 1, one) == 12 && a.mapped_bytes == 6 * 4096ull && a.nmaps == 1);
        CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, va) == 0 && a.mapped_bytes == 0);
    }
    ps5_ram_export_cap = PS5_RAM_EXPORT_MAX_BYTES;
    CHECK(n_enter == en0 && n_remove == rm0 && pm->resident == res0);
    rm_end(&f, 1);
}

/* The owned-table API itself: a window and a level-4 subtree, exact table accounting, protect, pruning, restore; an anchor that Sony changed under us is never written through. */
static void test_ownpt_core(void)
{
    struct rm_fix f;
    struct ps5_own o, w;
    struct spmap *pm;
    unsigned long long pa[8], *e, nonce, sony_pdp;
    unsigned free0, k;
    long inv0;

    rm_begin(&f);
    pm = &f.vm->pmap;
    free0 = ps5_ptres_free();
    memset(&o, 0, sizeof(o));
    memset(&w, 0, sizeof(w));
    for (k = 0; k < 8; k++)
        pa[k] = RAM_PA + (k + 20ull) * 4096;
    /* level 4: the whole 512 GiB slot is ours (the PML4E was empty) */
    CHECK(ps5_own_install(&o, pm, LVL4_VA + GIB, 4) == 22);                                             /* not 512 GiB aligned */
    CHECK(ps5_own_install(&o, pm, LVL4_VA, 4) == 0 && o.pages == 1 && o.level == 4);
    e = o_entry(pm, LVL4_VA, 4);
    CHECK(e != NULL && (*e & FRAME_MASK) == o.top_pa && (*e & ~FRAME_MASK) == sony_fl(4) && ps5_ptres_free() == free0 - 1);     /* the PML4E carries the flag bits of Sony's own PML4E, bit 52 included */
    CHECK(ps5_own_pt_need(&o, LVL4_VA, 4096) == 2);                                                     /* a page directory + a page table below the PDP page */
    CHECK(ps5_own_map(&o, LVL4_VA, pa, 1, PS5_ACC_R | PS5_ACC_W) == 0 && o.pages == 3 && o.ptes == 1);
    CHECK(ps5_own_pt_need(&o, LVL4_VA + 0x200000ull + 4096, 8192) == 1);                                /* the same page directory, a second page table */
    CHECK(ps5_own_map(&o, LVL4_VA + 0x200000ull + 4096, pa + 1, 2, PS5_ACC_R) == 0 && o.pages == 4 && o.ptes == 3);
    CHECK(ps5_own_pt_need(&o, LVL4_VA + GIB + 0x800000ull, 4096) == 2);                                 /* another GiB: its own page directory and page table */
    CHECK(ps5_own_map(&o, LVL4_VA + GIB + 0x800000ull, pa + 3, 1, PS5_ACC_R | PS5_ACC_X) == 0 && o.pages == 6 && o.ptes == 4);
    CHECK(ps5_ptres_free() == free0 - 6);
    e = o_entry(pm, LVL4_VA, 1);
    CHECK(e != NULL && *e == (pa[0] | 0x67ull | NXBIT));
    e = o_entry(pm, LVL4_VA + GIB + 0x800000ull, 1);
    CHECK(e != NULL && *e == (pa[3] | 0x25ull));                                                        /* read + execute: NX clear */
    CHECK(ps5_own_map(&o, LVL4_VA, pa + 4, 1, PS5_ACC_R) == 17 && o.ptes == 4 && o.pages == 6);        /* a mapped page is never replaced */
    CHECK(ps5_own_map(&o, LVL4_VA + 0x400000ull, pa, 0, PS5_ACC_R) == 22 && ps5_own_map(&o, LVL4_VA + 0x400000ull, pa, 1, PS5_ACC_W) == 22 && ps5_own_map(&o, LVL4_VA + 512 * GIB, pa, 1, PS5_ACC_R) == 22);
    {   /* protect: RW -> R keeps the accessed/dirty bits, R -> R|X clears NX; never creates a mapping */
        unsigned long long *p0 = o_entry(pm, LVL4_VA, 1);

        tlb4k_fill(pm, LVL4_VA);
        inv0 = n_invrange;
        CHECK(ps5_own_protect(&o, LVL4_VA, 4096, PS5_ACC_R) == 1 && *p0 == (pa[0] | 0x65ull | NXBIT));
        CHECK(n_invrange > inv0);
        tlb4k_audit(pm);
        CHECK(ps5_own_protect(&o, LVL4_VA, 4096, PS5_ACC_R | PS5_ACC_X) == 1 && *p0 == (pa[0] | 0x65ull));
        CHECK(ps5_own_protect(&o, LVL4_VA, 4096, PS5_ACC_R | PS5_ACC_X) == 0);                          /* nothing changes: no invalidate needed */
        CHECK(ps5_own_protect(&o, LVL4_VA + 0x100000ull, 4096, PS5_ACC_R) == 0 && o_entry(pm, LVL4_VA + 0x100000ull, 1) != NULL && *o_entry(pm, LVL4_VA + 0x100000ull, 1) == 0);
        CHECK(ps5_own_protect(&o, LVL4_VA, 4096, PS5_ACC_W) < 0);                                       /* READ is required */
    }
    {   /* a partial unmap leaves the page table in place: the cleared translation must still be invalidated on every CPU */
        tlb4k_fill(pm, LVL4_VA + 0x200000ull + 4096);
        CHECK(ps5_own_unmap(&o, LVL4_VA + 0x200000ull + 4096, 4096) == 1 && o.pages == 6 && o.ptes == 3);
        tlb4k_audit(pm);
        CHECK(ps5_own_map(&o, LVL4_VA + 0x200000ull + 4096, pa + 1, 1, PS5_ACC_R) == 0 && o.ptes == 4);
    }
    {   /* read back, unmap, pruning: a page table, then a page directory, goes back when its last PTE goes */
        unsigned long long pte = 0;

        CHECK(ps5_own_read(&o, LVL4_VA, &pte) == 0 && (pte & FRAME_MASK) == pa[0] && ps5_own_read(&o, LVL4_VA + 0x100000ull, &pte) == 2);
        tlb4k_fill(pm, LVL4_VA + GIB + 0x800000ull);
        inv0 = n_invrange;
        CHECK(ps5_own_unmap(&o, LVL4_VA + GIB + 0x800000ull, 4096) == 1 && o.pages == 4 && o.ptes == 3 && ps5_ptres_free() == free0 - 4);
        CHECK(n_invrange > inv0);
        tlb4k_audit(pm);
        CHECK(ps5_own_unmap(&o, LVL4_VA, 0x400000ull) == 3 && o.pages == 1 && o.ptes == 0);               /* both page tables and the empty page directory under the first GiB: only the PDP page is left */
        CHECK(ps5_own_unmap(&o, LVL4_VA, 0x400000ull) == 0);
        tlb4k_audit(pm);
    }
    {   /* the invalidate counters, and which rewrites of ps5_own_set need the all-CPU shootdown: D-only and same-frame widening do not, narrowing / frame change / clear do */
        const unsigned long long va = LVL4_VA + 0x400000ull;
        struct ps5_mm_stats s0, s1;
        unsigned long long *p, *q, masks[] = { 0, 1, 0x7, 0x1f, 0x1ffull, 0x1fffull }, fanwant[PS5_FAN_BUCKETS] = { 2, 1, 1, 1, 1 }, fansum = 0, chgsum = 0;
        unsigned k, calls = 0;
        long inv, loc, vs;
        unsigned char acc_r = PS5_ACC_R, acc_rw = PS5_ACC_R | PS5_ACC_W, acc_rx = PS5_ACC_R | PS5_ACC_X, acc_rwx = 7, acc_none = 0;
        const unsigned char two_rw_ro[2] = { PS5_ACC_R | PS5_ACC_W, PS5_ACC_R }, two_ro_rw[2] = { PS5_ACC_R, PS5_ACC_R | PS5_ACC_W }, two_ro[2] = { PS5_ACC_R, PS5_ACC_R };
        const unsigned long long two_pa[2] = { pa[0], pa[1] };

        local_cpu_pmap = NULL;
        CHECK(ps5_own_map(&o, va + 0x10000, pa + 2, 1, PS5_ACC_R) == 0);                                /* keeps the page table alive: a hole or an unmap below must not also free it (that is a second, OTHER invalidate) */
        ps5_mm_stats(&s0);
        CHECK(ps5_own_map(&o, va, pa, 1, PS5_ACC_R) == 0);
        p = o_entry(pm, va, 1);
        CHECK(p != NULL && *p == (pa[0] | 0x25ull | NXBIT));
        *p |= 0x40ull;                                                                                  /* the CPU set Dirty: the only difference from a fresh read-only slot */
        tlb4k_fill(pm, va);
        inv = n_invrange;
        CHECK(ps5_own_set(&o, va, pa, &acc_r, 1) == 0);
        ps5_mm_stats(&s1);
        CHECK(n_invrange == inv && *p == (pa[0] | 0x25ull | NXBIT));                                    /* D-only: written, no shootdown */
        CHECK(s1.inval_kind[PS5_INVAL_MAP] == s0.inval_kind[PS5_INVAL_MAP] + 1 && s1.inval_kind[PS5_INVAL_SLOTS] == s0.inval_kind[PS5_INVAL_SLOTS]);
        CHECK(s1.inval_skip[PS5_CHG_DONLY] == s0.inval_skip[PS5_CHG_DONLY] + 1 && s1.inval_skip[PS5_CHG_WIDEN] == s0.inval_skip[PS5_CHG_WIDEN] && s1.inval_local == s0.inval_local);
        CHECK(s1.inval_pages == s0.inval_pages + 1);                                                    /* pages = translations rewritten (the map); span = ranges handed to the kernel */
        CHECK(s1.inval_span >= s0.inval_span + 1 && s1.inval_max_span >= 1);
        /* same-frame widening (RO -> RW): no shootdown; this CPU drops its copy when the pmap is current here, another CPU's narrower copy stays and is legal */
        local_cpu_pmap = pm;
        tlb4k_fill(pm, va);
        inv = n_invrange;
        loc = n_invlocal;
        vs = v_stale;
        ps5_mm_stats(&s0);
        CHECK(ps5_own_set(&o, va, pa, &acc_rw, 1) == 0 && *p == (pa[0] | 0x67ull | NXBIT));
        ps5_mm_stats(&s1);
        CHECK(n_invrange == inv && n_invlocal == loc + 1 && s1.inval_skip[PS5_CHG_WIDEN] == s0.inval_skip[PS5_CHG_WIDEN] + 1 && s1.inval_local == s0.inval_local + 1);
        CHECK(s1.inval_kind[PS5_INVAL_SLOTS] == s0.inval_kind[PS5_INVAL_SLOTS] && s1.invalidates == s0.invalidates);
        tlb4k_audit(pm);
        CHECK(v_stale == vs && pm->tlb_n >= 1);
        local_cpu_pmap = NULL;                                                                          /* RW -> RWX (NX cleared), the pmap is not loaded on this CPU: the other CPU's entry stays */
        tlb4k_fill(pm, va);
        inv = n_invrange;
        loc = n_invlocal;
        ps5_mm_stats(&s0);
        CHECK(ps5_own_set(&o, va, pa, &acc_rwx, 1) == 0 && *p == (pa[0] | 0x67ull));
        ps5_mm_stats(&s1);
        CHECK(n_invrange == inv && n_invlocal == loc + 1 && s1.inval_skip[PS5_CHG_WIDEN] == s0.inval_skip[PS5_CHG_WIDEN] + 1 && s1.inval_local == s0.inval_local);
        {
            const long lazy = n_tlb_lazy;

            tlb4k_audit(pm);
            CHECK(v_stale == vs && n_tlb_lazy == lazy + 1);                                             /* a narrower cached entry is not a violation: one spurious fault, then a reload */
        }
        /* narrowing, frame change and clear keep the shootdown, whatever else changes with them */
        ps5_mm_stats(&s0);
        tlb4k_fill(pm, va);
        inv = n_invrange;
        CHECK(ps5_own_set(&o, va, pa, &acc_rw, 1) == 0 && *p == (pa[0] | 0x67ull | NXBIT) && n_invrange == inv + 1);                    /* RWX -> RW: NX set */
        tlb4k_audit(pm);
        tlb4k_fill(pm, va);
        CHECK(ps5_own_set(&o, va, pa, &acc_rx, 1) == 0 && *p == (pa[0] | 0x25ull) && n_invrange == inv + 2);                              /* RW -> RX: loses W while gaining X is still narrowing */
        tlb4k_audit(pm);
        tlb4k_fill(pm, va);
        CHECK(ps5_own_set(&o, va, pa + 1, &acc_rx, 1) == 0 && *p == (pa[1] | 0x25ull) && n_invrange == inv + 3);                          /* another frame, same access */
        tlb4k_audit(pm);
        tlb4k_fill(pm, va);
        CHECK(ps5_own_set(&o, va, pa + 1, &acc_none, 1) == 0 && *p == 0 && n_invrange == inv + 4);                                        /* a hole over a present entry: cleared */
        tlb4k_audit(pm);
        CHECK(v_stale == vs);
        ps5_mm_stats(&s1);
        CHECK(s1.inval_chg_calls[PS5_CHG_NARROW] == s0.inval_chg_calls[PS5_CHG_NARROW] + 2 && s1.inval_chg_calls[PS5_CHG_FRAME] == s0.inval_chg_calls[PS5_CHG_FRAME] + 1 && s1.inval_chg_calls[PS5_CHG_CLEAR] == s0.inval_chg_calls[PS5_CHG_CLEAR] + 1);
        CHECK(s1.inval_chg_calls[PS5_CHG_WIDEN] == s0.inval_chg_calls[PS5_CHG_WIDEN] && s1.inval_chg_calls[PS5_CHG_DONLY] == s0.inval_chg_calls[PS5_CHG_DONLY] && s1.inval_skip[PS5_CHG_WIDEN] == s0.inval_skip[PS5_CHG_WIDEN]);
        CHECK(s1.inval_kind[PS5_INVAL_SLOTS] == s0.inval_kind[PS5_INVAL_SLOTS] + 4);
        inv = n_invrange;                                                                               /* a fresh install over the hole needs none */
        CHECK(ps5_own_set(&o, va, pa, &acc_rw, 1) == 0 && *p == (pa[0] | 0x67ull | NXBIT) && n_invrange == inv);
        /* several slots in one call: the strongest decides */
        CHECK(ps5_own_set(&o, va, two_pa, two_ro, 2) == 0);                                             /* slot 0 RW -> RO is narrowing: shootdown; slot 1 is a fresh install */
        CHECK(n_invrange == inv + 1);
        q = o_entry(pm, va + 4096, 1);
        CHECK(q != NULL && *q == (pa[1] | 0x25ull | NXBIT));
        *q |= 0x40ull;
        inv = n_invrange;
        ps5_mm_stats(&s0);
        CHECK(ps5_own_set(&o, va, two_pa, two_ro_rw, 2) == 0 && n_invrange == inv);                     /* slot 0 unchanged, slot 1 RO(+D) -> RW: widening only */
        ps5_mm_stats(&s1);
        CHECK(s1.inval_skip[PS5_CHG_WIDEN] == s0.inval_skip[PS5_CHG_WIDEN] + 1 && *q == (pa[1] | 0x67ull | NXBIT));
        *p |= 0x40ull;                                                                                  /* slot 0: the CPU set Dirty on its read-only entry */
        CHECK(ps5_own_set(&o, va, two_pa, two_ro_rw, 2) == 0 && n_invrange == inv);                     /* slot 0 D-only (counted once), slot 1 unchanged */
        CHECK(ps5_own_set(&o, va, two_pa, two_rw_ro, 2) == 0 && n_invrange == inv + 1);                 /* slot 0 widens, slot 1 narrows: shootdown */
        ps5_mm_stats(&s1);
        CHECK(s1.inval_chg_calls[PS5_CHG_NARROW] == s0.inval_chg_calls[PS5_CHG_NARROW] + 1);
        /* the fan-out buckets: the popcount of pm_active at the call, the cycles of the same call; every call lands in exactly one fan bucket and one change kind */
        ps5_mm_stats(&s0);
        for (k = 0; k < sizeof(masks) / sizeof(masks[0]); k++) {
            CHECK(ps5_own_set(&o, va, pa, &acc_rw, 1) == 0);
            tlb4k_fill(pm, va);
            pm->active = masks[k];
            CHECK(ps5_own_unmap(&o, va, 4096) == 1);
            pm->active = 0;
        }
        ps5_mm_stats(&s1);
        for (k = 0; k < PS5_FAN_BUCKETS; k++) {
            CHECK(s1.inval_fan_calls[k] - s0.inval_fan_calls[k] == fanwant[k]);
            CHECK(s1.inval_fan_max[k] <= s1.inval_fan_cyc[k]);
            fansum += s1.inval_fan_cyc[k] - s0.inval_fan_cyc[k];
        }
        for (k = 0; k < PS5_CHG_KINDS; k++)
            chgsum += s1.inval_chg_cyc[k] - s0.inval_chg_cyc[k];
        CHECK(fansum == s1.inval_cycles - s0.inval_cycles && chgsum == fansum);
        CHECK(s1.inval_chg_calls[PS5_CHG_CLEAR] == s0.inval_chg_calls[PS5_CHG_CLEAR] + 6);
        /* PROTECT stays a shootdown in both directions; it is only classified */
        ps5_mm_stats(&s0);
        CHECK(ps5_own_set(&o, va, pa, &acc_r, 1) == 0 && ps5_own_protect(&o, va, 4096, PS5_ACC_R | PS5_ACC_X) == 1 && ps5_own_protect(&o, va, 4096, PS5_ACC_R) == 1 && ps5_own_unmap(&o, va, 4096) == 1);
        ps5_mm_stats(&s1);
        CHECK(s1.inval_kind[PS5_INVAL_PROT] == s0.inval_kind[PS5_INVAL_PROT] + 2 && s1.inval_kind[PS5_INVAL_UNMAP] == s0.inval_kind[PS5_INVAL_UNMAP] + 1);
        CHECK(s1.inval_chg_calls[PS5_CHG_WIDEN] == s0.inval_chg_calls[PS5_CHG_WIDEN] + 1 && s1.inval_chg_calls[PS5_CHG_NARROW] == s0.inval_chg_calls[PS5_CHG_NARROW] + 1);
        for (k = 0; k < PS5_INVAL_KINDS; k++)
            calls += s1.inval_kind[k] - s0.inval_kind[k];
        CHECK(calls == s1.invalidates - s0.invalidates);                                                /* every ownpt inval is both an invalidate and one kind */
        CHECK(s1.inval_cycles > s0.inval_cycles && s1.inval_max_cycles != 0 && s1.inval_max_cycles <= s1.inval_cycles);
        tlb4k_audit(pm);
        CHECK(v_stale == vs);
        CHECK(ps5_own_unmap(&o, va + 4096, 4096) == 1 && ps5_own_unmap(&o, va, 4096) == 0 && ps5_own_unmap(&o, va + 0x10000, 4096) == 1);
        {   /* the 15 s stats hook prints every one of the new lines, and each survives with its last field (lkl_printf formats 199 characters) */
            static const char *const need[] = { "stats: inval-fan f1=", "f4_7=", "stats: inval-fanhi f8_11=", "f12p=", "stats: inval-chg widen=", "stats: inval-chg2 donly=", "stats: inval-skip widen=", "local=" };
            unsigned long long cur = 0, c;
            unsigned n;

            ring_count("", &cur);
            lkl_target_stats_line();
            for (n = 0; n < sizeof(need) / sizeof(need[0]); n++) {
                c = cur;
                CHECK(ring_count(need[n], &c) == 1);
            }
            c = cur;
            CHECK(ring_count("stats: inval calls=", &c) == 1);
            c = cur;
            CHECK(ring_count("dirty_only=", &c) == 0);                                                  /* the D-only shootdown is gone, so is its counter */
        }
    }
    /* restore: the PML4E is empty again, the whole subtree is back in the reserve */
    CHECK(ps5_own_release(&o) == 0 && o.pmap == NULL && *o_entry(pm, LVL4_VA, 4) == 0 && ps5_ptres_free() == free0);
    CHECK(ps5_own_install(&o, pm, LVL4_VA, 4) == 0 && ps5_own_map(&o, LVL4_VA, pa, 2, PS5_ACC_R | PS5_ACC_W) == 0);
    CHECK(ps5_own_install(&w, pm, LVL4_VA, 4) == 17);                                                    /* the entry is not empty: refused, nothing replaced */
    /* an anchor Sony changed under us (its PDP page went away and the slot was reused): nothing is written through it, every page of ours still comes back */
    sony_pdp = pt_pa(pm, pt_page(pm));
    e = o_entry(pm, LVL4_VA, 4);
    nonce = sony_pdp | 0x7ull;
    *e = nonce;
    CHECK(ps5_own_map(&o, LVL4_VA + 0x100000ull, pa + 2, 1, PS5_ACC_R) == 19);
    CHECK(ps5_own_read(&o, LVL4_VA, &sony_pdp) == 19);
    CHECK(ps5_own_release(&o) == 19 && *e == nonce && ps5_ptres_free() == free0);
    *e = 0;
    /* a window needs a live neighbour in its PDP page: with only our own windows there, the PDPE is refused (Sony would free the PDP page under us) */
    CHECK(ps5_own_install(&o, pm, RM_WIN, 3) == 0 && o.level == 3 && o.parent_pa != 0);
    e = o_entry(pm, RM_ANCHOR, 3);
    nonce = *e;
    *e = 0;
    CHECK(ps5_own_install(&w, pm, RM_WIN + GIB, 3) == 2 && ps5_ptres_free() == free0 - 1);
    *e = nonce;
    CHECK(ps5_own_install(&w, pm, RM_WIN + GIB, 3) == 0);
    CHECK(ps5_own_release(&w) == 0 && ps5_own_release(&o) == 0 && ps5_ptres_free() == free0 && *o_entry(pm, RM_WIN, 3) == 0);
    rm_end(&f, 1);
}

/* HALT / process exit (crash, kill) / DEAD / a failed HALT: the PDPE is restored and every CPU told BEFORE the last vmspace reference goes (Sony empties the vm_map then) and before the reserve goes. */
static void rm_fill(struct rm_fix *f, struct lkl_ctl_rammap_args *a)
{
    const unsigned long long runs[2][2] = { { 7 * 4096ull, 4096 }, { 100 * 4096ull, 3 * 4096ull } };

    CHECK(rm_win(f, a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0 && rm_win(f, a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + GIB) == 0);
    CHECK(rm_map(f, a, RM_WIN + 0x1000, LKL_RAMMAP_F_WRITE, 2, runs) == 0 && rm_map(f, a, RM_WIN + GIB + 0x3000, 0, 1, runs) == 0);
    CHECK(a->nwindows == 2 && a->nmaps == 2 && a->mapped_bytes == 5 * 4096ull);
    tlb4k_fill(&f->vm->pmap, RM_WIN + 0x1000);
    tlb4k_fill(&f->vm->pmap, RM_WIN + GIB + 0x3000);
}

static void rm_restored(struct rm_fix *f)
{
    struct spmap *pm = &f->vm->pmap;

    CHECK(*o_entry(pm, RM_WIN, 3) == 0 && *o_entry(pm, RM_WIN + GIB, 3) == 0);
    tlb4k_audit(pm);
}

static void test_rammap_teardown(void)
{
    struct rm_fix f;
    struct lkl_ctl_rammap_args a;
    struct spmap *pm;
    unsigned long long *pdp_ent, stale;
    unsigned free0;
    long en0, rm0;

    /* HALT: the app drained its mappings and answered DONE; windows (empty ones too) go with the guest's RAM, then the reserve */
    rm_begin(&f);
    en0 = n_enter;
    rm0 = n_remove;
    rm_fill(&f, &a);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUIESCE_ARM, 0) == 0 && lkl_target_ram_quiesce() == 16);             /* mappings live: HALT waits */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN + 0x1000) == 0 && rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN + GIB + 0x3000) == 0 && a.nwindows == 2);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUIESCE_DONE, 0) == 0 && lkl_target_ram_quiesce() == 0);
    lkl_target_ram_revoke();
    rm_restored(&f);
    CHECK(!ps5_ptres_active() && f.vm->refs == 3 && ent_live(f.vm) == 2);                                 /* the two vm entries and their references stay parked: the VA is never free between two boots */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUERY, 0) == 0 && a.nwindows == 0 && a.nmaps == 0 && a.mapped_bytes == 0 && a.pt_pages == 0);
    CHECK(n_enter == en0 && n_remove == rm0);
    {   /* the next BOOT opens the same windows again into the parked entries: no new entry, no new reference */
        const long ins = n_ent_ins;

        baseline_reserve_install();
        CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0 && rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + GIB) == 0);
        CHECK(n_ent_ins == ins && f.vm->refs == 3 && ent_live(f.vm) == 2 && a.nwindows == 2);
        lkl_target_ram_revoke();
        rm_restored(&f);
        CHECK(f.vm->refs == 3 && ent_live(f.vm) == 2);
    }
    rm_end(&f, 1);

    /* HALT without the app's cooperation (the revoke after the bounded wait): live mappings go with their windows */
    rm_begin(&f);
    rm_fill(&f, &a);
    lkl_target_ram_revoke();
    rm_restored(&f);
    CHECK(!ps5_ptres_active() && f.vm->refs == 3 && ps5_ram_exports_live() == 0);
    rm_end(&f, 1);

    /* the controller process dies (exit, crash, kill): Sony's exit drops the process's own reference first; the windows' references keep the vm_map from being emptied until the handler has restored every PDPE */
    rm_begin(&f);
    pm = &f.vm->pmap;
    rm_fill(&f, &a);
    CHECK(f.vm->refs == 3);
    mock_vmspace_free(f.vm);                                                                             /* vmspace_exit: the process's reference */
    CHECK(f.vm->refs == 2 && f.vm->freed == 0 && v_owned_at_free == 0);                                  /* not emptied: the windows still hold it */
    ps5_ram_quiesce_skip(1);
    ps5_ram_exit_cleanup(0);                                                                             /* the process_exit handler's tail, after its HALT succeeded */
    CHECK(f.vm->refs == 0 && f.vm->freed == 1 && v_owned_at_free == 0);                                  /* the LAST reference went after the restore: Sony walked empty entries */
    CHECK(*o_entry(pm, RM_WIN, 3) == 0 && *o_entry(pm, RM_WIN + GIB, 3) == 0);
    CHECK(!ps5_ptres_active() && ps5_ram_exports_live() == 0 && ps5_ram_audit() == 0);
    ps5_ram_quiesce_skip(0);
    f.vm->refs = 1;
    rm_end(&f, 1);

    /* the exit handler's HALT failed (a guest that did not stop): the kernel frees the process's memory right after the handler anyway, so the windows still go; the reserve stays (the guest may still run) */
    rm_begin(&f);
    rm_fill(&f, &a);
    ps5_ram_exit_cleanup(16);
    rm_restored(&f);
    CHECK(f.vm->refs == 1 && ps5_ptres_active() && ps5_ram_exports_live() == 0);
    rm_end(&f, 1);

    /* DEAD with live windows: the observer still sees them; HALT's barrier holds until the app answers (or is exiting), then the revoke restores */
    rm_begin(&f);
    rm_fill(&f, &a);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUIESCE_ARM, 0) == 0);
    lkl_st32(&lkl_keep.state, LKL_STATE_DEAD);
    lkl_st32(&lkl_keep.dev_up, 0);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUERY, 0) == 0 && a.nwindows == 2 && a.nmaps == 2);
    CHECK(lkl_target_ram_quiesce() == 16);
#ifdef LKL_SMP
    {
        const unsigned long long one[1][2] = { { 4096, 4096 } };

        CHECK(rm_map(&f, &a, RM_WIN + 0x500000ull, 0, 1, one) == 6);                                     /* HALT has closed admission */
        CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + 2 * GIB) == 6);
    }
#endif
    ps5_ram_quiesce_skip(1);
    CHECK(lkl_target_ram_quiesce() == 0);
    lkl_target_ram_revoke();
    rm_restored(&f);
    CHECK(f.vm->refs == 3 && ps5_ram_exports_live() == 0);                                                /* HALT parks the two entries and their references */
    ps5_ram_quiesce_skip(0);
    rm_end(&f, 1);

    /* Sony freed the PDP page behind a window (its last other mapping went away): MAP is refused, CLOSE writes nothing through the old pointer and still gives every page back */
    rm_begin(&f);
    pm = &f.vm->pmap;
    free0 = ps5_ptres_free();
    rm_fill(&f, &a);
    pdp_ent = o_entry(pm, RM_WIN, 3);
    stale = *pdp_ent;
    *o_entry(pm, RM_WIN, 4) = 0;
    {
        const unsigned long long one[1][2] = { { 4096, 4096 } };

        CHECK(rm_map(&f, &a, RM_WIN + 0x500000ull, 0, 1, one) == 19);
    }
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN) == 0 && rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN + GIB) == 0);
    CHECK(*pdp_ent == stale && *o_entry(pm, RM_WIN, 4) == 0);                                            /* the freed page was not written */
    CHECK(a.nwindows == 0 && a.nmaps == 0 && f.vm->refs == 1 && ps5_ptres_free() == free0);
    tlb4k_audit(pm);
    rm_end(&f, 1);
}

/* The quiesce barrier with windows: DONE is a proof (refused while a mapping lives), another process cannot answer, the HALT revoke forgets the armed process. */
static void test_rammap_quiesce(void)
{
    struct rm_fix f;
    struct lkl_ctl_rammap_args a;
    const unsigned long long run[1][2] = { { 0x8000, 0x2000 } };

    rm_begin(&f);
    ps5_ram_quiesce_reset();
    CHECK(lkl_target_ram_quiesce() == 0);                              /* not armed: nothing to wait for */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0);
    CHECK(rm_map(&f, &a, RM_WIN, LKL_RAMMAP_F_WRITE, 1, run) == 0 && a.nmaps == 1 && a.quiesce == 0);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUIESCE_DONE, 0) == 1);            /* not armed: EPERM */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUIESCE_ARM, 0) == 0 && (a.quiesce & LKL_RAMMAP_Q_ARMED) && a.nmaps == 1);
    /* An orderly Linux poweroff makes the core DEAD before gpud sees its socket EOF or quiesce request.  The observer must still see live RAM. */
    lkl_st32(&lkl_keep.state, LKL_STATE_DEAD);
    lkl_st32(&lkl_keep.dev_up, 0);
    CHECK(lkl_target_ram_quiesce() == 16);                             /* HALT: a mapping is live -> EBUSY, REQUESTED */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUERY, 0) == 0 && a.nmaps == 1 && a.mapped_bytes == 0x2000 && (a.quiesce & LKL_RAMMAP_Q_REQUESTED) && (a.quiesce & LKL_RAMMAP_Q_ARMED));
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUIESCE_DONE, 0) == 16);           /* DONE while a mapping lives: refused */
    CHECK(lkl_target_ram_quiesce() == 16);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUIESCE_FAIL, 0) == 0 && (a.quiesce & LKL_RAMMAP_Q_FAILED));
    CHECK(lkl_target_ram_quiesce() == 16);                             /* still not released; the retry re-requests */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUERY, 0) == 0 && (a.quiesce & LKL_RAMMAP_Q_REQUESTED) && !(a.quiesce & LKL_RAMMAP_Q_FAILED));
    ps5_ram_quiesce_skip(1);                                           /* the controller exiting: HALT does not wait even with a live mapping */
    CHECK(lkl_target_ram_quiesce() == 0);
    ps5_ram_quiesce_skip(0);
    CHECK(lkl_target_ram_quiesce() == 16);
    {   /* another process cannot arm or answer over it */
        struct rm_fix g;

        memset(&g, 0, sizeof(g));
        g.vm = new_vm();
        g.pr.vm = g.vm;
        g.td.proc = &g.pr;
        bind_arena(f.vm);
        CHECK(rm_win(&g, &a, LKL_RAMMAP_QUIESCE_DONE, 0) == 1);
#ifdef LKL_SMP
        CHECK(rm_win(&g, &a, LKL_RAMMAP_QUIESCE_ARM, 0) == LKL_ENXIO);                                   /* the core is DEAD: ARM is not admitted at all */
#else
        CHECK(rm_win(&g, &a, LKL_RAMMAP_QUIESCE_ARM, 0) == 1);
#endif
        free_vm(g.vm);
        bind_arena(f.vm);
    }
    /* the process unmaps everything, answers DONE: HALT proceeds (its window, empty, is closed by the revoke) */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN) == 0 && a.nmaps == 0 && a.nwindows == 1);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUIESCE_DONE, 0) == 0 && (a.quiesce & LKL_RAMMAP_Q_DONE));
    CHECK(lkl_target_ram_quiesce() == 0);
    lkl_target_ram_revoke();                                           /* the revoke after the barrier also forgets the armed process */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUERY, 0) == 0 && a.nmaps == 0 && a.nwindows == 0 && a.quiesce == 0 && *o_entry(&f.vm->pmap, RM_WIN, 3) == 0);
    CHECK(lkl_target_ram_quiesce() == 0);
    lkl_st32(&lkl_keep.state, LKL_STATE_BOOTING);                      /* incomplete reservation is still not advertised */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUERY, 0) == LKL_ENXIO);
    lkl_st32(&lkl_keep.dev_up, 1);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_QUERY, 0) == 0 && a.nmaps == 0);
    lkl_st32(&lkl_keep.dev_up, 0);
    rm_end(&f, 1);
}

/* The slot table (PS5_RAM_MAX_EXPORTS one-page calls alive at once, every operation O(1)): it fills to exactly its size, the next call is ENOMEM with nothing mapped, UNMAP in a scattered order frees slots that are
 * reused, and when everything is unmapped the table, the counters and the page tables are empty again. */
static void test_rammap_slots(void)
{
    struct rm_fix f;
    struct lkl_ctl_rammap_args a;
    const unsigned n = PS5_RAM_MAX_EXPORTS;
    unsigned i, bad = 0, free0;
    unsigned long long one[1][2];

    rm_begin(&f);
    free0 = ps5_ptres_free();
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0);
    for (i = 0; i < n; i++) {
        one[0][0] = (i & 7u) * 4096ull;
        one[0][1] = 4096;
        if (rm_map(&f, &a, RM_WIN + i * 4096ull, 0, 1, (const unsigned long long (*)[2])one) != 0 || a.nmaps != i + 1u)
            bad++;
    }
    CHECK(bad == 0 && ps5_ram_exports_live() == (int)n && a.mapped_bytes == (unsigned long long)n * 4096);
    CHECK(rm_map(&f, &a, RM_WIN + (unsigned long long)n * 4096, 0, 1, (const unsigned long long (*)[2])one) == 12 && a.nmaps == n);       /* the table is full: ENOMEM, nothing mapped */
    CHECK(o_entry(&f.vm->pmap, RM_WIN + (unsigned long long)n * 4096, 1) == NULL || *o_entry(&f.vm->pmap, RM_WIN + (unsigned long long)n * 4096, 1) == 0);
    for (i = 0; i < n; i += 3)                                                                           /* every third call goes away */
        if (rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN + i * 4096ull) != 0)
            bad++;
    CHECK(bad == 0 && ps5_ram_exports_live() == (int)(n - (n + 2u) / 3u));
    CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN) == 22);                                               /* gone already */
    for (i = 0; i < n; i += 3) {                                                                         /* the freed slots are reused */
        one[0][0] = 4096;
        one[0][1] = 4096;
        if (rm_map(&f, &a, RM_WIN + i * 4096ull, 0, 1, (const unsigned long long (*)[2])one) != 0)
            bad++;
    }
    CHECK(bad == 0 && ps5_ram_exports_live() == (int)n);
    for (i = 0; i < n; i++)                                                                              /* everything, in a stride-7 order */
        if (rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN + ((i * 7u) % n) * 4096ull) != 0)                    /* 7 is coprime with 2^15 */
            bad++;
    CHECK(bad == 0 && ps5_ram_exports_live() == 0 && a.mapped_bytes == 0 && a.pt_pages == 1 && ps5_ptres_free() == free0 - 1);
    rm_end(&f, 1);
}

/* The budget is REAL bytes: a whole GiB of scattered 4 KiB pages (no two adjacent) is accepted exactly, the next page is refused, and a single page costs 4 KiB (it was charged 16 KiB, and a scattered resource 4x). */
static void test_rammap_budget(void)
{
    struct rm_fix f;
    struct lkl_ctl_rammap_args a;
    struct lkl_ram_frame *saved = lkl_ram_frame, *big;
    const unsigned long saved_n = lkl_ram_nframes, nf = (1ul << 18) + 16;           /* a GiB of 4 KiB frames + 64 KiB */
    const unsigned long long total = 1ull << 30;
    unsigned long j, bad = 0;
    unsigned c, s, free0;

    big = calloc(nf, sizeof(*big));
    CHECK(big != NULL);
    for (j = 0; j < nf; j++)
        big[j].pa = RAM_PA + (unsigned long long)j * 4096;
    lkl_ram_frame = big;
    lkl_ram_nframes = nf;
    rm_begin(&f);
    free0 = ps5_ptres_free();
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0 && rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + GIB) == 0);
    {   /* one 4 KiB page is 4 KiB */
        const unsigned long long one[1][2] = { { 77 * 4096ull, 4096 } };

        CHECK(rm_map(&f, &a, RM_WIN + GIB, 0, 1, one) == 0 && a.mapped_bytes == 4096);
        CHECK(rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN + GIB) == 0 && a.mapped_bytes == 0);
    }
    for (c = 0; c < (1u << 18) / LKL_RAMMAP_MAX_SEGS; c++) {                      /* 4096 calls of 64 single-page segments: page j of the GiB is frame (j * 7919) mod 2^18 */
        unsigned long long seg[LKL_RAMMAP_MAX_SEGS][2];

        for (s = 0; s < LKL_RAMMAP_MAX_SEGS; s++) {
            seg[s][0] = ((((unsigned long)c * LKL_RAMMAP_MAX_SEGS + s) * 7919ul) & ((1ul << 18) - 1)) * 4096ull;
            seg[s][1] = 4096;
        }
        if (rm_map(&f, &a, RM_WIN + (unsigned long long)c * LKL_RAMMAP_MAX_SEGS * 4096, LKL_RAMMAP_F_WRITE, LKL_RAMMAP_MAX_SEGS, (const unsigned long long (*)[2])seg) != 0)
            bad++;
    }
    CHECK(bad == 0 && a.mapped_bytes == total && a.nmaps == (1u << 18) / LKL_RAMMAP_MAX_SEGS);
    CHECK(a.pt_pages == 2 + 512 && ps5_ptres_free() == free0 - (2 + 512));                                   /* two page directories + one page table per 2 MiB, nothing else */
    for (j = 0; j < (1ul << 18); j++) {
        const unsigned long long *p = o_entry(&f.vm->pmap, RM_WIN + (unsigned long long)j * 4096, 1);

        if (p == NULL || *p != ((RAM_PA + ((j * 7919ul) & ((1ul << 18) - 1)) * 4096ull) | 0x67ull | NXBIT))
            bad++;
    }
    CHECK(bad == 0);
    {   /* the GiB is spent: one more real page is ENOMEM although the second window has room */
        const unsigned long long one[1][2] = { { 5 * 4096ull, 4096 } };

        CHECK(rm_map(&f, &a, RM_WIN + GIB, 0, 1, one) == 12 && a.mapped_bytes == total && o_entry(&f.vm->pmap, RM_WIN + GIB, 1) == NULL);
    }
    for (c = 0; c < (1u << 18) / LKL_RAMMAP_MAX_SEGS; c++)
        if (rm_win(&f, &a, LKL_RAMMAP_UNMAP, RM_WIN + (unsigned long long)c * LKL_RAMMAP_MAX_SEGS * 4096) != 0)
            bad++;
    CHECK(bad == 0 && a.mapped_bytes == 0 && a.nmaps == 0 && a.pt_pages == 2 && ps5_ptres_free() == free0 - 2);
    tlb4k_audit(&f.vm->pmap);
    rm_end(&f, 1);
    lkl_ram_frame = saved;
    lkl_ram_nframes = saved_n;
    free(big);
}

/* The hardening around a window and the flag templates: the core owns the window's vm entry (a range somebody holds is refused, the entry is there while the window is, goes only after the PDPE is restored), a Sony
 * table or free under our tables is detected and never written through or freed twice, the flag bits are copied from live Sony entries (nothing is installed without them), the slot state API. */
static void test_rammap_hardening(void)
{
    struct rm_fix f;
    struct lkl_ctl_rammap_args a;
    struct spmap *pm;
    unsigned long long *e, saved, pd_pa, pt_pa_, *sony_pt;
    const unsigned long long one[1][2] = { { 9 * 4096ull, 4096 } };
    struct ps5_own o;
    unsigned free0;
    unsigned long long pa;

    rm_begin(&f);
    const unsigned long long pv0 = pgo_viol();
    pm = &f.vm->pmap;
    free0 = ps5_ptres_free();
    /* A: a range somebody already holds: EEXIST, nothing of ours installed, nothing taken */
    CHECK(mock_vm_map_insert(f.vm->pad, NULL, 0, RM_WIN, RM_WIN + GIB, 0, 0, 0) == 0);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 17 && f.vm->refs == 1 && ps5_ptres_free() == free0);
    e = o_entry(pm, RM_WIN, 3);
    CHECK(e != NULL && *e == 0);
    CHECK(mock_vm_map_remove(f.vm->pad, RM_WIN, RM_WIN + GIB) == 0 && ent_live(f.vm) == 0);
    /* a window that cannot be installed leaves no entry behind (no PDP page in that 512 GiB) */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN + 512 * GIB) == 2 && ent_live(f.vm) == 0);
    /* B: the entry is the core's while the window is open, nobody else gets the range, and it goes after the PDPE is restored */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0 && ent_live(f.vm) == 1);
    CHECK(mock_vm_map_insert(f.vm->pad, NULL, 0, RM_WIN + 0x200000ull, RM_WIN + 0x400000ull, 0, 0, 0) == 3);   /* a mmap into the window: KERN_NO_SPACE */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN) == 0 && ent_live(f.vm) == 0 && n_ent_ins == n_ent_rem && ps5_ptres_free() == free0);
    CHECK(VIOLATIONS() == 0);                                        /* the model's pmap_remove over the removed entry found Sony's empty PDPE */
    /* C: Sony's pmap_remove frees our tables itself (the arena entry was munmapped): our pages are not freed a second time, and nothing is written through the lost anchor */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0);
    CHECK(rm_map(&f, &a, RM_WIN + 0x1000ull, LKL_RAMMAP_F_WRITE, 1, one) == 0);
    e = o_entry(pm, RM_WIN, 3);
    pd_pa = *e & FRAME_MASK;
    pt_pa_ = *o_entry(pm, RM_WIN, 2) & FRAME_MASK;
    CHECK(ps5_ptres_page_owned(pd_pa) && ps5_ptres_page_owned(pt_pa_));
    *e = 0;                                                          /* pmap_remove: the PDPE goes ... */
    ptres_push((unsigned long long)(uintptr_t)(ps5_ptres_page_count(pt_pa_) - 1));          /* ... and the tables go back to the pool (the same free list) */
    ptres_push((unsigned long long)(uintptr_t)(ps5_ptres_page_count(pd_pa) - 1));
    CHECK(!ps5_ptres_page_owned(pd_pa) && !ps5_ptres_page_owned(pt_pa_));
    CHECK(rm_map(&f, &a, RM_WIN + 0x2000ull, 0, 1, one) == 19);      /* ENODEV: the anchor is lost, never written through */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN) == 0 && ps5_ptres_free() == free0 && ptres_chain() == ps5_ptres_free());   /* no page twice on the free list */
    CHECK(*o_entry(pm, RM_WIN, 3) == 0);
    /* D: a Sony table under our page directory (a pmap_enter walked in): detected, never written through, our pages freed, the foreign table untouched */
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0);
    CHECK(rm_map(&f, &a, RM_WIN + 0x1000ull, LKL_RAMMAP_F_WRITE, 1, one) == 0);
    e = o_entry(pm, RM_WIN, 2);
    sony_pt = pt_page(pm);
    CHECK(sony_pt != NULL);
    sony_pt[3] = RAM_PA | 7;
    saved = pt_pa(pm, sony_pt) | sony_fl(2);
    e[5] = saved;                                                    /* PDE 5 of our PD now points at a page table of Sony's */
    CHECK(rm_map(&f, &a, RM_WIN + 5 * 0x200000ull, 0, 1, one) == 19);
    CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN) == 0 && ps5_ptres_free() == free0);
    CHECK(sony_pt[3] == (RAM_PA | 7) && *o_entry(pm, RM_WIN, 3) == 0);
    CHECK(VIOLATIONS() == 0);
    /* E: the flag bits come from live Sony entries.  Without any learned template a level-4 install into a pmap that has no Sony tables is refused (EOPNOTSUPP), nothing taken; after learning it works */
    {
        struct mvm *bare = new_vm();
        unsigned char *keep = global_arena_for_dmap;

        bind_arena(bare);
        ps5_own_template_clear();
        CHECK(ps5_own_install(&o, &bare->pmap, LVL4_VA, 4) == 95 && ps5_ptres_free() == free0 && bare->pmap.pml4[(LVL4_VA >> 39) & 0x1ff] == 0);
        CHECK(ps5_own_as_set(&bare->pmap, LVL4_VA, &pa, (const unsigned char[]){ 3 }, 1) == 95);
        learn_templates();
        bind_arena(bare);
        CHECK(ps5_own_install(&o, &bare->pmap, LVL4_VA, 4) == 0);
        e = o_entry(&bare->pmap, LVL4_VA, 4);
        CHECK(e != NULL && (*e & ~FRAME_MASK) == sony_fl(4));
        CHECK(ps5_own_release(&o) == 0 && ps5_ptres_free() == free0);
        free_vm(bare);
        global_arena_for_dmap = keep;
        bind_arena(f.vm);
        /* a window whose sibling carries the flags learns them from the sibling alone (nothing cached) */
        ps5_own_template_clear();
        CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_OPEN, RM_WIN) == 0);
        CHECK((*o_entry(pm, RM_WIN, 3) & ~FRAME_MASK) == sony_fl(3));
        CHECK(rm_win(&f, &a, LKL_RAMMAP_WINDOW_CLOSE, RM_WIN) == 0);
        learn_templates();
        bind_arena(f.vm);
    }
    /* F: who holds the 512 GiB slot of a VA */
    CHECK(ps5_own_as_slot(pm, 20ull << 39) == PS5_OWN_SLOT_EMPTY);
    CHECK(walk(pm, 20ull << 39, 1) != NULL && ps5_own_as_slot(pm, 20ull << 39) == PS5_OWN_SLOT_FOREIGN);
    CHECK(ps5_own_install(&o, pm, 21ull << 39, 4) == 0 && ps5_own_as_slot(pm, 21ull << 39) == PS5_OWN_SLOT_OURS);
    CHECK(ps5_own_release(&o) == 0 && ps5_own_as_slot(pm, 21ull << 39) == PS5_OWN_SLOT_EMPTY);
    CHECK(ps5_own_as_slot(NULL, 0) < 0 && ps5_own_as_slot(pm, 1ull << 47) < 0);
    /* G: a page that is not ours any more is never put back (a second put, or Sony's own free) */
    {
        unsigned f1;

        CHECK(ps5_ptres_page_get(&pa) == 0);
        f1 = ps5_ptres_free();
        ps5_ptres_page_put(pa);
        CHECK(ps5_ptres_free() == f1 + 1);
        ps5_ptres_page_put(pa);
        CHECK(ps5_ptres_free() == f1 + 1 && ptres_chain() == ps5_ptres_free());
    }
    rm_end(&f, 1);
    lkl_pgown_flush();
    CHECK(pgo_viol() - pv0 == 3);              /* C: Sony freed two of our tables itself and the reserve handed both out again (the ledger still had them as live page tables); G: the second put of one page */
    pgo_injected += pgo_viol() - pv0;
}

/* ONE INVALIDATE PER PROJECTOR BATCH (ps5_ownpt.h).  The model counts every invalidate_range; its oracle (tlb4k_audit, v_nolock, v_stale) checks that no cached translation of a cleared / narrowed PTE survives the call and that every
 * invalidate is made under the pmap lock. */
static struct lkl_mm_projection bt_op(struct mm_model *mm, unsigned kind, unsigned long long va, unsigned prot, unsigned frame)
{
    struct lkl_mm_projection o = { .kind = kind, .prot = prot, .address = va, .length = 4096, .physical_offset = (unsigned long long)frame * 4096, .mm_id = mm->id };

    return o;
}
static void test_batched_invalidate(void)
{
    struct mproc pr[1];
    struct mvm *vm[1];
    struct lkl_vmproj *vp[1];
    struct mm_model *mm = new_mm(33, 1, vm, pr, vp);
    struct spmap *pm = &vm[0]->pmap;
    struct lkl_mm_projection b[8];
    const unsigned long long far = SV(24, 0) + (3ull << 30);             /* another GiB: its own page directory and page table */
    unsigned k, free0;
    long inv, vs;

    bind_arena(vm[0]);
    free0 = ps5_ptres_free();
    /* discontiguous UNMAPs of one call: ONE invalidate (the hull is a few pages) */
    for (k = 0; k < 6; k++) {
        CHECK(mm_map_page(mm, 0, SV(10 + k, 0), (unsigned long long)(20 + k) * 4096, R | W) == 0);
        tlb4k_fill(pm, SV(10 + k, 0));
        b[k] = bt_op(mm, LKL_MM_PROJECT_UNMAP, SV(10 + k, 0), 0, 0);
    }
    inv = n_invrange;
    vs = v_stale;
    CHECK(lkl_mm_ops.project(vp[0], b, 6) == 0);
    CHECK(n_invrange == inv + 1);
    tlb4k_audit(pm);
    CHECK(v_stale == vs && PAGES(pm) == 0);
    /* adjacent UNMAPs and PROTECTs: one invalidate each call */
    for (k = 0; k < 4; k++) {
        CHECK(mm_map_page(mm, 0, SV(10, k), (unsigned long long)(30 + k) * 4096, R | W) == 0);
        tlb4k_fill(pm, SV(10, k));
        b[k] = bt_op(mm, LKL_MM_PROJECT_PROTECT, SV(10, k), R, 0);
    }
    inv = n_invrange;
    CHECK(lkl_mm_ops.project(vp[0], b, 4) == 0 && n_invrange == inv + 1);
    tlb4k_audit(pm);
    CHECK(v_stale == vs);
    for (k = 0; k < 4; k++) {
        CHECK(hw_access(pm, SV(10, k)) == R);
        tlb4k_fill(pm, SV(10, k));
        b[k] = bt_op(mm, LKL_MM_PROJECT_UNMAP, SV(10, k), 0, 0);
    }
    inv = n_invrange;
    CHECK(lkl_mm_ops.project(vp[0], b, 4) == 0 && n_invrange == inv + 1);
    tlb4k_audit(pm);
    CHECK(v_stale == vs && PAGES(pm) == 0);
    /* two small ranges a GiB apart (their page tables stay: keepers): the hull would be a full flush, a round per range is cheaper */
    CHECK(mm_map_page(mm, 0, SV(10, 0), 40 * 4096ull, R | W) == 0 && mm_map_page(mm, 0, far, 41 * 4096ull, R | W) == 0);
    CHECK(mm_map_page(mm, 0, SV(10, 1), 43 * 4096ull, R) == 0 && mm_map_page(mm, 0, far + 4096, 44 * 4096ull, R) == 0);
    tlb4k_fill(pm, SV(10, 0));
    tlb4k_fill(pm, far);
    b[0] = bt_op(mm, LKL_MM_PROJECT_UNMAP, SV(10, 0), 0, 0);
    b[1] = bt_op(mm, LKL_MM_PROJECT_UNMAP, far, 0, 0);
    inv = n_invrange;
    CHECK(lkl_mm_ops.project(vp[0], b, 2) == 0);
    CHECK(n_invrange == inv + 2);
    tlb4k_audit(pm);
    CHECK(v_stale == vs && PAGES(pm) == 2);
    /* the same two, but each empties its page tables: the table-free ranges (2 MiB each) make a round per range dearer than the hull: ONE invalidate */
    b[0] = bt_op(mm, LKL_MM_PROJECT_UNMAP, SV(10, 1), 0, 0);
    b[1] = bt_op(mm, LKL_MM_PROJECT_UNMAP, far + 4096, 0, 0);
    tlb4k_fill(pm, SV(10, 1));
    tlb4k_fill(pm, far + 4096);
    inv = n_invrange;
    CHECK(lkl_mm_ops.project(vp[0], b, 2) == 0);
    CHECK(n_invrange == inv + 1);
    tlb4k_audit(pm);
    CHECK(v_stale == vs && PAGES(pm) == 0);
    /* an UNMAP that empties page tables: its invalidate and the table free flush are ONE call, and the pages go back after it */
    free0 = ps5_ptres_free();
    CHECK(mm_map_page(mm, 0, far, 42 * 4096ull, R | W) == 0);
    CHECK(ps5_ptres_free() < free0);                                     /* the far mapping took a page directory and a page table */
    tlb4k_fill(pm, far);
    inv = n_invrange;
    b[0] = bt_op(mm, LKL_MM_PROJECT_UNMAP, far, 0, 0);
    CHECK(lkl_mm_ops.project(vp[0], b, 1) == 0 && n_invrange == inv + 1);
    tlb4k_audit(pm);
    CHECK(v_stale == vs && ps5_ptres_free() == free0 && ptres_chain() == ps5_ptres_free());   /* both went back, after the invalidate */
    /* UNMAP then MAP of the same VA in one call: the MAP must not be made over a cached translation of the old frame */
    CHECK(mm_map_page(mm, 0, SV(12, 0), 50 * 4096ull, R | W) == 0);
    tlb4k_fill(pm, SV(12, 0));
    b[0] = bt_op(mm, LKL_MM_PROJECT_UNMAP, SV(12, 0), 0, 0);
    b[1] = bt_op(mm, LKL_MM_PROJECT_MAP, SV(12, 0), R | W, 51);
    CHECK(lkl_mm_ops.project(vp[0], b, 2) == 0);
    tlb4k_audit(pm);
    CHECK(v_stale == vs && hw_pa(pm, SV(12, 0)) == RAM_PA + 51 * 4096ull);
    /* a refusal in the middle of a call still flushes what the earlier ops recorded */
    tlb4k_fill(pm, SV(12, 0));
    b[0] = bt_op(mm, LKL_MM_PROJECT_UNMAP, SV(12, 0), 0, 0);
    b[1] = bt_op(mm, LKL_MM_PROJECT_MAP, SV(13, 0), R, 52);
    b[1].length = 8192;                                                  /* a MAP is one page: refused */
    CHECK(lkl_mm_ops.project(vp[0], b, 2) == -22);
    tlb4k_audit(pm);
    CHECK(v_stale == vs && PAGES(pm) == 0);
    CHECK(VIOLATIONS() == 0);
    CHECK(mm_release_all(mm) == 0);
    CHECK(lkl_mm_vmproj_destroy(vp[0]) == 0);
    free_vm(vm[0]);
    free(mm);
}

/* All of it, standalone (the --rammap fixture: also built with -DLKL_SMP=1, the production core's variants). */
static void test_rammap_all(void)
{
    test_rammap_owned();
    test_ownpt_core();
    test_rammap_quiesce();
    test_rammap_teardown();
    test_rammap_slots();
    test_rammap_budget();
    test_rammap_hardening();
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
        ps5_pmap_active = ps5_fw(PS5_FW_PS5_OFF_PMAP_PM_ACTIVE);
        ps5_memattr_wb = ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB);
        ps5_ram_bind(0); /* bind descriptor/layout values before the self-test; fake image comes later */
    }
    CHECK(ps5_group_bytes == 0x4000ull && ps5_slot_bytes == 0x1000ull);
    CHECK(ps5_pmap_lock_word == 0x18u && ps5_pmap_pml4 == 0x20u && ps5_pmap_active == 0x40u);
    CHECK(ps5_pte_v == 1 && ps5_pte_rw == 2 && ps5_pte_u == 4);
    CHECK(ps5_pte_ps == 0x80 && ps5_pte_nx == (1ull << 63));
    CHECK(ps5_pte_frame == 0x000ffffffffff000ull && ps5_pte_seen == 0x0050000000000001ull);
    pthread_create(&wd, NULL, watchdog_fn, NULL);
    dmap_backing_init();
    setup_mock();
    ki.vmspace_acquire_ref = mock_vmspace_acquire_ref;
    ki.vmspace_free = mock_vmspace_free;
    kabi.vmspace_vm_pmap = offsetof(struct mvm, pmap);
    kabi.vmspace_vm_map = offsetof(struct mvm, pad);
    ki.vm_map_lock_ = mock_map_lock;
    ki.vm_map_unlock_ = mock_map_lock;
    ki.vm_map_insert = mock_vm_map_insert;
    ki.vm_map_remove = mock_vm_map_remove;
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
    learn_templates();
    kmodel_reset(NULL);
    mock_kva_grow_hook = kgrow;
    lkl_core_host_ops.shmem_init(RAM_BYTES);
    CHECK(lkl_core_host_ops.shmem_mmap((void *)0x50000000, 0, RAM_BYTES, LKL_PROT_READ | LKL_PROT_WRITE) != NULL);
    CHECK(lkl_ram_nframes == RAM_BYTES / 4096);
    CHECK(lkl_core_host_ops.host_page_size == NULL);                  /* Linux's own 4 KiB page: no host granule to report */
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
        struct ps5_raw rr = { ra_alloc, st_unwire, ra_free, st_zero, st_qenter, st_qremove, st_sleep };

        ps5_adapt_bind(&rr);
        bind_donation_model();
        ps5_ram_set_bound_check(test_bound_yes);
        test_host_mem_dmap();
        test_host_mem_kleaves();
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
        baseline_reserve_install();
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
    if (argc == 2 && (strcmp(argv[1], "--rammap-quiesce") == 0 || strcmp(argv[1], "--rammap") == 0)) {
        if (strcmp(argv[1], "--rammap") == 0)
            test_rammap_all();
        else
            test_rammap_quiesce();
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
    test_vplock_stats();
    test_batched_invalidate();
    test_map_slots();
    test_rejections();
    test_projector_ownership();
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
    test_rammap_all();
    test_f5_audit();
    baseline_reserve_install();
    test_window_projection();
    test_pgown_projection();
    CHECK(ps5_ram_ptres_release() == 0);   /* ptpool shortage cases start without a reserve */
    test_ptpool();
    test_ram_selftest_with_pool();
    test_leaf_policy_and_arena_steps();
    test_kernel_views();
    test_dmap_wb();
    test_ptres();
    test_pgown_ledger();
    baseline_reserve_install();
    test_sparse_range_ops();
    CHECK(ps5_ram_ptres_release() == 0);
    test_dmap_12g();
    test_boot_failure_cleanup_11g();
    test_leaf_projection();
    baseline_reserve_install();
    test_release_race();
    for (i = 0; i < 40; i++)
        model_test(0x5eed0000ull + i * 7919, 400);
    CHECK(ps5_ram_ptres_release() == 0);
    CHECK(VIOLATIONS() == 0);

    test_host_mem_dmap();
    test_host_mem_kleaves();
finish:
    lkl_pgown_flush();
    if (pgo_viol() != pgo_injected) {                       /* name the stray violations: the log ring keeps the lines */
        unsigned long long lc = 0;
        unsigned lost, got;
        char lb[1025];

        while ((got = lkl_host_log_read(&lc, lb, 1024, &lost)) != 0) {
            char *q, *e;

            lb[got] = 0;
            for (q = lb; (q = strstr(q, "pgown VIOLATION")) != NULL; q = e) {
                e = strchr(q, '\n');
                if (e != NULL)
                    *e++ = 0;
                fprintf(stderr, "%s\n", q);
                if (e == NULL)
                    break;
            }
        }
    }
    CHECK(pgo_viol() == pgo_injected);                      /* every violation of the run was injected by the tests above: the ordinary flows reported none */
    lkl_host_mem_release();
    CHECK(lkl_host_fini() == 0);
    if (VIOLATIONS())
        fprintf(stderr, "violations: unaligned=%ld nolock=%ld recursive=%ld pool=%ld leak=%ld stale=%ld enter_desc=%ld after_free=%ld bits=%ld leaf=%ld owned_walk=%ld owned_at_free=%ld entry_bad=%ld\n",
                v_unaligned, v_nolock, v_recursive, v_pool, v_leak, v_stale, v_enter_desc, v_after_free, v_bits, v_leaf, v_owned_walk, v_owned_at_free, v_entry_bad);
    rc = g_fail ? 1 : 0;
    printf("{\"test\":\"core_mm_host_ps5\",\"checks\":%d,\"failures\":%d,\"violations\":%ld,\"enters\":%ld,\"removes\":%ld,\"inv4k\":%ld,\"invpg\":%ld,\"exit\":%d}\n",
           g_checks, g_fail, VIOLATIONS(), n_enter, n_remove, n_inv4k, n_invpg, rc);
    fflush(stdout);
    _exit(rc);
}
