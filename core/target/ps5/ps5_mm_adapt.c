/*
 * ps5_mm_adapt.c - see ps5_mm_adapt.h.  Position independent, no libc.
 */
#include "ps5_mm_adapt.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

static struct ps5_mm_raw raw;
static struct ps5_mm_stats stats;
static const volatile ps5_u32 *dmap_pml4_idx;
static const volatile int *dmap_pdp_idx;

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;

static void *dmap_live(ps5_u64 pa)
{
    ps5_u64 base = 0xffff800000000000ull | ((ps5_u64)*dmap_pml4_idx << 39) | ((ps5_u64)(long long)*dmap_pdp_idx << 30);

    return (void *)(base + pa);
}

void ps5_mm_bind(const struct ps5_bases *b, const struct lkl_kimports *imp)
{
    raw.pmap_enter = (int (*)(void *, ps5_u64, void *, ps5_u32, ps5_u32, ps5_u32))(b->text + PS5_RAW_PMAP_ENTER);
    raw.pmap_remove = (void (*)(void *, ps5_u64, ps5_u64))(b->text + PS5_RAW_PMAP_REMOVE);
    raw.invalidate_4k = (void (*)(void *, ps5_u64))(b->text + PS5_RAW_PMAP_INVALIDATE_4K);
    raw.invalidate_page = (void (*)(void *, ps5_u64))(b->text + PS5_RAW_PMAP_INVALIDATE_PG);
    raw.pmap_map_pa = (void (*)(void *, ps5_u64, ps5_u64, ps5_u64, ps5_u32, ps5_u32))(b->text + PS5_RAW_PMAP_MAP_PA);
    raw.kernel_pmap = (void *)(b->data + PS5_RAW_KERNEL_PMAP);
    raw.invalidate_cache = (void (*)(void))(b->text + PS5_RAW_PMAP_INVALIDATE_CACHE);
    raw.mtx_lock = (void (*)(void *, int, const char *, int))(*(const ps5_u64a *)&imp->mtx_lock_flags_);
    raw.mtx_unlock = (void (*)(void *, int, const char *, int))(*(const ps5_u64a *)&imp->mtx_unlock_flags_);
    dmap_pml4_idx = (const volatile ps5_u32 *)(b->data + PS5_RAW_DMAP_IDX_PML4);
    dmap_pdp_idx = (const volatile int *)(b->data + PS5_RAW_DMAP_IDX_PDP);
    raw.dmap = dmap_live;
}

void ps5_mm_bind_raw(const struct ps5_mm_raw *r)
{
    raw = *r;
}

const struct ps5_mm_raw *ps5_mm_raw_get(void)
{
    return &raw;
}

void ps5_mm_stats(struct ps5_mm_stats *out)
{
    PS5_STATS_READ(out, stats);
}

void ps5_mm_stat_edit(unsigned pte_edits, unsigned invalidates)
{
    __atomic_add_fetch(&stats.pte_edits, pte_edits, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stats.invalidates, invalidates, __ATOMIC_RELAXED);
}

int ps5_mm_enter(void *pmap, ps5_u64 va, void *descriptor, ps5_u32 prot, ps5_u32 flags)
{
    if (pmap == 0 || descriptor == 0 || (va & (PS5_GROUP_BYTES - 1)) != 0 || (prot & ~7u) != 0 || (prot & 1u) == 0) {
        __atomic_add_fetch(&stats.refused, 1, __ATOMIC_RELAXED);
        lkl_printf("ps5: pmap_enter refused va=%llx prot=%x\n", va, prot);
        return 22;
    }
    __atomic_add_fetch(&stats.enters, 1, __ATOMIC_RELAXED);
    return raw.pmap_enter(pmap, va, descriptor, prot, flags, 0) == 0 ? 0 : 12;
}

int ps5_mm_remove(void *pmap, ps5_u64 sva, ps5_u64 eva)
{
    if (pmap == 0 || (sva & (PS5_GROUP_BYTES - 1)) != 0 || (eva & (PS5_GROUP_BYTES - 1)) != 0 || eva <= sva) {
        __atomic_add_fetch(&stats.refused, 1, __ATOMIC_RELAXED);
        lkl_printf("ps5: pmap_remove refused %llx..%llx\n", sva, eva);
        return 22;
    }
    __atomic_add_fetch(&stats.removes, 1, __ATOMIC_RELAXED);
    raw.pmap_remove(pmap, sva, eva);
    return 0;
}

int ps5_mm_map_pa(void *pmap, ps5_u64 sva, ps5_u64 bytes, ps5_u64 pa, ps5_u32 prot, ps5_u32 memattr)
{
    if (pmap == 0 || bytes == 0 || (sva & (PS5_GROUP_BYTES - 1)) != 0 || (pa & (PS5_GROUP_BYTES - 1)) != 0 || (bytes & (PS5_GROUP_BYTES - 1)) != 0 || sva + bytes < sva ||
        (prot & ~7u) != 0 || (prot & 1u) == 0 || memattr >= 8) {
        __atomic_add_fetch(&stats.refused, 1, __ATOMIC_RELAXED);
        lkl_printf("ps5: map_pa refused va=%llx bytes=%llx pa=%llx prot=%x attr=%x\n", sva, bytes, pa, prot, memattr);
        return 22;
    }
    __atomic_add_fetch(&stats.enters, 1, __ATOMIC_RELAXED);
    raw.pmap_map_pa(pmap, sva, sva + bytes, pa, prot, memattr);
    return 0;
}
