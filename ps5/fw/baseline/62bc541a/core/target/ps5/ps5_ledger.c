/*
 * ps5_ledger.c - the PS5 boot ledger (default off: -DLKL_BOOT_LEDGER=1, LKL_TARGET_BOOT_LEDGER in core/include/lkl_target.h; docs/PS5_FIRST_CORE_RUN.md "wedges in the first moments of guest execution").
 *
 * Why: four console wedges (g0, R2, m3br, J2) took the whole console down within the first ~0.5 s of the guest running, before the compositor's first ring read (1 s period, first read 511 ms after
 * `guest booted`), and nothing in kernel memory survives a console restart.  So the only evidence that can exist is what reaches the host log (the 9530 stream) before the console dies: this file
 * makes the core produce, from the first guest tick on, a few short ring lines every 50 ms for 3 s carrying CUMULATIVE counters of everything the first moments can do to the host (block I/O, host
 * sockets/NIC, Linux syscalls and faults, the user-page projector, the page-table pool, the GPU device); the host computes the deltas.  The compositor must drain the ring at 50 ms during that window.
 *
 * Context rules: the hook is the guest's tick programming (host_timer.c host_op_timer_set_oneshot, the same path as the 15 s `ps5: stats` line: never a fault, fork or mm path), it takes no lock and
 * reads no kernel memory: every number is a relaxed load of a counter another path already maintains (lkl_dev_stats, lkl_net_stats, lkl_vec_stats_get, lkl_mm_stats, ps5_ptpool_stats_get,
 * lkl_dev_gpu_stats).  A tickless idle guest emits nothing.  At most one caller per period wins (CAS); the window is 3 s from the FIRST tick programming of this module load (a soft re-init rewrites
 * the data, so a new session gets a new window); at most 61 ticks x 5 lines (the GPU lines only once the device saw a request or a connect).  Every line is under 199 characters even with 64-bit
 * counters (host_log.c's buffer is 200 bytes).
 */
#include "lkl_host.h"
#include "lkl_target.h"

#if LKL_TARGET_BOOT_LEDGER

#include "lkl_dev.h"
#include "lkl_net.h"
#include "lkl_vec.h"
#include "lkl_mm.h"
#include "lkl_bridge_abi.h"
#include "ps5_ptpool.h"

#define LED_PERIOD_NS 50000000ull
#define LED_WINDOW_NS 3000000000ull
#define LED_DONE      (~0ull)
#define LU(x) ((unsigned long long)(x))

static lkl_u64 led_t0;          /* first tick programming (0: none yet) */
static lkl_u64 led_next;        /* next due time; LED_DONE after the window */
static lkl_u32 led_ticks;
#ifdef LKL_SMP
static lkl_u32 led_busy;
#endif

static void ledger_lines(lkl_u64 ms)
{
    struct lkl_dev_stats ds;
    struct lkl_net_stats ns;
    struct lkl_vec_stats vs;
    struct lkl_mm_stats ms_;
    struct ps5_ptpool_stats ps;
    struct lkl_gpu_stats gs;

    lkl_dev_stats(&ds);
    lkl_net_stats(&ns);
    lkl_vec_stats_get(&vs);
    lkl_mm_stats(&ms_);
    ps5_ptpool_stats_get(&ps);
    lkl_dev_gpu_stats(&gs);
    lkl_printf("ps5: ledger +%llums blk r=%llu/%lluK w=%llu/%lluK f=%llu e=%llu\n", LU(ms), LU(ds.blk_read_ops), LU(ds.blk_read_bytes >> 10), LU(ds.blk_write_ops),
               LU(ds.blk_write_bytes >> 10), LU(ds.blk_flush_ops), LU(ds.blk_errors));
    lkl_printf("ps5: ledger +%llums net tx=%llu sk=%u cr=%llu er=%llu | sys=%llu flt=%llu\n", LU(ms), LU(ds.net_tx_packets), (unsigned)ns.sockets_live, LU(ns.created), LU(ns.errors),
               LU(vs.syscalls), LU(vs.page_faults));
    lkl_printf("ps5: ledger +%llums mm at=%llu rw=%llu sh=%llu er=%llu | pt fr=%u mn=%u rf=%u\n", LU(ms), LU(ms_.attached), LU(ms_.map_rw), LU(ms_.map_shortage), LU(ms_.errors),
               (unsigned)ps.last_free, (unsigned)ps.min_free, (unsigned)ps.refused);
    if (gs.requests != 0 || gs.connects != 0) {
        lkl_printf("ps5: ledger +%llums gpu rq=%llu er=%llu cn=%llu cx=%llu\n", LU(ms), LU(gs.requests), LU(gs.resp_err), LU(gs.connects), LU(gs.ctx_created));
        lkl_printf("ps5: ledger +%llums gpu bl=%llu be=%llu io=%llu sf=%llu\n", LU(ms), LU(gs.blobs_created), LU(gs.blob_errors), LU(gs.io_errors), LU(gs.sc_frames));
    }
}

#ifdef LKL_SMP
static void ledger_tick(unsigned long long now)
#else
void lkl_target_boot_ledger(unsigned long long now)
#endif
{
    lkl_u64 t0 = __atomic_load_n(&led_t0, __ATOMIC_RELAXED), next;

    if (t0 == 0) {
        lkl_u64 zero = 0;

        if (!__atomic_compare_exchange_n(&led_t0, &zero, now ? now : 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return;
        t0 = now ? now : 1;
        lkl_printf("ps5: ledger start period=%llums window=%llums\n", LU(LED_PERIOD_NS / 1000000ull), LU(LED_WINDOW_NS / 1000000ull));
        __atomic_store_n(&led_next, 1, __ATOMIC_SEQ_CST);                          /* due now */
    }
    next = __atomic_load_n(&led_next, __ATOMIC_RELAXED);
    if (next == 0 || next == LED_DONE || now < next)
        return;
    if (now - t0 >= LED_WINDOW_NS) {
        if (__atomic_compare_exchange_n(&led_next, &next, LED_DONE, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            lkl_printf("ps5: ledger end ticks=%u\n", (unsigned)__atomic_load_n(&led_ticks, __ATOMIC_RELAXED));
        return;
    }
    if (!__atomic_compare_exchange_n(&led_next, &next, now + LED_PERIOD_NS, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        return;
    __atomic_add_fetch(&led_ticks, 1, __ATOMIC_RELAXED);
    ledger_lines((now - t0) / 1000000ull);
}

#ifdef LKL_SMP
void lkl_target_boot_ledger(unsigned long long now)
{
    /* A preempted writer may outlast the period; keep each group intact. */
    if (__atomic_exchange_n(&led_busy, 1, __ATOMIC_ACQUIRE))
        return;
    ledger_tick(now);
    __atomic_store_n(&led_busy, 0, __ATOMIC_RELEASE);
}
#endif

#endif
