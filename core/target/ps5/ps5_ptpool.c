/*
 * ps5_ptpool.c - see ps5_ptpool.h.  Position independent, no libc.
 */
#include "ps5_ptpool.h"
#include "ps5_fw.h"
#include "ps5_mm_adapt.h"
#include "ps5_adapt.h"
#include "mm_pte.h"
#include "ps5_kmap.h"
#include "lkl_keep.h"
#include "lkl_mm.h"
#include "lkl_mm_counter.h"
#include "lkl_host.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) u64a;

#define LEAF_2M (2ull << 20)
#define GIB     (1ull << 30)
#define PML4_SPAN (512ull << 30)

static ps5_u64 text;
ps5_u64 ps5_pt_pool_raw, ps5_pt_pool_stride, ps5_pt_node_bytes;
ps5_u32 ps5_pt_pool_lock, ps5_pt_pool_head, ps5_pt_pool_nodes, ps5_pt_pool_nodes_b, ps5_pt_pool_count;
ps5_u32 ps5_pt_ext_domain, ps5_pmap_domain, ps5_pt_pool_enabled, ps5_pt_pool_quota, ps5_pt_pool_reserved, ps5_pt_pool_pa;
static ps5_u32 pt_node_domain_off;
static ps5_u32 X_pages(void);
static ps5_u32 unreadable_logged;
static struct ps5_ptpool_stats st = { .min_free = 0xffffffffu };
static struct ptpool_check_slot {
    ps5_u32 checks, walks, granted_pages;
    char pad[64];
} __attribute__((aligned(64))) check_slots[LKL_MM_COUNTER_CPUS + 1];
#define POOL_ADD(f, n) do { unsigned cpu_ = lkl_mm_counter_slot(); \
    lkl_mm_counter_add32(&check_slots[cpu_].f, cpu_, (n)); } while (0)
static void ptpool_totals(struct ps5_ptpool_stats *out)
{
    out->checks = out->walks = out->granted_pages = 0;
    for (unsigned cpu = 0; cpu <= LKL_MM_COUNTER_CPUS; cpu++) {
        out->checks += __atomic_load_n(&check_slots[cpu].checks, __ATOMIC_RELAXED);
        out->walks += __atomic_load_n(&check_slots[cpu].walks, __ATOMIC_RELAXED);
        out->granted_pages += __atomic_load_n(&check_slots[cpu].granted_pages, __ATOMIC_RELAXED);
    }
}
#ifdef LKL_SMP
static ps5_u32 pool0_pending;
#endif

void ps5_ptpool_bind(ps5_u64 text_base)
{
    text = text_base;
    ps5_pt_pool_raw = ps5_fw(PS5_FW_PS5_DATA_PT_POOL);
    ps5_pt_pool_stride = ps5_fw(PS5_FW_PS5_SIZE_PT_POOL_STRIDE);
    ps5_pt_node_bytes = ps5_fw(PS5_FW_PS5_SIZE_PT_NODE_BYTES);
    ps5_pt_pool_lock = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_LOCK);
    ps5_pt_pool_head = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_HEAD);
    ps5_pt_pool_nodes = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_NODES);
    ps5_pt_pool_nodes_b = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_NODES_B);
    ps5_pt_pool_count = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_COUNT);
    ps5_pt_ext_domain = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_EXT_DOMAIN);
    ps5_pmap_domain = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PMAP_DOMAIN);
    ps5_pt_pool_enabled = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_ENABLED);
    ps5_pt_pool_quota = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_QUOTA);
    ps5_pt_pool_reserved = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_RESERVED);
    ps5_pt_pool_pa = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PT_POOL_PA);
    pt_node_domain_off = (ps5_u32)ps5_fw(PS5_FW_PS5_OFF_PTPOOL_NODE_DOMAIN);
}

static ps5_u64 ld64(ps5_u64 addr)
{
    return __atomic_load_n((const volatile u64a *)addr, __ATOMIC_RELAXED);
}

int ps5_ptpool_read(struct ps5_ptpool *out)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    ps5_u64 pool, base, node, end, base_b, end_b = 0;
    ps5_u32 cap, cap_b = 0, n = 0;

    out->capacity = out->free = out->unsure = 0;
    if (text == 0 || r->mtx_lock == 0)
        return 6;
    pool = text + PS5_RAW_PT_POOL;
    cap = *(const volatile ps5_u32 *)(pool + PS5_PT_POOL_COUNT);
    base = ld64(pool + PS5_PT_POOL_NODES);
    if (!PS5_KPTR_OK(base) || cap == 0 || cap > (1u << 20))
        return 6;
    end = base + (ps5_u64)cap * PS5_PT_NODE_BYTES;
    base_b = ld64(pool + PS5_PT_POOL_NODES_B);
    if (base_b != 0) {                                           /* the second array (ps5_ptpool_extend0) */
        cap_b = *(const volatile ps5_u32 *)(pool + PS5_PT_POOL_COUNT_B);
        if (!PS5_KPTR_OK(base_b) || cap_b == 0 || cap_b > (1u << 20)) {
            out->unsure = 1;
            base_b = 0;
            cap_b = 0;
        } else {
            end_b = base_b + (ps5_u64)cap_b * PS5_PT_NODE_BYTES;
        }
    }
    out->capacity = cap + cap_b;
    r->mtx_lock((char *)(unsigned long)pool + PS5_PT_POOL_LOCK, 0, 0, 0);
    node = ld64(pool + PS5_PT_POOL_HEAD);
    while (node != 0) {
        const int in_a = node >= base && node < end && ((node - base) % PS5_PT_NODE_BYTES) == 0;
        const int in_b = base_b != 0 && node >= base_b && node < end_b && ((node - base_b) % PS5_PT_NODE_BYTES) == 0;

        if ((!in_a && !in_b) || n >= cap + cap_b) {
            out->unsure = 1;                                     /* stray pointer, foreign array or a cycle: stop, report what was counted */
            break;
        }
        n++;
        node = ld64(node);
    }
    r->mtx_unlock((char *)(unsigned long)pool + PS5_PT_POOL_LOCK, 0, 0, 0);
    out->free = n;
    POOL_ADD(walks, 1);
    __atomic_store_n(&st.last_free, n, __ATOMIC_RELAXED);
