/*
 * host_stack.c - per-external-task LKL stacks with a guard region (plan 4.4; LKL_TARGET_STACK_GUARD bytes: one page on FreeBSD, one
 * 16 KiB pmap group on the PS5 so that every mapped group starts on a granule boundary).
 *
 * Allocation goes only through imports:
 *   kva_alloc    one KVA window [guard page | stack pages]
 *   page_block_alloc/free   wired, zeroed pages via host_group_alloc: an aligned 16 KiB block (the unit LKL
 *                           RAM uses; PS5: the memory manager's BSD path), or four single 4 KiB pages
 *                           when the host has no contiguous block (fragmented memory)
 *   pmap_qenter/qremove     map the 4 KiB pages of each group into the window
 * The guard page is never entered, so it faults.
 *
 * lkl_call_on_stack() (core/entry/fault.c) switches onto [base, base+size) and
 * the vector dispatcher reports it to thread_stack() via lkl_host_stack_set().
 *
 * Watermark (K1 measurement): with LKL_HOST_CFG_STACK_PAINT every stack is
 * painted when handed out; lkl_host_stack_free() folds the deepest use into the
 * task-stack high water before the stack is pooled or released.
 */
#include "host_internal.h"
#include "host_ops_decl.h"
#include "host_life.h"
#include "lkl_target.h"

#define PAGE_SZ   4096ul
#define GUARD_SZ  ((u64)LKL_TARGET_STACK_GUARD)   /* unmapped bytes in front of the stack pages; keeps every group granule-aligned */
#define BLOCK_PG  4u                    /* 4 KiB pages per 16 KiB block */
#define POOL_MAX  32u

struct host_stack_priv {
    u64 kva;                            /* start of the window (the guard page) */
    u64 npages;                         /* stack pages (guard excluded) */
    u32 nblocks;
    u32 pad;
    void *page[];                       /* vm_page of every stack page (nblocks * 4), then nblocks bytes: 1 = that 16 KiB group is four single pages */
};

#define STACK_SINGLE(p) ((unsigned char *)&(p)->page[(p)->npages])
#define STACK_PRIV_SIZE(npages, nblocks) (sizeof(struct host_stack_priv) + (npages) * sizeof(void *) + (nblocks))

static void *pool_mtx;                  /* non-unwinding: three-instruction sections (see lkl_host_hlock_alloc) */
static struct host_stack_priv *pool[POOL_MAX];
static u32 pool_n;
static unsigned long hw_task_max;
static unsigned long hw_task_size;
static u32 nlive;                       /* stacks handed out and not yet freed */
static u64 nstk_created, nstk_destroyed;    /* HL1 (host_life.h): cumulative handouts / returns, never reset */
static u32 abandoned;                  /* lkl_host_stack_abandon(): the proc layer proved no endpoint can use a handed-out stack, so the count is leaked accounting and no longer blocks host_fini */

#ifdef LKL_HOST_TEST
/* tests/core_host_ops_host.c: hold the pool lock from outside to make the next stack free contended, deterministically. */
void host_test_pool_lock(void);
void host_test_pool_unlock(void);
void host_test_pool_lock(void) { lkl_host_hlock_lock(pool_mtx); }
void host_test_pool_unlock(void) { lkl_host_hlock_unlock(pool_mtx); }
#endif

u32
host_stack_live(void)
{
    return H_LOAD(&abandoned) ? 0 : H_LOAD(&nlive);
}

void
host_stack_life(lkl_u64 *created, lkl_u64 *destroyed)
{
    *destroyed = H_LOAD(&nstk_destroyed);
    *created = H_LOAD(&nstk_created);
}

/* HALT/teardown only (core/entry/boot.c, after lkl_proc_fini returned 0 and before the host layer is released): forget the stacks still counted as handed out.  Their pages and KVA stay
 * allocated (nothing frees a stack that is not in the pool) until the next host init resets the accounting; nobody can free one later, because lkl_proc_fini proved that no endpoint
 * that could hold it exists.  Returns how many were forgotten. */
u32
lkl_host_stack_abandon(void)
{
    u32 n = H_LOAD(&nlive);

    H_STORE(&abandoned, 1);
    return n;
}

static u64
task_pages(void)
{
    u64 p = host_cfg.task_stack_pages ? host_cfg.task_stack_pages : LKL_HOST_TASK_STACK_PAGES;

    return (p + BLOCK_PG - 1) & ~(u64)(BLOCK_PG - 1);
}

int
host_stack_init(void)
{
    pool_n = 0;
    H_STORE(&nlive, 0);
    H_STORE(&abandoned, 0);
    H_STORE(&hw_task_max, 0);
    hw_task_size = (unsigned long)(task_pages() * PAGE_SZ);
    pool_mtx = lkl_host_hlock_alloc();
    return pool_mtx != NULL ? 0 : LKL_ENOMEM;
}

static void
stack_destroy(struct host_stack_priv *p)
{
    u32 i;

    HK(pmap_qremove)(p->kva + GUARD_SZ, (int)p->npages);
    for (i = 0; i < p->nblocks; i++)
        if (p->page[i * BLOCK_PG] != NULL)
            host_group_free(&p->page[i * BLOCK_PG], STACK_SINGLE(p)[i]);
    HK(kva_free)(p->kva, p->npages * PAGE_SZ + GUARD_SZ);
    host_kfree(p);
}

