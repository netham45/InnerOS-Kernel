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
 * Donated-RAM arena (LKL_TARGET_RAM_DONATION): when the target has donated, write-back memory to spare beside the guest's RAM, stacks come from it instead of from the page allocator, which on the PS5
 * draws on VM domain 0, the OS's small pool whose exhaustion stops every host disk read.  One KVA window of fixed slots [guard | stack], mapped once when the guest's RAM is taken and unmapped before the
 * donation goes back; a full arena falls back to the page allocator path below.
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

/* int lkl_call_on_stack(void *top, int (*fn)(void *), void *arg): run fn(arg) with rsp at top (16-byte aligned down) and return its result on the caller's stack. */
__asm__(
    "	.pushsection .text\n"
    "	.globl	lkl_call_on_stack\n"
    "	.hidden	lkl_call_on_stack\n"
    "	.type	lkl_call_on_stack, @function\n"
    "lkl_call_on_stack:\n"
    "	pushq	%rbp\n"
    "	movq	%rsp, %rbp\n"
    "	andq	$-16, %rdi\n"
    "	movq	%rdi, %rsp\n"
    "	movq	%rdx, %rdi\n"
    "	call	*%rsi\n"
    "	movq	%rbp, %rsp\n"
    "	popq	%rbp\n"
    "	ret\n"
    "	.size	lkl_call_on_stack, .-lkl_call_on_stack\n"
    "	.popsection\n");

#define PAGE_SZ   4096ul
#define GUARD_SZ  ((u64)LKL_TARGET_STACK_GUARD)   /* unmapped bytes in front of the stack pages; keeps every group granule-aligned */
#define BLOCK_PG  4u                    /* 4 KiB pages per 16 KiB block */
#define POOL_MAX  32u
#define ARENA_SLOTS_MAX 4096u           /* 512 MiB of 128 KiB stacks: more than the guest has threads */