#ifdef LKL_SMP
    ps5_u32 old = __atomic_load_n(&st.min_free, __ATOMIC_RELAXED);

    while (n < old && !__atomic_compare_exchange_n(&st.min_free, &old, n, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
#else
    if (n < __atomic_load_n(&st.min_free, __ATOMIC_RELAXED))
        __atomic_store_n(&st.min_free, n, __ATOMIC_RELAXED);
#endif
    return 0;
}

static int present(ps5_u64 e)
{
    return (e & PS5_PTE_SEEN) != 0;
}

ps5_u32 ps5_pt_need_split(void *pmap, ps5_u64 va, ps5_u64 bytes, int leaf, ps5_u32 *upper)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *pml4, *pdp = 0, *pd = 0;
    ps5_u64 a, end, region_end, e;
    ps5_u64 cur_pml4 = ~0ull, cur_pdp = ~0ull;      /* the 512 GiB / 1 GiB regions whose table state is cached */
    int pdp_absent = 0, pd_absent = 0;
    ps5_u32 need = 0, up = 0;          /* need = PT pages (the level the pmap-domain byte selects), up = PDP + PD pages (always domain 0) */

    if (upper)
        *upper = 0;
    if (pmap == 0 || bytes == 0 || va + bytes < va)
        return 0;
#ifdef LKL_SMP
    r->mtx_lock((char *)pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
#endif
    pml4 = *(volatile ps5_u64 *const *)((char *)pmap + PS5_PMAP_PML4);
#ifdef LKL_SMP
    if (pml4 == 0) {
        r->mtx_unlock((char *)pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
        return 0;
    }
#else
    if (pml4 == 0)
        return 0;
#endif
    end = va + bytes;
    for (a = va & ~(LEAF_2M - 1); a < end; a = region_end) {
        const int whole = a >= va && a + LEAF_2M <= end;      /* this 2 MiB region is covered completely */
        const int use_leaf = leaf && whole;

        region_end = a + LEAF_2M;
        if ((a >> 39) != cur_pml4) {                           /* a new 512 GiB region: is there a PDP page? */
            cur_pml4 = a >> 39;
            cur_pdp = ~0ull;
            e = ld64((ps5_u64)(unsigned long)&pml4[(a >> 39) & 0x1ff]);
            pdp_absent = !present(e);
            pdp = pdp_absent ? 0 : (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
            if (pdp_absent)
                up++;                                          /* the PDP page */
        }
        if ((a >> 30) != cur_pdp) {                            /* a new 1 GiB region: is there a PD page? */
            cur_pdp = a >> 30;
            if (pdp_absent) {
                pd_absent = 1;
                pd = 0;
            } else {
                e = ld64((ps5_u64)(unsigned long)&pdp[(a >> 30) & 0x1ff]);
                if (present(e) && (e & PS5_PTE_PS)) {          /* a 1 GiB leaf: nothing below it needs pages (a conflicting mapping is the caller's error) */
                    pd_absent = 0;
                    pd = 0;
                    a = (a & ~(GIB - 1)) + GIB - LEAF_2M;      /* skip the rest of this GiB */
                    region_end = a + LEAF_2M;
                    cur_pdp = ~0ull;
                    continue;
                }
                pd_absent = !present(e);
                pd = pd_absent ? 0 : (volatile ps5_u64 *)r->dmap(e & PS5_PTE_FRAME);
            }
            if (pd_absent)
                up++;                                          /* the PD page */
        }
        if (use_leaf)
            continue;                                          /* a 2 MiB leaf takes no PT page */
        if (pd_absent) {
            need++;                                            /* the PT page of a brand-new PD */
        } else {
            e = ld64((ps5_u64)(unsigned long)&pd[(a >> 21) & 0x1ff]);
            if (!present(e))
                need++;                                        /* the PT page; a present PS entry or table needs none */
        }
    }
#ifdef LKL_SMP
    r->mtx_unlock((char *)pmap + PS5_PMAP_LOCK_WORD, 0, 0, 0);
#endif
    if (upper)
        *upper = up;
    return need;
}

ps5_u32 ps5_pt_need(void *pmap, ps5_u64 va, ps5_u64 bytes, int leaf)
{
    ps5_u32 up, pt = ps5_pt_need_split(pmap, va, bytes, leaf, &up);

    return pt + up;
}

/* Downward level crossings (once each, re-armed when the pool recovers 256 pages above the level): attributes the pool's fall to the moment it happened. */
static const ps5_u32 levels[PS5_PTPOOL_NLEVELS] = { 3600, 3000, 2400, 1800, 1400, 1200 };
static ps5_u32 level_armed = (1u << PS5_PTPOOL_NLEVELS) - 1;

static void note_level(ps5_u32 free)
{
    unsigned i;

    for (i = 0; i < PS5_PTPOOL_NLEVELS; i++) {
        const ps5_u32 bit = 1u << i;

        if (free < levels[i] && (__atomic_load_n(&level_armed, __ATOMIC_RELAXED) & bit)) {
            __atomic_and_fetch(&level_armed, ~bit, __ATOMIC_RELAXED);
            struct ps5_ptpool_stats snap;
            ps5_ptpool_stats_get(&snap);
            lkl_printf("ps5: ptpool: free fell to %u (below %u): guard checks=%u refused=%u granted=%u pages\n", free, levels[i], snap.checks, snap.refused, snap.granted_pages);
        } else if (free >= levels[i] + 256) {
            __atomic_or_fetch(&level_armed, bit, __ATOMIC_RELAXED);
        }
    }
}

/* One free-count sample with a label, for the console's attribution of the pool's fall (donation done, guest RAM mapped, export mapped, RAM given back); bounded. */
void ps5_ptpool_sample(const char *where)
{
    struct ps5_ptpool p;
    static ps5_u32 n;

    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) > PS5_PTPOOL_SAMPLES)
        return;
    if (ps5_ptpool_read(&p) != 0)
        return;
    {
        struct ps5_ptpool_stats snap;

        ps5_ptpool_stats_get(&snap);
        if (ps5_ptres_active())
            lkl_printf("ps5: ptpool: free=%u at %s (guard granted %u pages), reserve free=%u of %u\n", p.free, where, snap.granted_pages, ps5_ptres_free(), X_pages());
        else
            lkl_printf("ps5: ptpool: free=%u at %s (guard granted %u pages)\n", p.free, where, snap.granted_pages);
    }
}

#ifdef LKL_SMP
static int pool0_allow(ps5_u32 need, ps5_u32 pending, int kva_growth)
#else
int ps5_ptpool_allow(ps5_u32 need)
#endif
{
    struct ps5_ptpool p;

    POOL_ADD(checks, 1);
    if (need == 0)
        return 0;
    if (ps5_ptpool_read(&p) != 0 || p.unsure) {
        __atomic_add_fetch(&st.guard_unreadable, 1, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&unreadable_logged, 1, __ATOMIC_RELAXED))
            lkl_printf("ps5: ptpool: pool unreadable or uncertain: guard refusing allocations\n");
        return 12;
    }
    const ps5_u32 floor =
#ifdef LKL_SMP
        !kva_growth &&
#endif
        ps5_ptres_active() ? PS5_PTPOOL_FLOOR_EXT + PS5_PTPOOL_UPPER_MARGIN + PS5_PTPOOL_UPPER_HEADROOM : PS5_PTPOOL_FLOOR;
#ifdef LKL_SMP
    if (p.free < floor || p.free - floor < pending) {
#else
    if (p.free < need + floor) {
#endif
        const ps5_u32 n = __atomic_add_fetch(&st.refused, 1, __ATOMIC_RELAXED);

        /* A guest retrying a refused mapping refuses thousands of times (console g18, 3072 MiB: 4459 lines overwrote 2443 older ring lines, BOOT and halt included): the first
         * PS5_PTPOOL_LOG_FIRST refusals and then every PS5_PTPOOL_LOG_EVERY-th are logged, with the running count. */
        if (n <= PS5_PTPOOL_LOG_FIRST || n % PS5_PTPOOL_LOG_EVERY == 0)
            lkl_printf("ps5: ptpool refused %u page(s) (refusal #%u): free=%u capacity=%u floor=%u\n", need, n, p.free, p.capacity, floor);
        note_level(p.free);
        return 12;
    }
    POOL_ADD(granted_pages, need);
    note_level(p.free);
    return 0;
}

#ifdef LKL_SMP
int ps5_ptpool_allow(ps5_u32 need)
{
    return pool0_allow(need, need + __atomic_load_n(&pool0_pending, __ATOMIC_ACQUIRE), 0);
}

static int pool0_claim(ps5_u32 need, int kva_growth)
{
    int err;

    if (!need)
        return pool0_allow(0, 0, kva_growth);
    /* Take the charge before reading the pool. An earlier claimant may
     * already have allocated its pages; double-counting it until it drops
     * the charge is conservative. A later claimant must count this one. */
    err = pool0_allow(need, __atomic_add_fetch(&pool0_pending, need, __ATOMIC_ACQ_REL), kva_growth);
    if (err)
        ps5_ptpool_drop(need);
    return err;
}

int ps5_ptpool_claim(ps5_u32 need)
{
    return pool0_claim(need, 0);
}

int lkl_target_kva_claim(unsigned long long bytes, unsigned *pages)
{
    const ps5_u64 need = bytes == 0 ? 0 :
        (bytes / LEAF_2M) * PS5_KVA_GROWTH_PERMILLE / 1000 + PS5_KVA_GROWTH_FIXED;

    if (need > 0xffffffffu)
        return 12;
    *pages = (ps5_u32)need;
    return pool0_claim(*pages, 1);                       /* the guest's own tables live in the page-table reserve, never in this pool: nothing of the guest's is left to evict for it */
}

void ps5_ptpool_drop(ps5_u32 need)
{
    if (need)
        __atomic_sub_fetch(&pool0_pending, need, __ATOMIC_RELEASE);
}
#endif

ps5_u32 ps5_ptpool_last_free(void)
{
    return __atomic_load_n(&st.last_free, __ATOMIC_RELAXED);
}

int ps5_ptpool_check(void *pmap, ps5_u64 va, ps5_u64 bytes, int leaf)
{
    return ps5_ptpool_allow(ps5_pt_need(pmap, va, bytes, leaf));
}

void ps5_ptpool_stats_get(struct ps5_ptpool_stats *out)
{
    PS5_STATS_READ(out, st);
    ptpool_totals(out);
}

extern void lkl_mm_stats(struct lkl_mm_stats *out) __attribute__((weak));        /* absent in the staged bring-up image (no projector linked): the mm counters then read 0 */
static void memset_zero_stats(struct lkl_mm_stats *m)
{
    unsigned long long *w = (unsigned long long *)m;
    unsigned i;

    for (i = 0; i < sizeof(*m) / sizeof(*w); i++)
        w[i] = 0;
}

/* The periodic `ps5: stats` ring line (host_timer.c, every LKL_TARGET_STATS_PERIOD_NS): counters only, no lock, no kernel memory read (the pool numbers are the guard's last walk). */
extern void lkl_mm_leaf_counts(ps5_u32 out[2]) __attribute__((weak));      /* mm_proj_target.inc: 2 MiB leaf counters (absent where no projector is linked) */

extern void ps5_lease_stats_line(void) __attribute__((weak));       /* ps5_lease_stats.c: the lease-phase lines (absent in host builds that do not link it) */
extern void lkl_net_icmp_line(void) __attribute__((weak));          /* core/net/net_icmp.inc: the ICMP echo proxy counters (absent unless LKL_TARGET_NET_ICMP; silent until a counter moved) */
extern void lkl_net_socket_line(void) __attribute__((weak));        /* socket-table occupancy and separate registry/native fd pressure */
extern void lkl_dev_file_line(void) __attribute__((weak));          /* core/dev/dev_blk_file.c: part-file descriptor open/close and reference counters (silent until a part was opened) */
extern void lkl_proc_steps_line(void) __attribute__((weak));        /* core/proc/proc_start.c: LKL_PROC_STEPS counters (writes nothing while the knob is off; absent in host builds without core/proc) */
extern void lkl_mm_vplock_line(void) __attribute__((weak));         /* core/mm/mm_proj.c: vmproj lock contention by caller class (silent until the lock was taken) */

void lkl_target_stats_line(void)
{
    struct lkl_mm_stats ms;

    memset_zero_stats(&ms);
    if (lkl_mm_stats != 0)
        lkl_mm_stats(&ms);
    /* lkl_printf formats into a 200 byte buffer (host_log.c): one line longer than 199 characters loses its tail (the m3bm line lost shortage/naps/err), so two lines */
    {
        struct ps5_ptpool_stats p;

        ps5_ptpool_stats_get(&p);
        lkl_printf("ps5: stats: ptpool last_free=%u min_free=%u checks=%u refused=%u granted=%u walks=%u\n",
                   p.last_free, p.min_free, p.checks, p.refused, p.granted_pages, p.walks);
        lkl_printf("ps5: stats: ptguard domain0_fallback=%u unreadable=%u reserve_eagain=%u\n",
                   p.domain0_fallback, p.guard_unreadable, p.reserve_exhausted);
    }
    lkl_printf("ps5: stats: mm attached=%llu live=%llu map_rw=%llu map_ro=%llu unmap=%llu/%llu prot=%llu shortage=%llu naps=%llu err=%llu\n", (unsigned long long)ms.attached,
               (unsigned long long)ms.vmproj_live, (unsigned long long)ms.map_rw, (unsigned long long)ms.map_ro, (unsigned long long)ms.unmap_calls, (unsigned long long)ms.unmap_pages,
               (unsigned long long)ms.protect_calls, (unsigned long long)ms.map_shortage, (unsigned long long)ms.map_backoff_naps, (unsigned long long)ms.errors);
    {   /* ps5_ownpt.c inval(): calls = sum of the per-kind counts (the all-CPU shootdowns actually issued); cyc = TSC cycles inside the kernel's invalidate_range; pages = translations really rewritten or cleared, span = pages of the ranges handed to
         * invalidate_range (a release spans 512 GiB).  inval-fan: the same calls by the popcount of pmap+0x40 (pm_active) when the call began: f1 = 0 or 1 CPU, f2_3, f4_7, f8_11, f12p; each n/cyc/max.  inval-chg: by what the rewrite
         * did (strongest slot of the call).  inval-skip: ps5_own_set rewrites answered without a shootdown (WIDEN = access only gained on the same frame, DONLY = Accessed/Dirty only) and the local invlpg passes done instead.
         * One line stays under the 199 characters lkl_printf formats. */
        struct ps5_mm_stats is;
        unsigned long long calls = 0;
        unsigned k;
#define IU(x) ((unsigned long long)(x))

        ps5_mm_stats(&is);
        for (k = 0; k < PS5_INVAL_KINDS; k++)
            calls += is.inval_kind[k];
        lkl_printf("ps5: stats: inval calls=%llu pages=%llu cyc=%llu max_cyc=%llu\n", calls, IU(is.inval_pages), IU(is.inval_cycles), IU(is.inval_max_cycles));
        lkl_printf("ps5: stats: inval-op map=%llu slots=%llu unmap=%llu prot=%llu other=%llu\n", IU(is.inval_kind[PS5_INVAL_MAP]), IU(is.inval_kind[PS5_INVAL_SLOTS]),
                   IU(is.inval_kind[PS5_INVAL_UNMAP]), IU(is.inval_kind[PS5_INVAL_PROT]), IU(is.inval_kind[PS5_INVAL_OTHER]));
        lkl_printf("ps5: stats: inval-span span=%llu max_span=%llu\n", IU(is.inval_span), IU(is.inval_max_span));
        lkl_printf("ps5: stats: inval-fan f1=%llu/%llu/%llu f2_3=%llu/%llu/%llu f4_7=%llu/%llu/%llu\n", IU(is.inval_fan_calls[PS5_FAN_1]), IU(is.inval_fan_cyc[PS5_FAN_1]), IU(is.inval_fan_max[PS5_FAN_1]),
                   IU(is.inval_fan_calls[PS5_FAN_2_3]), IU(is.inval_fan_cyc[PS5_FAN_2_3]), IU(is.inval_fan_max[PS5_FAN_2_3]), IU(is.inval_fan_calls[PS5_FAN_4_7]), IU(is.inval_fan_cyc[PS5_FAN_4_7]),
                   IU(is.inval_fan_max[PS5_FAN_4_7]));
        lkl_printf("ps5: stats: inval-fanhi f8_11=%llu/%llu/%llu f12p=%llu/%llu/%llu\n", IU(is.inval_fan_calls[PS5_FAN_8_11]), IU(is.inval_fan_cyc[PS5_FAN_8_11]), IU(is.inval_fan_max[PS5_FAN_8_11]),
                   IU(is.inval_fan_calls[PS5_FAN_12P]), IU(is.inval_fan_cyc[PS5_FAN_12P]), IU(is.inval_fan_max[PS5_FAN_12P]));
        lkl_printf("ps5: stats: inval-chg widen=%llu/%llu narrow=%llu/%llu frame=%llu/%llu\n", IU(is.inval_chg_calls[PS5_CHG_WIDEN]), IU(is.inval_chg_cyc[PS5_CHG_WIDEN]), IU(is.inval_chg_calls[PS5_CHG_NARROW]),
                   IU(is.inval_chg_cyc[PS5_CHG_NARROW]), IU(is.inval_chg_calls[PS5_CHG_FRAME]), IU(is.inval_chg_cyc[PS5_CHG_FRAME]));
        lkl_printf("ps5: stats: inval-chg2 donly=%llu/%llu clear=%llu/%llu other=%llu/%llu\n", IU(is.inval_chg_calls[PS5_CHG_DONLY]), IU(is.inval_chg_cyc[PS5_CHG_DONLY]), IU(is.inval_chg_calls[PS5_CHG_CLEAR]),
                   IU(is.inval_chg_cyc[PS5_CHG_CLEAR]), IU(is.inval_chg_calls[PS5_CHG_OTHER]), IU(is.inval_chg_cyc[PS5_CHG_OTHER]));
        lkl_printf("ps5: stats: inval-skip widen=%llu donly=%llu local=%llu\n", IU(is.inval_skip[PS5_CHG_WIDEN]), IU(is.inval_skip[PS5_CHG_DONLY]), IU(is.inval_local));
#undef IU
    }
    {   /* ps5_kmap.c ps5_kmap_unmap: every Linux pte_clear of a hosted alias is one single-page call with a synchronous all-CPU invalidate; cyc = TSC cycles per call summed / worst; if_off = calls with interrupts disabled */
        struct ps5_kmap_stats ks;
        struct lkl_host_kmap_stats hs;

        ps5_kmap_stats_get(&ks);
        if (ks.unmap_calls != 0)
            lkl_printf("ps5: stats: kmap-unmap calls=%llu pages=%llu cleared=%llu single=%llu cyc=%llu max_cyc=%llu if_off=%llu lazy=%llu\n", (unsigned long long)ks.unmap_calls, (unsigned long long)ks.unmap_pages,
                       (unsigned long long)ks.unmap_cleared, (unsigned long long)ks.unmap_single, (unsigned long long)ks.unmap_cycles, (unsigned long long)ks.unmap_max_cycles,
                       (unsigned long long)ks.unmap_if_off, (unsigned long long)ks.unmap_lazy);
        lkl_host_kmap_stats(&hs);
        if (hs.flush_ops != 0)
            lkl_printf("ps5: stats: kmap-flush ops=%llu hits=%llu stale=%llu ext=%llu span=%llu cyc=%llu max_cyc=%llu forced=%llu if_off=%llu\n", (unsigned long long)hs.flush_ops, (unsigned long long)hs.flush_hits,
                       (unsigned long long)hs.flush_pages, (unsigned long long)hs.flush_ext, (unsigned long long)ks.flush_pages, (unsigned long long)ks.flush_cycles, (unsigned long long)ks.flush_max_cycles,
                       (unsigned long long)hs.forced, (unsigned long long)ks.flush_if_off);
    }
    if (lkl_mm_leaf_counts != 0) {
        ps5_u32 lc[2];

        lkl_mm_leaf_counts(lc);
        if (lc[0] != 0 || lc[1] != 0)                                   /* only once a 2 MiB leaf was ever asked for: map2m installed / refused ineligible */
            lkl_printf("ps5: stats: leaf map2m=%u ineligible=%u\n", lc[0], lc[1]);
    }
    if (ps5_ptres_active()) {
        struct ps5_ptres_stats rs;
        const ps5_u32 f = ps5_ptres_free();

        ps5_ptres_stats_get(&rs);
        lkl_printf("ps5: stats: ptres pages=%u free=%u min_free=%u in_use=%u room_checks=%u room_refused=%u installs=%u\n",
                   rs.pages, f, rs.min_free, rs.pages - f, rs.room_checks, rs.room_refused, rs.installs);
    }
    if (ps5_lease_stats_line != 0)
        ps5_lease_stats_line();
    if (lkl_proc_steps_line != 0)
        lkl_proc_steps_line();
    if (lkl_net_socket_line != 0)
        lkl_net_socket_line();
    if (lkl_dev_file_line != 0)
        lkl_dev_file_line();
    if (lkl_mm_vplock_line != 0)
        lkl_mm_vplock_line();
    if (lkl_net_icmp_line != 0)
        lkl_net_icmp_line();
}

/*
 * kva_alloc(bytes) (vmem_alloc on kernel_arena, 0x52a8b0) beyond the KVA the kernel already imported extends kernel_map, and pmap_growkernel then creates a page-table page for EVERY new 2 MiB of kernel
 * VA, permanently (kernel PT pages are never freed, and a later leaf mapping orphans them): console g19, a 3 GiB arena took 1803 pool pages (1536 PT pages + ~17 % PD/PDP/other growth) while the map guard
 * saw 3 (it looks at the tree AFTER kva_alloc).  Called by BOOT right before kva_alloc: refuse (ENOMEM, BOOT fails cleanly) when growing by `bytes` could leave the pool below the floor.  Conservative:
 * it cannot know whether the arena will be satisfied from already-imported KVA (a repeated session of the same size costs nothing), so after a large session on a boot a second one of the same size can
 * be refused while the pool is low; the refusal line says so.  0 = go ahead (also when the pool struct is unreadable: the guard is OFF, as everywhere else).
 */
int lkl_target_kva_precheck(unsigned long long bytes)
{
    struct ps5_ptpool p;
    ps5_u64 need;
    static ps5_u32 logged;

    if (bytes == 0)
        return 0;
    need = (bytes / LEAF_2M) * PS5_KVA_GROWTH_PERMILLE / 1000 + PS5_KVA_GROWTH_FIXED;
    if (ps5_ptpool_read(&p) != 0 || p.unsure) {
        __atomic_add_fetch(&st.guard_unreadable, 1, __ATOMIC_RELAXED);
        return -1;
    }
    if ((ps5_u64)p.free < need + PS5_PTPOOL_FLOOR) {
        __atomic_add_fetch(&st.refused, 1, __ATOMIC_RELAXED);
        if (__atomic_add_fetch(&logged, 1, __ATOMIC_RELAXED) <= PS5_PTPOOL_LOG_FIRST)
            lkl_printf("ps5: kva precheck refused: a %llu MiB kernel window grows kernel_map by ~%llu page-table pages, pool free %u floor %u%s (a window of an already-grown size costs nothing but cannot be told apart)\n",
                       bytes >> 20, need, p.free, (unsigned)PS5_PTPOOL_FLOOR, p.unsure ? " (partial count)" : "");
        return -1;
    }
    return 0;
}

int lkl_target_pt_check_kva(unsigned long long kva, unsigned long long bytes, int leaf)
{
    return ps5_ptpool_check(ps5_mm_raw_get()->kernel_pmap, kva, bytes, leaf) != 0 ? -1 : 0;
}

#ifdef LKL_SMP
int lkl_target_pt_claim_kva(unsigned long long kva, unsigned long long bytes, int leaf, unsigned *pages)
{
    *pages = ps5_pt_need(ps5_mm_raw_get()->kernel_pmap, kva, bytes, leaf);
    return ps5_ptpool_claim(*pages) != 0 ? -1 : 0;
}

void lkl_target_pt_drop_kva(unsigned pages)
{
    ps5_ptpool_drop(pages);
}
#endif

/* ---- the private PT reserve (ps5_ptpool.h) --------------------------------------------------------------------------------------------------------------- */

static struct {
    ps5_u32 installed;                     /* 1 while the record of PS5_PT_EXT_DOMAIN is ours */
#ifdef LKL_SMP
    ps5_u32 closing, pending;
#endif
    ps5_u64 nodes_va, pages_pa;
    ps5_u32 pages;
    struct ps5_ptres_stats st;
} X = { .st = { .min_free = 0xffffffffu } };

ps5_u64 ps5_ptres_want(ps5_u64 ram_bytes)
{
    ps5_u64 w = ram_bytes >> 6;

    if (w < PS5_PTRES_FLOOR_BYTES)
        w = PS5_PTRES_FLOOR_BYTES;
    if (w > PS5_PTRES_MAX_BYTES)
        w = PS5_PTRES_MAX_BYTES;
    return w & ~((ps5_u64)PS5_GROUP_BYTES - 1);
}

int ps5_ptres_plan(ps5_u64 pa, ps5_u64 bytes, struct ps5_ptres_plan *out)
{
    ps5_u64 n, nodes_bytes;

    if (out == 0 || (pa & (PS5_GROUP_BYTES - 1)) != 0 || bytes < PS5_PTRES_MIN_BYTES || pa + bytes < pa)
        return 22;
    n = (bytes - 4096) / (4096 + PS5_PT_NODE_BYTES);          /* nodes first, then the pages: n*0x30 rounded to 4 KiB + n*4096 <= bytes */
    nodes_bytes = (n * PS5_PT_NODE_BYTES + 4095) & ~4095ull;
    if (n == 0 || n > 0x7fffffffull || nodes_bytes + n * 4096 > bytes)
        return 22;
    out->res_pa = pa;
    out->res_bytes = bytes;
    out->nodes_pa = pa;
    out->pages_pa = pa + nodes_bytes;
    out->pages = (ps5_u32)n;
    return 0;
}

int ps5_ptpool_extend0(void)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    const ps5_u32 phys_off = (ps5_u32)ps5_fw(PS5_FW_KABI_OFFSET_VM_PAGE_PHYS_ADDR);
    ps5_u64 pool, bytes, nodes = 0, last, i;
    struct ps5_ptres_plan plan;
    void *m = 0;
    int err = 0;

    if (text == 0 || r->mtx_lock == 0 || r->dmap == 0)
        return 6;
    pool = text + PS5_RAW_PT_POOL;
    if (ld64(pool + PS5_PT_POOL_NODES_B) != 0) {                 /* installed by an earlier session of this boot: never twice */
        lkl_printf("ps5: ptpool: domain 0 already has a second array (%u pages)\n",
                   *(const volatile ps5_u32 *)(pool + PS5_PT_POOL_COUNT_B));
        return 0;
    }
    /* Kernel-owned (not the donor's): it outlives the session that installs it, because Sony's own processes
     * take pages from the shared LIFO list too and may still hold them when the guest is gone. */
    for (bytes = PS5_PT0_EXT_MAX_BYTES; bytes >= PS5_PTRES_MIN_BYTES && m == 0; bytes >>= 1)
        m = ps5_ki_page_block_alloc((unsigned long)(bytes >> 12), PS5_GROUP_BYTES);
    if (m == 0)
        return 12;
    bytes <<= 1;                                                 /* the loop halved once past the size that succeeded */
    err = ps5_ptres_plan(*(const volatile ps5_u64 *)((const char *)m + phys_off), bytes, &plan);
    if (err == 0) {
        nodes = (ps5_u64)(unsigned long)r->dmap(plan.nodes_pa);
        if (!PS5_KPTR_OK(nodes))
            err = 22;
    }
    if (err != 0) {
        ps5_ki_page_block_free(m, (unsigned long)(bytes >> 12));
        return err;
    }
    /* The chain is built before the record is touched: next pointers only, +0x2c = 0 (zero the page on demand), +0x2d = domain 0. */
    for (i = 0; i < plan.pages; i++) {
        volatile ps5_u64 *w = (volatile ps5_u64 *)(nodes + i * PS5_PT_NODE_BYTES);

        w[0] = i + 1 < plan.pages ? nodes + (i + 1) * PS5_PT_NODE_BYTES : 0;
        w[1] = w[2] = w[3] = w[4] = w[5] = 0;
        ((volatile unsigned char *)w)[pt_node_domain_off] = 0;
    }
    last = nodes + (ps5_u64)(plan.pages - 1) * PS5_PT_NODE_BYTES;
    r->mtx_lock((char *)(unsigned long)pool + PS5_PT_POOL_LOCK, 0, 0, 0);
    if (ld64(pool + PS5_PT_POOL_NODES_B) != 0 || *(const volatile ps5_u32 *)(pool + PS5_PT_POOL_COUNT_B) != 0) {
        err = 16;
    } else {
        /* The array is described first (the PA->node scans then know it), then its nodes go in front of the free list.
         * The quota is left alone: Sony's vm_map reservations stay bounded as before, the guest uses the extra pages. */
        *(volatile ps5_u64 *)(pool + PS5_PT_POOL_PA_B) = plan.pages_pa;
        *(volatile ps5_u32 *)(pool + PS5_PT_POOL_COUNT_B) = plan.pages;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *(volatile ps5_u64 *)(pool + PS5_PT_POOL_NODES_B) = nodes;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *(volatile ps5_u64 *)last = ld64(pool + PS5_PT_POOL_HEAD);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *(volatile ps5_u64 *)(pool + PS5_PT_POOL_HEAD) = nodes;
    }
    r->mtx_unlock((char *)(unsigned long)pool + PS5_PT_POOL_LOCK, 0, 0, 0);
    if (err != 0) {
        ps5_ki_page_block_free(m, (unsigned long)(bytes >> 12));
        return err;
    }
    lkl_printf("ps5: ptpool: domain 0 extended by %u page-table pages (%llx bytes at pa %llx), permanent for this boot\n",
               plan.pages, bytes, plan.res_pa);
    return 0;
}

