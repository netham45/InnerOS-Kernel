/*
 * ps5_mm_adapt.c - see ps5_mm_adapt.h.  Position independent, no libc.
 */
#include "ps5_mm_adapt.h"
#include "ps5_risk.h"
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
ps5_u32 ps5_pmap_lock_word, ps5_pmap_pml4, ps5_pmap_active;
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

/* The pmap is current on this CPU when CR3 holds its PML4 (the PCID bits and no-flush bit of CR3 are not part of the frame).  Used for the same-CPU half of a skipped shootdown, so only a CR3 read and invlpg run here. */
static int ps5_invalidate_local(void *pmap, ps5_u64 sva, ps5_u64 eva)
{
    const ps5_u64 pml4_pa = *(const volatile ps5_u64 *)((const char *)pmap + ps5_pmap_pml4) - (ps5_u64)dmap_live(0);
    ps5_u64 cr3, a;

    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    if ((cr3 & PS5_PTE_FRAME) != pml4_pa)
        return 0;
    for (a = sva & ~0xfffull; a < eva; a += 0x1000)
        __asm__ volatile("invlpg (%0)" : : "r"(a) : "memory");
    return 1;
}

static void (*sony_invalidate_range)(void *, ps5_u64, ps5_u64);

static void ps5_invalidate_range(void *pmap, ps5_u64 sva, ps5_u64 eva)
{
    volatile ps5_u64 *risk = ps5_risk_begin(PS5_RISK_FLUSH);

    sony_invalidate_range(pmap, sva, eva);
    ps5_risk_end(risk);
}

void ps5_mm_bind(const struct ps5_bases *b, const struct lkl_kimports *imp)
{
    raw.pmap_enter = (int (*)(void *, ps5_u64, void *, ps5_u32, ps5_u32, ps5_u32))ps5_fw_text(PS5_FW_KIMPORTS_PMAP_ENTER, b);
    raw.pmap_remove = (void (*)(void *, ps5_u64, ps5_u64))ps5_fw_text(PS5_FW_KIMPORTS_PMAP_REMOVE, b);
    raw.invalidate_4k = (void (*)(void *, ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_4K, b);
    raw.invalidate_page = (void (*)(void *, ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_PG, b);
    sony_invalidate_range = (void (*)(void *, ps5_u64, ps5_u64))ps5_fw_text(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_RANGE, b);
    raw.invalidate_range = ps5_invalidate_range;
    raw.kernel_pmap = (void *)(b->text + ps5_fw(PS5_FW_PS5_DATA_KERNEL_PMAP));
    raw.invalidate_cache = (void (*)(void))ps5_fw_text(PS5_FW_PS5_FUNC_ALL_CORE_INSTRUCTION, b);
    raw.change_attr = (int (*)(ps5_u64, ps5_u64, int))ps5_fw_text(PS5_FW_PS5_FUNC_PMAP_CHANGE_ATTR, b);
    raw.mtx_lock = (void (*)(void *, int, const char *, int))(*(const ps5_u64a *)&imp->mtx_lock_flags_);
    raw.mtx_unlock = (void (*)(void *, int, const char *, int))(*(const ps5_u64a *)&imp->mtx_unlock_flags_);
    user_copyin = (int (*)(const void *, void *, unsigned long))(*(const ps5_u64a *)&imp->copyin);
    raw.read_user = ps5_probe_read_user;
    raw.invalidate_local = ps5_invalidate_local;
    dmap_pml4_idx = (const volatile ps5_u32 *)(b->text + ps5_fw(PS5_FW_PS5_DATA_DMAP_PML4_IDX));
    dmap_pdp_idx = (const volatile int *)(b->text + ps5_fw(PS5_FW_PS5_DATA_DMAP_PDP_IDX));
    ps5_group_bytes = ps5_fw(PS5_FW_PS5_SIZE_GROUP_BYTES);
    ps5_slot_bytes = ps5_fw(PS5_FW_PS5_SIZE_SLOT_BYTES);
    ps5_pmap_lock_word = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PMAP_LOCK_WORD);
    ps5_memattr_wb = (ps5_u32)ps5_fw(PS5_FW_PS5_CONST_MEMATTR_WB);
    ps5_pmap_pml4 = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PMAP_PML4);
    ps5_pmap_active = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PMAP_PM_ACTIVE);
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

static void sum_max64(ps5_u64 *out, const ps5_u64 *f)
{
    const ps5_u64 v = __atomic_load_n(f, __ATOMIC_RELAXED);

    if (v > *out)
        *out = v;
}

/* The core links without libc: a large aggregate zero-init would emit a memset call. */
static void mm_zero(void *p, unsigned long n)
{
    volatile unsigned char *b = p;
    while (n--)
        *b++ = 0;
}