void
host_stack_fini(void)
{
    u32 i;

    if (pool_mtx == NULL)
        return;
    for (i = 0; i < pool_n; i++)
        stack_destroy(pool[i]);
    pool_n = 0;
    lkl_host_hlock_free(pool_mtx);
    pool_mtx = NULL;
}

static struct host_stack_priv *
stack_create(void)
{
    u64 npages = task_pages();
    u32 nblocks = (u32)(npages / BLOCK_PG), i, j;
    struct host_stack_priv *p;
#if defined(LKL_SMP) && LKL_TARGET_RAM_DONATION
    unsigned pc;
#endif

    p = host_kmalloc(STACK_PRIV_SIZE(npages, nblocks), 1);
    if (p == NULL)
        return NULL;
    p->npages = npages;
    p->nblocks = nblocks;
#if defined(LKL_SMP) && LKL_TARGET_RAM_DONATION
    if (lkl_target_kva_claim(npages * PAGE_SZ + GUARD_SZ, &pc) != 0) {
        host_kfree(p);
        return NULL;
    }
#endif
    p->kva = HK(kva_alloc)(npages * PAGE_SZ + GUARD_SZ);
#if defined(LKL_SMP) && LKL_TARGET_RAM_DONATION
    lkl_target_pt_drop_kva(pc);
#endif
    if (p->kva == 0) {
        host_kfree(p);
        return NULL;
    }
#if defined(LKL_SMP) && LKL_TARGET_RAM_DONATION
    if (lkl_target_pt_claim_kva(p->kva, npages * PAGE_SZ + GUARD_SZ, 0, &pc) != 0) {
#else
    if (LKL_TARGET_RAM_DONATION && lkl_target_pt_check_kva(p->kva, npages * PAGE_SZ + GUARD_SZ, 0) != 0) {
#endif
        HK(kva_free)(p->kva, npages * PAGE_SZ + GUARD_SZ);          /* the page-table pool is near its floor: no new thread stack (ENOMEM), never a panic */
        host_kfree(p);
        return NULL;
    }
    for (i = 0; i < nblocks; i++) {
        int single = 0;

        if (host_group_alloc(&p->page[i * BLOCK_PG], &single) != 0) {
#if defined(LKL_SMP) && LKL_TARGET_RAM_DONATION
            lkl_target_pt_drop_kva(pc);
#endif
            if (i != 0)
                HK(pmap_qremove)(p->kva + GUARD_SZ, (int)(i * BLOCK_PG));
            for (j = 0; j < i; j++)
                host_group_free(&p->page[j * BLOCK_PG], STACK_SINGLE(p)[j]);
            HK(kva_free)(p->kva, npages * PAGE_SZ + GUARD_SZ);
            host_kfree(p);
            return NULL;
        }
        STACK_SINGLE(p)[i] = (unsigned char)single;
        HK(pmap_qenter)(p->kva + GUARD_SZ + (u64)i * BLOCK_PG * PAGE_SZ, &p->page[i * BLOCK_PG], BLOCK_PG);
    }
#if defined(LKL_SMP) && LKL_TARGET_RAM_DONATION
    lkl_target_pt_drop_kva(pc);
#endif
    return p;
}

int
lkl_host_stack_alloc(struct lkl_host_stack *s)
{
    struct host_stack_priv *p = NULL;

    if (pool_mtx == NULL)
        return LKL_EINVAL;
    lkl_host_hlock_lock(pool_mtx);
    if (pool_n != 0)
        p = pool[--pool_n];
    lkl_host_hlock_unlock(pool_mtx);
    if (p == NULL) {
        p = stack_create();
        if (p == NULL)
            return LKL_ENOMEM;
    }
    s->base = p->kva + GUARD_SZ;
    s->size = p->npages * PAGE_SZ;
    s->priv = p;
    H_ADD(&nlive, 1);
    H_ADD(&nstk_created, 1);
    if (host_cfg.flags & LKL_HOST_CFG_STACK_PAINT)
        lkl_host_stack_paint((void *)(unsigned long)s->base, (unsigned long)s->size);
    return 0;
}

static void
hw_note(unsigned long used)
{
    unsigned long cur = H_LOAD(&hw_task_max);

    while (used > cur)
        if (__atomic_compare_exchange_n(&hw_task_max, &cur, used, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST))
            break;
}

void
lkl_host_stack_note(const struct lkl_host_stack *s)
{
    if (!(host_cfg.flags & LKL_HOST_CFG_STACK_PAINT) || s == NULL || s->priv == NULL)
        return;
    hw_note((unsigned long)s->size -
            lkl_host_stack_untouched((const void *)(unsigned long)s->base, (unsigned long)s->size));
}

void
lkl_host_stack_free(struct lkl_host_stack *s)
{
    struct host_stack_priv *p = s->priv;
    int pooled = 0;

    if (p == NULL)
        return;
    lkl_host_stack_note(s);
    s->priv = NULL;
    s->base = s->size = 0;
    H_SUB(&nlive, 1);
    H_ADD(&nstk_destroyed, 1);
    lkl_host_hlock_lock(pool_mtx);
    if (pool_n < POOL_MAX) {
        pool[pool_n++] = p;
        pooled = 1;
    }
    lkl_host_hlock_unlock(pool_mtx);
    if (!pooled)
        stack_destroy(p);
}

unsigned long
lkl_host_task_stack_high_water(unsigned long *stack_bytes)
{
    if (stack_bytes != NULL)
        *stack_bytes = hw_task_size;
    return H_LOAD(&hw_task_max);
}