static ps5_u64 ext_rec(void)
{
    return text + PS5_RAW_PT_POOL + (ps5_u64)PS5_PT_EXT_DOMAIN * PS5_PT_POOL_STRIDE;
}

int ps5_ptres_install(const struct ps5_ptres_plan *plan)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    ps5_u64 rec, nodes, i;
    volatile ps5_u64 *w;
    int err = 0;

    if (plan == 0 || plan->pages == 0)
        return 22;
    if (text == 0 || r->mtx_lock == 0 || r->dmap == 0)
        return 6;
    rec = ext_rec();
    if (__atomic_load_n(&X.installed, __ATOMIC_ACQUIRE))
        return 16;
    nodes = (ps5_u64)(unsigned long)r->dmap(plan->nodes_pa);
    if (!PS5_KPTR_OK(nodes))
        return 22;
    /* the node chain is built before the record is touched: next pointers only, +0x2c = 0 (zero the page on demand), +0x2d = the domain; the run's old content is irrelevant */
    for (i = 0; i < plan->pages; i++) {
        w = (volatile ps5_u64 *)(nodes + i * PS5_PT_NODE_BYTES);
        w[0] = i + 1 < plan->pages ? nodes + (i + 1) * PS5_PT_NODE_BYTES : 0;
        w[1] = w[2] = w[3] = w[4] = w[5] = 0;
        ((volatile unsigned char *)w)[pt_node_domain_off] = (unsigned char)PS5_PT_EXT_DOMAIN;
    }
    r->mtx_lock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
    if (ld64(rec + PS5_PT_POOL_HEAD) != 0 || ld64(rec + PS5_PT_POOL_NODES) != 0 || *(const volatile ps5_u32 *)(rec + PS5_PT_POOL_COUNT) != 0 ||
        (*(const volatile ps5_u32 *)(rec + PS5_PT_POOL_ENABLED) & 1) != 0) {
        err = 16;                                                /* not the empty record the console survey showed: leave it alone */
    } else {
        *(volatile ps5_u64 *)(rec + PS5_PT_POOL_NODES) = nodes;
        *(volatile ps5_u64 *)(rec + PS5_PT_POOL_PA) = plan->pages_pa;
        *(volatile ps5_u32 *)(rec + PS5_PT_POOL_COUNT) = plan->pages;
        *(volatile ps5_u32 *)(rec + PS5_PT_POOL_QUOTA) = plan->pages;
        *(volatile ps5_u32 *)(rec + PS5_PT_POOL_RESERVED) = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *(volatile ps5_u64 *)(rec + PS5_PT_POOL_HEAD) = nodes;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *(volatile ps5_u32 *)(rec + PS5_PT_POOL_ENABLED) = 1;     /* last: the PA->node scans now accept the record */
#ifdef LKL_SMP
        X.nodes_va = nodes;
        X.pages_pa = plan->pages_pa;
        X.pages = plan->pages;
        __atomic_store_n(&X.st.pages, plan->pages, __ATOMIC_RELAXED);
        __atomic_store_n(&X.st.last_free, plan->pages, __ATOMIC_RELAXED);
        __atomic_store_n(&X.st.min_free, plan->pages, __ATOMIC_RELAXED);
        __atomic_add_fetch(&X.st.installs, 1, __ATOMIC_RELAXED);
        X.closing = 0;
        __atomic_store_n(&X.installed, 1, __ATOMIC_RELEASE);
#endif
    }
    r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
    if (err == 0) {
#ifndef LKL_SMP
        X.nodes_va = nodes;
        X.pages_pa = plan->pages_pa;
        X.pages = plan->pages;
        X.st.pages = plan->pages;
        X.st.last_free = X.st.min_free = plan->pages;
        X.st.installs++;
        __atomic_store_n(&X.installed, 1, __ATOMIC_RELEASE);
#endif
        lkl_printf("ps5: ptres: %u page-table pages (%llx bytes at pa %llx) installed as the pool of domain %u\n", plan->pages, plan->res_bytes, plan->res_pa, PS5_PT_EXT_DOMAIN);
    }
    return err;
}

