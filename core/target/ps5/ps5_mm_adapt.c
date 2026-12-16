/*
 * ps5_mm_adapt.c - see ps5_mm_adapt.h.  Position independent, no libc.
 */
#include "ps5_mm_adapt.h"
#include "ps5_fw.h"
#include "mm_pte.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"
#include "lkl_mm_counter.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

static struct ps5_mm_raw raw;
static struct ps5_mm_counter_slot {
    struct ps5_mm_stats stats;
    char pad[64];
} __attribute__((aligned(64))) mm_counters[LKL_MM_COUNTER_CPUS + 1];
#define MM_ADD(f, n) do { unsigned slot_ = lkl_mm_counter_slot(); \
    lkl_mm_counter_add32(&mm_counters[slot_].stats.f, slot_, (n)); } while (0)
static const volatile ps5_u32 *dmap_pml4_idx;
ps5_u64 ps5_group_bytes, ps5_slot_bytes;
ps5_u32 ps5_memattr_wb;
ps5_u32 ps5_pmap_lock_word, ps5_pmap_pml4;
static const volatile int *dmap_pdp_idx;

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;
static int (*user_copyin)(const void *, void *, unsigned long);

static int ps5_probe_read_user(void *pmap, ps5_u64 va, ps5_u64 *value)
{
    (void)pmap;
    return user_copyin((const void *)(unsigned long)va, value, sizeof(*value));
}

static void *dmap_live(ps5_u64 pa)
{
    ps5_u64 base = 0xffff800000000000ull | ((ps5_u64)*dmap_pml4_idx << 39) | ((ps5_u64)(long long)*dmap_pdp_idx << 30);

    return (void *)(base + pa);
}