struct host_stack_priv {
    u64 kva;                            /* start of the window (the guard page) */
    u64 npages;                         /* stack pages (guard excluded) */
    u32 nblocks;                        /* 0: a slot of the donated-RAM arena, which owns no page of its own */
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

#if LKL_TARGET_RAM_DONATION
static struct {
    struct host_stack_priv *slot;       /* n records without page arrays */
    struct host_stack_priv **free;      /* stack of free slots, under pool_mtx */
    u32 n, nfree;
    u32 kthreads;                       /* slots that are the stacks of live kernel threads (not task stacks: never abandoned) */
    u64 kva, bytes;                     /* the window */
} arena;
#endif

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

#if LKL_TARGET_RAM_DONATION
/* BOOT, once the guest's RAM is taken (host_mem.c): map as many slots as the donated spare holds.  Any failure leaves fewer slots (or none): stacks then come from the page allocator as before. */
void
host_stack_arena_init(unsigned long long keep)
{
    const u64 size = task_pages() * PAGE_SZ, stride = size + GUARD_SZ;
    unsigned long long pa = 0, bytes = 0;
    u32 n, i;

    if (pool_mtx == NULL || arena.slot != NULL || !lkl_target_stack_region(&pa, &bytes) || bytes < keep)
        return;
    bytes -= keep;
    n = bytes / size > ARENA_SLOTS_MAX ? ARENA_SLOTS_MAX : (u32)(bytes / size);
    if (n == 0)
        return;
    arena.slot = host_kmalloc(n * sizeof(*arena.slot), 1);
    arena.free = host_kmalloc(n * sizeof(*arena.free), 1);
    arena.kva = arena.slot != NULL && arena.free != NULL ? HK(kva_alloc)(n * stride) : 0;
    if (arena.kva == 0)
        n = 0;
    for (i = 0; i < n; i++) {
        if (lkl_target_stack_map(arena.kva + i * stride + GUARD_SZ, pa + i * size, size) != 0)
            break;
        arena.slot[i].kva = arena.kva + i * stride;
        arena.slot[i].npages = size / PAGE_SZ;
    }
    arena.bytes = n * stride;
    arena.n = arena.nfree = i;
    while (i != 0) {
        i--;
        arena.free[i] = &arena.slot[arena.n - 1u - i];    /* slot 0 is handed out first */
    }
    host_log_printf("lkl-host: task stacks: %u of %llu KiB in donated RAM\n", arena.n, (unsigned long long)(size >> 10));
}

/* Before the donation goes back (host_mem.c) and at host_fini.  LKL_EBUSY: a slot is still handed out and nobody proved it unused. */
int
host_stack_arena_release(void)
{
    if (arena.slot == NULL && arena.free == NULL)
        return 0;
    if (arena.kthreads != 0 || (arena.nfree != arena.n && !H_LOAD(&abandoned)))
        return LKL_EBUSY;
    if (arena.kva != 0) {
        lkl_target_stack_unmap(arena.kva, arena.bytes);
        HK(kva_free)(arena.kva, arena.bytes);
    }
    if (arena.slot != NULL)
        host_kfree(arena.slot);
    if (arena.free != NULL)
        host_kfree(arena.free);
    arena.slot = NULL;
    arena.free = NULL;
    arena.n = arena.nfree = 0;
    arena.kva = arena.bytes = 0;
    return 0;
}
#endif

/* A kernel thread's stack from the window (host_thread.c): 1 and *s filled, or 0 (no donated window, or it is full: the thread runs on its native stack).  Nothing but the window: a heap or
 * page-allocator stack would save nothing. */
int
host_stack_window_take(struct lkl_host_stack *s)
{
    struct host_stack_priv *p = NULL;

    s->priv = NULL;
    s->base = s->size = 0;
#if LKL_TARGET_RAM_DONATION
    if (pool_mtx == NULL)
        return 0;
    lkl_host_hlock_lock(pool_mtx);
    if (arena.nfree != 0) {
        p = arena.free[--arena.nfree];
        arena.kthreads++;
    }
    lkl_host_hlock_unlock(pool_mtx);
    if (p == NULL)
        return 0;
    s->base = p->kva + GUARD_SZ;
    s->size = p->npages * PAGE_SZ;
    s->priv = p;
    return 1;
#else
    (void)p;
    return 0;
#endif
}

/* From a thread that no longer runs on it. */
void
host_stack_window_give(struct lkl_host_stack *s)
{
#if LKL_TARGET_RAM_DONATION
    if (s->priv == NULL)
        return;
    lkl_host_hlock_lock(pool_mtx);
    arena.free[arena.nfree++] = s->priv;
    arena.kthreads--;
    lkl_host_hlock_unlock(pool_mtx);
#endif
    s->priv = NULL;
    s->base = s->size = 0;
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
#if LKL_TARGET_RAM_DONATION
    (void)host_stack_arena_release();
#endif
    lkl_host_hlock_free(pool_mtx);
    pool_mtx = NULL;
}

static struct host_stack_priv *
stack_create(void)
{
    u64 npages = task_pages();
    u32 nblocks = (u32)(npages / BLOCK_PG), i, j;
    struct host_stack_priv *p;

    p = host_kmalloc(STACK_PRIV_SIZE(npages, nblocks), 1);
    if (p == NULL)
        return NULL;
    p->npages = npages;
    p->nblocks = nblocks;
    p->kva = HK(kva_alloc)(npages * PAGE_SZ + GUARD_SZ);
    if (p->kva == 0) {
        host_kfree(p);
        return NULL;
    }
    for (i = 0; i < nblocks; i++) {
        int single = 0;

        if (host_group_alloc(&p->page[i * BLOCK_PG], &single) != 0) {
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
    return p;
}

int
lkl_host_stack_alloc(struct lkl_host_stack *s)
{
    struct host_stack_priv *p = NULL;

    if (pool_mtx == NULL)
        return LKL_EINVAL;
    lkl_host_hlock_lock(pool_mtx);
#if LKL_TARGET_RAM_DONATION
    if (arena.nfree != 0)
        p = arena.free[--arena.nfree];
    else
#endif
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
#if LKL_TARGET_RAM_DONATION
    if (p->nblocks == 0) {
        arena.free[arena.nfree++] = p;
        pooled = 1;
    } else
#endif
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