int ps5_ptres_active(void)
{
    return __atomic_load_n(&X.installed, __ATOMIC_ACQUIRE);
}
void ps5_ptres_exhausted(void)
{
    __atomic_add_fetch(&st.reserve_exhausted, 1, __ATOMIC_RELAXED);
}


#ifdef LKL_SMP
static int ptres_room(ps5_u32 need, int claim)
#else
int ps5_ptres_room(ps5_u32 need)
#endif
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    ps5_u64 rec, node, base, end;
    ps5_u32 n = 0, want = need + PS5_PTRES_SLACK;

    if (!ps5_ptres_active())
        return 0;
    rec = ext_rec();
#ifdef LKL_SMP
    r->mtx_lock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
    if (!ps5_ptres_active() || X.closing) {
        r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
        return 0;
    }
    want += __atomic_load_n(&X.pending, __ATOMIC_RELAXED);
#endif
    base = X.nodes_va;
    end = base + (ps5_u64)X.pages * PS5_PT_NODE_BYTES;
    __atomic_add_fetch(&X.st.room_checks, 1, __ATOMIC_RELAXED);
#ifndef LKL_SMP
    r->mtx_lock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
#endif
    node = ld64(rec + PS5_PT_POOL_HEAD);
    while (node != 0 && n < want) {
        if (node < base || node >= end || ((node - base) % PS5_PT_NODE_BYTES) != 0)
            break;                                              /* a foreign pointer: count what is certain */
        n++;
        node = ld64(node);
    }