void ps5_mm_bind(const struct ps5_bases *b, const struct lkl_kimports *imp)
{
    raw.pmap_enter = (int (*)(void *, ps5_u64, void *, ps5_u32, ps5_u32, ps5_u32))ps5_fw_text(PS5_FW_KIMPORTS_PMAP_ENTER, b);
    raw.pmap_remove = (void (*)(void *, ps5_u64, ps5_u64))ps5_fw_text(PS5_FW_KIMPORTS_PMAP_REMOVE, b);
    raw.invalidate_4k = (void (*)(void *, ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_4K, b);
    raw.invalidate_page = (void (*)(void *, ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_PG, b);
    raw.invalidate_range = (void (*)(void *, ps5_u64, ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_RANGE, b);
    raw.kernel_pmap = (void *)(b->text + ps5_fw(PS5_FW_PS5_DATA_KERNEL_PMAP));
    raw.invalidate_cache = (void (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_ALL_CORE_INSTRUCTION, b);
    raw.mtx_lock = (void (*)(void *, int, const char *, int))(*(const ps5_u64a *)&imp->mtx_lock_flags_);
    raw.mtx_unlock = (void (*)(void *, int, const char *, int))(*(const ps5_u64a *)&imp->mtx_unlock_flags_);
    user_copyin = (int (*)(const void *, void *, unsigned long))(*(const ps5_u64a *)&imp->copyin);
    raw.read_user = ps5_probe_read_user;
    dmap_pml4_idx = (const volatile ps5_u32 *)(b->text + ps5_fw(PS5_FW_PS5_DATA_DMAP_PML4_IDX));
    dmap_pdp_idx = (const volatile int *)(b->text + ps5_fw(PS5_FW_PS5_DATA_DMAP_PDP_IDX));
    ps5_group_bytes = ps5_fw(PS5_FW_PS5_SIZE_GROUP_BYTES);
    ps5_slot_bytes = ps5_fw(PS5_FW_PS5_SIZE_SLOT_BYTES);
    ps5_pmap_lock_word = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PMAP_LOCK_WORD);
    ps5_memattr_wb = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB);
    ps5_pmap_pml4 = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PMAP_PML4);
    ps5_pte_fw_bind();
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
    *out = (struct ps5_mm_stats){0};
    for (unsigned cpu = 0; cpu <= LKL_MM_COUNTER_CPUS; cpu++) {
        const struct ps5_mm_stats *s = &mm_counters[cpu].stats;
        out->enters += __atomic_load_n(&s->enters, __ATOMIC_RELAXED);
        out->removes += __atomic_load_n(&s->removes, __ATOMIC_RELAXED);
        out->refused += __atomic_load_n(&s->refused, __ATOMIC_RELAXED);
        out->pte_edits += __atomic_load_n(&s->pte_edits, __ATOMIC_RELAXED);
        out->invalidates += __atomic_load_n(&s->invalidates, __ATOMIC_RELAXED);
        for (unsigned k = 0; k < PS5_INVAL_KINDS; k++)
            out->inval_kind[k] += __atomic_load_n(&s->inval_kind[k], __ATOMIC_RELAXED);
        out->inval_dirty_only += __atomic_load_n(&s->inval_dirty_only, __ATOMIC_RELAXED);
        out->inval_pages += __atomic_load_n(&s->inval_pages, __ATOMIC_RELAXED);
        out->inval_span += __atomic_load_n(&s->inval_span, __ATOMIC_RELAXED);
        if (__atomic_load_n(&s->inval_max_span, __ATOMIC_RELAXED) > out->inval_max_span)
            out->inval_max_span = __atomic_load_n(&s->inval_max_span, __ATOMIC_RELAXED);
        out->inval_cycles += __atomic_load_n(&s->inval_cycles, __ATOMIC_RELAXED);
        if (__atomic_load_n(&s->inval_max_cycles, __ATOMIC_RELAXED) > out->inval_max_cycles)
            out->inval_max_cycles = __atomic_load_n(&s->inval_max_cycles, __ATOMIC_RELAXED);
    }
}

void ps5_mm_stat_edit(unsigned pte_edits, unsigned invalidates)
{
    MM_ADD(pte_edits, pte_edits);
    MM_ADD(invalidates, invalidates);
}

/* the lease holder is the only writer of its slot (as MM_ADD); the overflow slot is shared and uses atomics */
void ps5_mm_stat_inval(unsigned kind, ps5_u64 pages, ps5_u64 span, ps5_u64 cycles, int dirty_only)
{
    const unsigned slot = lkl_mm_counter_slot();
    struct ps5_mm_stats *s = &mm_counters[slot].stats;

    if (kind >= PS5_INVAL_KINDS)
        kind = PS5_INVAL_OTHER;
    lkl_mm_counter_add32(&s->invalidates, slot, 1);
    lkl_mm_counter_add32(&s->inval_kind[kind], slot, 1);
    if (dirty_only)
        lkl_mm_counter_add32(&s->inval_dirty_only, slot, 1);
    if (slot == LKL_MM_COUNTER_CPUS) {
        ps5_u64 m = __atomic_load_n(&s->inval_max_cycles, __ATOMIC_RELAXED);

        __atomic_fetch_add(&s->inval_pages, pages, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s->inval_span, span, __ATOMIC_RELAXED);
        {
            ps5_u64 ms = __atomic_load_n(&s->inval_max_span, __ATOMIC_RELAXED);

            while (span > ms && !__atomic_compare_exchange_n(&s->inval_max_span, &ms, span, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                ;
        }
        __atomic_fetch_add(&s->inval_cycles, cycles, __ATOMIC_RELAXED);
        while (cycles > m && !__atomic_compare_exchange_n(&s->inval_max_cycles, &m, cycles, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            ;
    } else {
        s->inval_pages += pages;
        s->inval_span += span;
        if (span > s->inval_max_span)
            s->inval_max_span = span;
        s->inval_cycles += cycles;
        if (cycles > s->inval_max_cycles)
            s->inval_max_cycles = cycles;
    }
}

int ps5_mm_enter(void *pmap, ps5_u64 va, void *descriptor, ps5_u32 prot, ps5_u32 flags)
{
    if (pmap == 0 || descriptor == 0 || (va & (PS5_GROUP_BYTES - 1)) != 0 || (prot & ~7u) != 0 || (prot & 1u) == 0) {
        MM_ADD(refused, 1);
        lkl_printf("ps5: pmap_enter refused va=%llx prot=%x\n", va, prot);
        return 22;
    }
    MM_ADD(enters, 1);
    return raw.pmap_enter(pmap, va, descriptor, prot, flags, 0) == 0 ? 0 : 12;
}

int ps5_mm_enter_dark(void *pmap, ps5_u64 va, void *descriptor)
{
    if (pmap == 0 || descriptor == 0 || (va & (PS5_GROUP_BYTES - 1)) != 0) {
        MM_ADD(refused, 1);
        return 22;
    }
    /* Sony treats prot=0 as a successful no-op. The firmware's dark
     * protection creates an accounted group with no present user PTEs. */
    MM_ADD(enters, 1);
    return raw.pmap_enter(pmap, va, descriptor,
                          (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_PMAP_DARK_PROT),
                          0, 0) == 0 ? 0 : 12;
}

int ps5_mm_remove(void *pmap, ps5_u64 sva, ps5_u64 eva)
{
    if (pmap == 0 || (sva & (PS5_GROUP_BYTES - 1)) != 0 || (eva & (PS5_GROUP_BYTES - 1)) != 0 || eva <= sva) {
        MM_ADD(refused, 1);
        lkl_printf("ps5: pmap_remove refused %llx..%llx\n", sva, eva);
        return 22;
    }
    MM_ADD(removes, 1);
    raw.pmap_remove(pmap, sva, eva);
    return 0;
}
