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
#include "pgown.h"
#include "lkl_mm_counter.h"
#include "lkl_host.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) u64a;

static ps5_u64 text;
ps5_u64 ps5_pt_pool_raw, ps5_pt_pool_stride, ps5_pt_node_bytes;
ps5_u32 ps5_pt_pool_lock, ps5_pt_pool_head, ps5_pt_pool_nodes, ps5_pt_pool_nodes_b, ps5_pt_pool_count;
ps5_u32 ps5_pt_ext_domain, ps5_pmap_domain, ps5_pt_pool_enabled, ps5_pt_pool_quota, ps5_pt_pool_reserved, ps5_pt_pool_pa;
static ps5_u32 pt_node_domain_off;
static ps5_u32 X_pages(void);
static struct ps5_ptpool_stats st = { .min_free = 0xffffffffu };
static struct ptpool_walk_slot {
    ps5_u32 walks;
    char pad[64];
} __attribute__((aligned(64))) walk_slots[LKL_MM_COUNTER_CPUS + 1];
#define POOL_ADD(f, n) do { unsigned cpu_ = lkl_mm_counter_slot(); \
    lkl_mm_counter_add32(&walk_slots[cpu_].f, cpu_, (n)); } while (0)
static void ptpool_totals(struct ps5_ptpool_stats *out)
{
    out->walks = 0;
    for (unsigned cpu = 0; cpu <= LKL_MM_COUNTER_CPUS; cpu++)
        out->walks += __atomic_load_n(&walk_slots[cpu].walks, __ATOMIC_RELAXED);
}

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

static int pool_walk(struct ps5_ptpool *out, int locked)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    ps5_u64 pool, base, node, end, base_b, end_b = 0;
    ps5_u32 cap, cap_b = 0, n = 0;

    out->capacity = out->free = out->unsure = 0;
    if (text == 0 || (locked && r->mtx_lock == 0))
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
    if (locked)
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
    if (locked)
        r->mtx_unlock((char *)(unsigned long)pool + PS5_PT_POOL_LOCK, 0, 0, 0);
    out->free = n;
    if (!locked && out->unsure)
        return 0;                                                /* a racing walk that met a stray pointer is a lower bound at best: the gauges keep their last good value */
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

int ps5_ptpool_read(struct ps5_ptpool *out)
{
    return pool_walk(out, 1);
}

/* The once-a-second gauge refresh (ps5_trail.c, the watchdog's carrier): the same walk WITHOUT the pool's mutex (the carrier never blocks: a held mutex is what it is there to notice).  It only feeds the pool gauges;
 * nothing reads its result to refuse anything. */
void ps5_ptpool_refresh(void)
{
    struct ps5_ptpool p;

    (void)pool_walk(&p, 0);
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
    if (ps5_ptres_active())
        lkl_printf("ps5: ptpool: free=%u at %s, reserve free=%u of %u\n", p.free, where, ps5_ptres_free(), X_pages());
    else
        lkl_printf("ps5: ptpool: free=%u at %s\n", p.free, where);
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

/* The periodic `ps5: stats` ring line (host_timer.c, every LKL_TARGET_STATS_PERIOD_NS): counters only, no lock, no kernel memory read (the pool numbers are the trail carrier's last once-a-second refresh, ps5_ptpool_refresh). */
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
        lkl_printf("ps5: stats: ptpool last_free=%u min_free=%u walks=%u reserve_eagain=%u\n", p.last_free, p.min_free, p.walks, p.reserve_exhausted);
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

/* ---- the private PT reserve (ps5_ptpool.h) --------------------------------------------------------------------------------------------------------------- */

static struct {
    ps5_u32 installed;                     /* 1 while the record of PS5_PT_EXT_DOMAIN is ours */
#ifdef LKL_SMP
    ps5_u32 closing, pending;
#endif
    ps5_u64 nodes_va, nodes_pa, pages_pa;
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
        X.nodes_pa = plan->nodes_pa;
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
        X.nodes_pa = plan->nodes_pa;
        X.pages_pa = plan->pages_pa;
        X.pages = plan->pages;
        X.st.pages = plan->pages;
        X.st.last_free = X.st.min_free = plan->pages;
        X.st.installs++;
        __atomic_store_n(&X.installed, 1, __ATOMIC_RELEASE);
#endif
        lkl_pgown_claim("ptres-meta", plan->nodes_pa, plan->pages_pa - plan->nodes_pa, PGO_FREE, PGO_META, 0, PGO_HERE);
        lkl_pgown_claim("ptres-pages", plan->pages_pa, (ps5_u64)plan->pages * 4096ull, PGO_FREE, PGO_RESERVE, 0, PGO_HERE);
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
    ps5_u64 rec, sv_nodes = 0, sv_pages = 0, sv_n = 0;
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
            sv_nodes = X.nodes_pa;
            sv_pages = X.pages_pa;
            sv_n = X.pages;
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
    if (err == 0) {
        lkl_pgown_release("ptres-pages", sv_pages, sv_n * 4096ull, PGO_RESERVE, PGO_FREE, 0, PGO_HERE);
        lkl_pgown_release("ptres-meta", sv_nodes, sv_pages - sv_nodes, PGO_META, PGO_FREE, 0, PGO_HERE);
    }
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
    lkl_pgown_claim("ptres-get", p, 4096ull, PGO_RESERVE, PGO_PT, 0, PGO_HERE);
    return 0;
}

void ps5_ptres_page_put(ps5_u64 pa)
{
    const struct ps5_mm_raw *r = ps5_mm_raw_get();
    volatile ps5_u64 *w = res_node(pa);
    ps5_u64 rec;

    if (w == 0 || !ps5_ptres_page_owned(pa)) {                  /* not ours any more (Sony freed it itself, or a second put): relinking it would duplicate it on the free list */
        lkl_pgown_release("ptres-put-foreign", pa, 4096ull, PGO_PT, PGO_RESERVE, 0, PGO_HERE);
        return;
    }
    lkl_pgown_release("ptres-put", pa, 4096ull, PGO_PT, PGO_RESERVE, 0, PGO_HERE);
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