#ifdef LKL_SMP
    if (n >= want && claim)
        __atomic_add_fetch(&X.pending, need, __ATOMIC_RELAXED);
#endif
    r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
    if (n >= want)
        return 1;
    /* A refusal saw fewer valid nodes than the requested headroom; retain
     * its low watermark even if pages return before the next stats sample. */
    ps5_u32 low = __atomic_load_n(&X.st.min_free, __ATOMIC_RELAXED);
    while (n < low && !__atomic_compare_exchange_n(&X.st.min_free, &low, n, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    __atomic_add_fetch(&X.st.room_refused, 1, __ATOMIC_RELAXED);
    return 0;
}

#ifdef LKL_SMP
int ps5_ptres_room(ps5_u32 need)
{
    return ptres_room(need, 0);
}

int ps5_ptres_claim(ps5_u32 need)
{
    return ptres_room(need, 1);
}

void ps5_ptres_drop(ps5_u32 need)
{
    if (need)
        __atomic_sub_fetch(&X.pending, need, __ATOMIC_RELEASE);
}

void ps5_ptres_close(void)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    char *lockp;

    if (!ps5_ptres_active())
        return;
    lockp = (char *)(unsigned long)ext_rec() + PS5_PT_POOL_LOCK;
    r->mtx_lock(lockp, 0, 0, 0);
    X.closing = 1;
    r->mtx_unlock(lockp, 0, 0, 0);
}
#endif