void ps5_mm_stats(struct ps5_mm_stats *out)
{
    mm_zero(out, sizeof(*out));
    for (unsigned cpu = 0; cpu <= LKL_MM_COUNTER_CPUS; cpu++) {
        const struct ps5_mm_stats *s = &mm_counters[cpu].stats;
        out->enters += __atomic_load_n(&s->enters, __ATOMIC_RELAXED);
        out->removes += __atomic_load_n(&s->removes, __ATOMIC_RELAXED);
        out->refused += __atomic_load_n(&s->refused, __ATOMIC_RELAXED);
        out->pte_edits += __atomic_load_n(&s->pte_edits, __ATOMIC_RELAXED);
        out->invalidates += __atomic_load_n(&s->invalidates, __ATOMIC_RELAXED);
        for (unsigned k = 0; k < PS5_INVAL_KINDS; k++)
            out->inval_kind[k] += __atomic_load_n(&s->inval_kind[k], __ATOMIC_RELAXED);
        out->inval_pages += __atomic_load_n(&s->inval_pages, __ATOMIC_RELAXED);
        out->inval_span += __atomic_load_n(&s->inval_span, __ATOMIC_RELAXED);
        sum_max64(&out->inval_max_span, &s->inval_max_span);
        out->inval_cycles += __atomic_load_n(&s->inval_cycles, __ATOMIC_RELAXED);
        sum_max64(&out->inval_max_cycles, &s->inval_max_cycles);
        for (unsigned k = 0; k < PS5_FAN_BUCKETS; k++) {
            out->inval_fan_calls[k] += __atomic_load_n(&s->inval_fan_calls[k], __ATOMIC_RELAXED);
            out->inval_fan_cyc[k] += __atomic_load_n(&s->inval_fan_cyc[k], __ATOMIC_RELAXED);
            sum_max64(&out->inval_fan_max[k], &s->inval_fan_max[k]);
        }
        for (unsigned k = 0; k < PS5_CHG_KINDS; k++) {
            out->inval_chg_calls[k] += __atomic_load_n(&s->inval_chg_calls[k], __ATOMIC_RELAXED);
            out->inval_chg_cyc[k] += __atomic_load_n(&s->inval_chg_cyc[k], __ATOMIC_RELAXED);
            out->inval_skip[k] += __atomic_load_n(&s->inval_skip[k], __ATOMIC_RELAXED);
        }
        out->inval_local += __atomic_load_n(&s->inval_local, __ATOMIC_RELAXED);
    }
}

void ps5_mm_stat_edit(unsigned pte_edits, unsigned invalidates)
{
    MM_ADD(pte_edits, pte_edits);
    MM_ADD(invalidates, invalidates);
}

/* the lease holder is the only writer of its slot (as MM_ADD); the overflow slot is shared and uses atomics */
static void add64(ps5_u64 *f, unsigned slot, ps5_u64 n)
{
    if (slot == LKL_MM_COUNTER_CPUS)
        __atomic_fetch_add(f, n, __ATOMIC_RELAXED);
    else
        *f += n;
}

static void max64(ps5_u64 *f, unsigned slot, ps5_u64 v)
{
    if (slot == LKL_MM_COUNTER_CPUS) {
        ps5_u64 m = __atomic_load_n(f, __ATOMIC_RELAXED);

        while (v > m && !__atomic_compare_exchange_n(f, &m, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            ;
    } else if (v > *f) {
        *f = v;
    }
}

void ps5_mm_stat_inval(unsigned kind, unsigned chg, unsigned fan, ps5_u64 pages, ps5_u64 span, ps5_u64 cycles)
{
    const unsigned slot = lkl_mm_counter_slot();
    struct ps5_mm_stats *s = &mm_counters[slot].stats;
    const unsigned fb = fan <= 1 ? PS5_FAN_1 : fan <= 3 ? PS5_FAN_2_3 : fan <= 7 ? PS5_FAN_4_7 : fan <= 11 ? PS5_FAN_8_11 : PS5_FAN_12P;

    if (kind >= PS5_INVAL_KINDS)
        kind = PS5_INVAL_OTHER;
    if (chg >= PS5_CHG_KINDS)
        chg = PS5_CHG_OTHER;
    lkl_mm_counter_add32(&s->invalidates, slot, 1);
    lkl_mm_counter_add32(&s->inval_kind[kind], slot, 1);
    add64(&s->inval_pages, slot, pages);
    add64(&s->inval_span, slot, span);
    max64(&s->inval_max_span, slot, span);
    add64(&s->inval_cycles, slot, cycles);
    max64(&s->inval_max_cycles, slot, cycles);
    add64(&s->inval_fan_calls[fb], slot, 1);
    add64(&s->inval_fan_cyc[fb], slot, cycles);
    max64(&s->inval_fan_max[fb], slot, cycles);
    add64(&s->inval_chg_calls[chg], slot, 1);
    add64(&s->inval_chg_cyc[chg], slot, cycles);
}

void ps5_mm_stat_inval_skip(unsigned chg, int local)
{
    const unsigned slot = lkl_mm_counter_slot();
    struct ps5_mm_stats *s = &mm_counters[slot].stats;

    add64(&s->inval_skip[chg < PS5_CHG_KINDS ? chg : PS5_CHG_OTHER], slot, 1);
    if (local)
        add64(&s->inval_local, slot, 1);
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