static ps5_u32 ext_walk(void)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
#ifdef LKL_SMP
    ps5_u64 rec = ext_rec(), node, base, end;
#else
    ps5_u64 rec = ext_rec(), node, base = X.nodes_va, end = base + (ps5_u64)X.pages * PS5_PT_NODE_BYTES;
#endif
    ps5_u32 n = 0;

    r->mtx_lock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
#ifdef LKL_SMP
    if (!ps5_ptres_active()) {
        r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
        return 0xffffffffu;
    }
    base = X.nodes_va;
    end = base + (ps5_u64)X.pages * PS5_PT_NODE_BYTES;
#endif
    node = ld64(rec + PS5_PT_POOL_HEAD);
    while (node != 0 && n < X.pages) {
        if (node < base || node >= end || ((node - base) % PS5_PT_NODE_BYTES) != 0)
            break;
        n++;
        node = ld64(node);
    }
    r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
    return n;
}

ps5_u32 ps5_ptres_free(void)
{
    ps5_u32 n;

    if (!ps5_ptres_active())
        return 0xffffffffu;
    n = ext_walk();
    __atomic_store_n(&X.st.last_free, n, __ATOMIC_RELAXED);
    ps5_u32 old = __atomic_load_n(&X.st.min_free, __ATOMIC_RELAXED);

    while (n < old && !__atomic_compare_exchange_n(&X.st.min_free, &old, n, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    return n;
}

int ps5_ptres_remove(void)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    ps5_u64 rec;
    ps5_u32 n;
    int err = 0;

    if (!ps5_ptres_active())
        return 0;
    rec = ext_rec();
    r->mtx_lock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
#ifdef LKL_SMP
    if (!ps5_ptres_active()) {
        r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
        return 0;
    }
#endif
    {   /* every page back on the list (and nothing else on it): then the record can be emptied under the same mutex hold */
        ps5_u64 node = ld64(rec + PS5_PT_POOL_HEAD), base = X.nodes_va, end = base + (ps5_u64)X.pages * PS5_PT_NODE_BYTES;

        n = 0;
        while (node != 0 && n <= X.pages) {
            if (node < base || node >= end || ((node - base) % PS5_PT_NODE_BYTES) != 0)
                break;
            n++;
            node = ld64(node);
        }
#ifdef LKL_SMP
        if (n != X.pages || node != 0 || __atomic_load_n(&X.pending, __ATOMIC_ACQUIRE) != 0) {
#else
        if (n != X.pages || node != 0) {
#endif
            err = 16;
        } else {
            *(volatile ps5_u32 *)(rec + PS5_PT_POOL_ENABLED) = 0;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            *(volatile ps5_u64 *)(rec + PS5_PT_POOL_HEAD) = 0;
            *(volatile ps5_u64 *)(rec + PS5_PT_POOL_NODES) = 0;
            *(volatile ps5_u64 *)(rec + PS5_PT_POOL_PA) = 0;
            *(volatile ps5_u32 *)(rec + PS5_PT_POOL_COUNT) = 0;
            *(volatile ps5_u32 *)(rec + PS5_PT_POOL_QUOTA) = 0;
            *(volatile ps5_u32 *)(rec + PS5_PT_POOL_RESERVED) = 0;
#ifdef LKL_SMP
            __atomic_store_n(&X.st.pages, 0, __ATOMIC_RELAXED);
            X.pages = 0;
            X.nodes_va = X.pages_pa = 0;
            __atomic_store_n(&X.installed, 0, __ATOMIC_RELEASE);
#endif
        }
    }
    r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
    if (err != 0) {
#ifdef LKL_SMP
        __atomic_add_fetch(&X.st.remove_busy, 1, __ATOMIC_RELAXED);
#else
        X.st.remove_busy++;
#endif
        return err;
    }
#ifdef LKL_SMP
    lkl_printf("ps5: ptres: the pool of domain %u is empty again (%u pages returned)\n", PS5_PT_EXT_DOMAIN, n);
    __atomic_add_fetch(&X.st.removes, 1, __ATOMIC_RELAXED);
#else
    lkl_printf("ps5: ptres: the pool of domain %u is empty again (%u pages returned)\n", PS5_PT_EXT_DOMAIN, X.pages);
    X.st.removes++;
    X.st.pages = 0;
    X.pages = 0;
    X.nodes_va = X.pages_pa = 0;
    __atomic_store_n(&X.installed, 0, __ATOMIC_RELEASE);
#endif
    return 0;
}

/* ---- table pages for page tables that WE own (ps5_ownpt.c) ------------------------------------------------------------------------------------------------- */

/* The node of reserve page `pa`, or 0 (no reserve, outside it, not 4 KiB aligned).  X is stable while any page is out: ps5_ptres_remove refuses until every page is back. */
static volatile ps5_u64 *res_node(ps5_u64 pa)
{
    ps5_u64 idx;

    if (!__atomic_load_n(&X.installed, __ATOMIC_ACQUIRE) || pa < X.pages_pa || ((pa - X.pages_pa) & 4095ull) != 0)
        return 0;
    idx = (pa - X.pages_pa) >> 12;
    if (idx >= X.pages)
        return 0;
    return (volatile ps5_u64 *)(X.nodes_va + idx * PS5_PT_NODE_BYTES);
}

volatile ps5_u64 *ps5_ptres_page_count(ps5_u64 pa)
{
    volatile ps5_u64 *n = res_node(pa);

    return n != 0 ? &n[1] : 0;
}

int ps5_ptres_page_owned(ps5_u64 pa)
{
    volatile ps5_u64 *n = res_node(pa);

    return n != 0 && __atomic_load_n(&n[2], __ATOMIC_ACQUIRE) == PS5_PTRES_OWN_TAG && __atomic_load_n(&n[0], __ATOMIC_ACQUIRE) == PS5_PTRES_OWN_LINK;
}

int ps5_ptres_page_get(ps5_u64 *pa)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    ps5_u64 rec, node, base, end, idx, p;
    volatile ps5_u64 *w, *page;
    unsigned i;

    if (!ps5_ptres_active())
        return 12;
    rec = ext_rec();
    r->mtx_lock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
#ifdef LKL_SMP
    if (!ps5_ptres_active() || X.closing) {
        r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
        return 12;
    }
#endif
    base = X.nodes_va;
    end = base + (ps5_u64)X.pages * PS5_PT_NODE_BYTES;
    node = ld64(rec + PS5_PT_POOL_HEAD);
    if (node == 0 || node < base || node >= end || ((node - base) % PS5_PT_NODE_BYTES) != 0) {
        r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
        return 12;
    }
    *(volatile ps5_u64 *)(rec + PS5_PT_POOL_HEAD) = ld64(node);
    r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
    idx = (node - base) / PS5_PT_NODE_BYTES;
    p = X.pages_pa + idx * 4096ull;
    w = (volatile ps5_u64 *)node;
    w[0] = PS5_PTRES_OWN_LINK;                                  /* not a node pointer: Sony's own free of this page would overwrite it with the list link, which is how ps5_ptres_page_owned sees that Sony took it back */
    w[1] = 0;
    __atomic_store_n(&w[2], PS5_PTRES_OWN_TAG, __ATOMIC_RELEASE);
    page = (volatile ps5_u64 *)r->dmap(p);
    for (i = 0; i < 512; i++)
        page[i] = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *pa = p;
    return 0;
}

void ps5_ptres_page_put(ps5_u64 pa)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *w = res_node(pa);
    ps5_u64 rec;

    if (w == 0 || !ps5_ptres_page_owned(pa))                    /* not ours any more (Sony freed it itself, or a second put): relinking it would duplicate it on the free list */
        return;
    w[1] = w[2] = w[3] = w[4] = w[5] = 0;                       /* the state the install gave every node: +0x2c = 0 (the allocator clears the page on demand), then the domain byte */
    ((volatile unsigned char *)w)[pt_node_domain_off] = (unsigned char)PS5_PT_EXT_DOMAIN;
    rec = ext_rec();
    r->mtx_lock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
    w[0] = ld64(rec + PS5_PT_POOL_HEAD);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *(volatile ps5_u64 *)(rec + PS5_PT_POOL_HEAD) = (ps5_u64)(unsigned long)w;
    r->mtx_unlock((char *)(unsigned long)rec + PS5_PT_POOL_LOCK, 0, 0, 0);
}

void ps5_ptres_stats_get(struct ps5_ptres_stats *out)
{
#ifdef LKL_SMP
    const ps5_u32 *src = (const ps5_u32 *)&X.st;
    ps5_u32 *dst = (ps5_u32 *)out;
    unsigned i;

    for (i = 0; i < sizeof(*out) / sizeof(*dst); i++)
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
#else
    *out = X.st;
#endif
}

static ps5_u32 X_pages(void)
{
#ifdef LKL_SMP
    return __atomic_load_n(&X.st.pages, __ATOMIC_RELAXED);
#else
    return X.pages;
#endif
}
