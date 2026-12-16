/*
 * ps5_lease_stats.c - the periodic `ps5: lease:` ring lines: where the guest's ONE CPU lease goes (plan: the desktop's loadavg 12 / cpu pressure 65 % on a single-lease kernel).
 *
 * Linux in LKL is one CPU with one lease (kernel/arch/lkl/kernel/vcpu.c); every syscall, fault and interrupt of the guest takes it.  The kernel counts the lease always (cpu_acct.h:
 * holds and held TSC cycles per kind, waiters, wait cycles), the native fault service (EXT_USER fault profile: lease cycles, projection cycles) and the irq / softirq cycles.  This file
 * prints the raw counters from the core's periodic stats hook (host_timer.c -> lkl_target_stats_line -> here), so the live compositor log carries a time series with no controller call:
 * differences of two lines over the log timestamps of the lines are the rates; the `tsc` difference over that time gives the cycle frequency.  Counters only; lock-free reads of the kernel's statics, only while RUNNING.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "snap_kernel_internal.h"
#include "lease_internal.h"
#include "ps5_kmirror.h"
#include "lkl_mm.h"
#include "window.h"
#include "ps5_ad_shmmap.h"
#if LKL_MM_DIAG
#include "lkl_bridge.h"
#endif
#include <uapi/asm/lkl_control_acct.h>

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern void lkl_mm_stats(struct lkl_mm_stats *out) __attribute__((weak));       /* absent in the staged bring-up image */
extern int lkl_ext_user_cpu_acct_snapshot(struct k_cpu_acct *out);
extern int lkl_ext_user_fault_profile_snapshot(struct k_fault_profile_ext *out);
extern int lkl_cpu_acct_irqs_snapshot(struct k_irq_timer *out);
extern int lkl_cpu_acct_holdhist_snapshot(struct k_holdhist *out);
extern void lkl_win_stats_get(struct lkl_win_stats *out) __attribute__((weak));
extern void ps5_ad_shmmap_stats(struct ps5_shmmap_stats *out) __attribute__((weak));

#define LU(x) ((unsigned long long)(x))

#if LKL_MM_DIAG
static void lease_bridge_window_diag(void)
{
    static unsigned char first_printed[LKL_WIN_REFUSE_REASONS][2];
    struct lkl_win_refuse_diag d;
    struct lkl_bridge_recv_diag recv;
    struct lkl_bridge_conn_diag conn;
    struct lkl_bridge_stats bs;
    unsigned i, j;

    lkl_win_refuse_diag_snapshot(&d);
    lkl_bridge_recv_diag_snapshot(&recv);
    lkl_bridge_stats_get(&bs);
    lkl_printf("ps5: bridge diag calls=%llu recv_calls=%llu msgs=%llu fds=%llu shm=%llu inert=%llu relay=%llu reject=%llu rights_in=%llu rights_inert=%llu relay_opened=%llu recv_bytes=%llu\n",
               LU(bs.calls), LU(recv.calls), LU(recv.messages), LU(recv.fds), LU(recv.shm), LU(recv.inert),
               LU(recv.relay), LU(recv.rejected), LU(bs.rights_in), LU(bs.rights_inert), LU(bs.relays_opened), LU(bs.bytes_from_server));
    for (i = 0; i < LKL_BRIDGE_DIAG_CONNS; i++) {
        lkl_bridge_conn_diag_snapshot(i, &conn);
        if (!conn.live || (conn.recv.fds == 0 && conn.recv.messages < 1000))
            continue;
        lkl_printf("ps5: bridge conn=%u gen=%u ep=%u recv=%llu msgs=%llu fds=%llu shm=%llu inert=%llu relay=%llu reject=%llu\n",
                   i, conn.gen, conn.ep, LU(conn.recv.calls), LU(conn.recv.messages), LU(conn.recv.fds),
                   LU(conn.recv.shm), LU(conn.recv.inert), LU(conn.recv.relay), LU(conn.recv.rejected));
    }
    for (i = 0; i < LKL_WIN_REFUSE_REASONS; i++) {
        if (d.reasons[i] == 0)
            continue;
        lkl_printf("ps5: win refuse reason=%u count=%llu\n", i, LU(d.reasons[i]));
        for (j = 0; j < 2; j++) {
            struct lkl_win_refuse_sample *s = &d.first[i][j];

            if (s->caller != 0 && !first_printed[i][j]) {
                lkl_printf("ps5: win refuse first reason=%u caller=%p fd=%d errno=%d\n",
                           i, (void *)s->caller, s->fd, s->err);
                first_printed[i][j] = 1;
            }
        }
    }
    for (i = 0; i < LKL_WIN_REFUSE_CALLERS; i++)
        if (d.callers[i].caller != 0)
            lkl_printf("ps5: win refuse caller=%p count=%llu\n", (void *)d.callers[i].caller, LU(d.callers[i].count));
    if (d.caller_overflow != 0)
        lkl_printf("ps5: win refuse caller_overflow=%llu\n", LU(d.caller_overflow));
}
#endif

extern int lkl_cpu_acct_longholds_snapshot(struct k_longholds *out);

#ifdef LKL_SMP
extern void lkl_target_spin_wait_stats(unsigned long long *, unsigned long long *, unsigned long long *);
extern lkl_u64 lkl_core_lease_watchdog_trips(void);
extern lkl_u64 lkl_thread_borrowed_schedule_refusals(void);
extern int lkl_thread_borrowed_schedule_site(unsigned int cpu, unsigned int recent,
                                              unsigned long *site, lkl_u64 *count,
                                              int *pid, unsigned long *state);
extern unsigned long long lkl_target_spin_wait_cycles(void);
extern void lkl_cpu_wait_kind_snapshot(lkl_u64 n[2], lkl_u64 tsc[2]);
extern int lkl_cpu_get(void);
extern unsigned lkl_host_control_acct_snapshot(lkl_u64 totals[5], lkl_u64 (*sites)[LKL_CONTROL_ACCT_SITE_COLS], unsigned max);
extern void lkl_sched_load_snapshot(lkl_s64 *running, lkl_s64 *uninterruptible, lkl_u64 *parked);

/* The shared control task's reservation (kernel external_files.inc) and the terms of the load average: who still queues for control and for how long, and
 * whether nr_uninterruptible follows the real D-state sleepers. Sites are relative to lkl_cpu_get (0: the overflow slot). */
static void lease_control_stats(void)
{
    lkl_u64 t[5], s[LKL_CONTROL_ACCT_MAX_SITES][LKL_CONTROL_ACCT_SITE_COLS], parked;
    lkl_s64 running, unint;
    unsigned i, n = lkl_host_control_acct_snapshot(t, s, LKL_CONTROL_ACCT_MAX_SITES);

    lkl_printf("ps5: lease: control locks=%llu contended=%llu wait_tsc=%llu wait_max_tsc=%llu exit_borrows=%llu\n",
               LU(t[0]), LU(t[1]), LU(t[2]), LU(t[3]), LU(t[4]));
    for (i = 0; i < n; i++) {
        if (s[i][1] == 0 && s[i][4] == 0)
            continue;
        lkl_printf("ps5: lease: control site=%llx holds=%llu hold_tsc=%llu hold_max_tsc=%llu\n",
                   LU(s[i][0] != 0 ? s[i][0] - (lkl_u64)(unsigned long)&lkl_cpu_get : 0), LU(s[i][1]), LU(s[i][2]), LU(s[i][3]));
        lkl_printf("ps5: lease: control wait_site=%llx waits=%llu wait_tsc=%llu wait_max_tsc=%llu\n",
                   LU(s[i][0] != 0 ? s[i][0] - (lkl_u64)(unsigned long)&lkl_cpu_get : 0), LU(s[i][4]), LU(s[i][5]), LU(s[i][6]));
        lkl_printf("ps5: lease: control phase_site=%llx acquire_tsc=%llu acquire_max_tsc=%llu body_max_tsc=%llu\n",
                   LU(s[i][0] != 0 ? s[i][0] - (lkl_u64)(unsigned long)&lkl_cpu_get : 0),
                   LU(s[i][7]), LU(s[i][8]), LU(s[i][9]));
    }
    lkl_sched_load_snapshot(&running, &unint, &parked);
    lkl_printf("ps5: lease: load running=%lld uninterruptible=%lld parked=%llu\n", (long long)running, (long long)unint, LU(parked));
}

static void lease_token_stats(void)
{
    struct lkl_snap_lease_cpu_acct acct;
    unsigned long long spin, unsafe, max;
    unsigned cpu, ncpus = lkl_ncpus();

    lkl_target_spin_wait_stats(&spin, &unsafe, &max);
    lkl_printf("ps5: lease: native spin waits=%llu unsafe=%llu max_tsc=%llu\n", spin, unsafe, max);
    lkl_printf("ps5: lease: native spin total_tsc=%llu\n", lkl_target_spin_wait_cycles());
    lkl_printf("ps5: lease: watchdog_trips=%llu borrowed_schedule_refusals=%llu\n",
               LU(lkl_core_lease_watchdog_trips()), LU(lkl_thread_borrowed_schedule_refusals()));
    {
        lkl_u64 n[2], tsc[2];

        lkl_cpu_wait_kind_snapshot(n, tsc);
        lkl_printf("ps5: lease: wait-kind any=%llu/%llu targeted=%llu/%llu (waited gets/cycles)\n",
                   LU(n[0]), LU(tsc[0]), LU(n[1]), LU(tsc[1]));
    }
    lease_control_stats();
    for (cpu = 0; cpu < ncpus; cpu++) {
        struct k_peek p = { 0 };

        if (!lkl_cpu_token_acct_snapshot(cpu, &acct)) {
            lkl_printf("ps5: lease: cpu=%u gets=%llu holds=%llu held_tsc=%llu waits=%llu wait_tsc=%llu\n",
                       cpu, LU(acct.gets), LU(acct.holds), LU(acct.held_tsc), LU(acct.waits), LU(acct.wait_tsc));
            lkl_printf("ps5: lease: cpu=%u rq_switches=%llu rq_tsc=%llu rq_max_tsc=%llu\n",
                       cpu, LU(acct.rq_switch_count), LU(acct.rq_switch_tsc), LU(acct.rq_switch_max_tsc));
        }
        if (lkl_cpu_lease_peek_cpu((int)cpu, &p)) {
            lkl_printf("ps5: lease: cpu=%u peek_fail\n", cpu);
        } else {
            lkl_printf("ps5: lease: cpu=%u owner=%llx st=%d held_ms=%llu pid=%d handoffs=%llu sleepers=%llu irq=%x\n",
                       cpu, LU(p.owner), lkl_host_thread_runstate((void *)(unsigned long)p.owner), LU(p.held_ms),
                       (int)p.cur_pid, LU(p.handoffs), LU(p.sleepers), p.irq_flags);
            if (p.owner) {
                lkl_printf("ps5: lease2: cpu=%u pid=%d hint=%llx pc=%llx caller=%llx base=%llx state=%u comm=%s\n",
                           cpu, (int)p.cur_pid, LU(p.hold_hint), LU(p.pc), LU(p.caller_pc),
                           LU(lkl_blob_header.relocated_base), p.cur_state, p.cur_comm);
                lkl_printf("ps5: lease2: cpu=%u hostop_ph=%llu hostop_ip=%llx hostop_ms=%llu\n",
                           cpu, LU(p.hostop_ph), LU(p.hostop_ip), LU(p.hostop_ms));
            }
        }
        {
            lkl_u64 free_cur, free_max, free_rep, irq_max;

            if (!lkl_lease_free_watch_get(cpu, &free_cur, &free_max, &free_rep, &irq_max))
                lkl_printf("ps5: lease: cpu=%u irq_pend_ms=%llu irq_events=%llx irq_carrier=%llx irq_pend_max_ms=%llu free_sleepers_ms=%llu free_sleepers_max_ms=%llu free_reports=%llu host_irq_pending=%llu\n",
                           cpu, LU(p.irq_pend_ms), LU(p.irq_events), LU(p.irq_carrier), LU(irq_max), LU(free_cur), LU(free_max), LU(free_rep), LU(lkl_host_irq_pending()));
        }
        for (unsigned recent = 0; recent < 4; recent++) {
            unsigned long site, state;
            lkl_u64 count;
            int pid;

            if (lkl_thread_borrowed_schedule_site(cpu, recent, &site, &count, &pid, &state))
                lkl_printf("ps5: lease: refused cpu=%u recent=%u site=%llx count=%llu pid=%d state=%lx\n",
                           cpu, recent, LU(site - (unsigned long)&lkl_cpu_get), LU(count), pid, state);
        }
    }
}
#endif

static void lh_comm(char *out, const char *comm)
{
    lkl_u32 i;

    for (i = 0; i < 15 && comm[i] != 0; i++)
        out[i] = (comm[i] > ' ' && comm[i] < 127) ? comm[i] : '_';           /* a space would break the line's fields */
    out[i] = 0;
}

static unsigned long long lease_tsc(void)
{
    unsigned int aux;

    return __builtin_ia32_rdtscp(&aux);          /* a local CPU instruction, no kernel interface */
}

void ps5_lease_stats_line(void)
{
    static struct k_cpu_acct k;
    static struct k_fault_profile_ext fp;
    static struct k_irq_timer ir;
    static lkl_u32 busy;
    lkl_u64 irq_n = 0, irq_c = 0, sirq_n = 0, sirq_c = 0;
    lkl_u32 i;
    const lkl_u64 tsc = lease_tsc();

    if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
        return;                                         /* a stopped kernel is never entered */
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE))
        return;
#ifdef LKL_SMP
    lease_token_stats();
#endif
    lkl_zero(&k, sizeof(k));
    if (lkl_ext_user_cpu_acct_snapshot(&k) == 0) {
        lkl_printf("ps5: lease: tsc=%llu gets=%llu waits=%llu wait=%llu maxw=%llu\n", LU(tsc), LU(k.gets), LU(k.waits), LU(k.wait_tsc), LU(k.max_waiters));
        /* lkl_printf formats into a 200 byte buffer (host_log.c): every line below stays under 199 characters with 16-digit cycle counters, one lkl_printf per line (a fragment would be its own record) */
        lkl_printf("ps5: lease: held n/cyc sys=%llu/%llu fault=%llu/%llu ext=%llu/%llu\n", LU(k.holds[0]), LU(k.held_tsc[0]), LU(k.holds[1]), LU(k.held_tsc[1]), LU(k.holds[2]), LU(k.held_tsc[2]));
        lkl_printf("ps5: lease: held2 n/cyc irq=%llu/%llu kth=%llu/%llu idle=%llu/%llu\n", LU(k.holds[3]), LU(k.held_tsc[3]), LU(k.holds[4]), LU(k.held_tsc[4]), LU(k.holds[5]), LU(k.held_tsc[5]));
        lkl_printf("ps5: lease: waiters 0=%llu 1=%llu 2=%llu 3-4=%llu 5-8=%llu 9-16=%llu 17-32=%llu 33+=%llu\n", LU(k.waiters_hist[0]), LU(k.waiters_hist[1]), LU(k.waiters_hist[2]),
                   LU(k.waiters_hist[3]), LU(k.waiters_hist[4]), LU(k.waiters_hist[5]), LU(k.waiters_hist[6]), LU(k.waiters_hist[7]));
        lkl_printf("ps5: lease: phases exec=%llu/%llu image=%llu/%llu exit=%llu/%llu mmteardown=%llu/%llu\n", LU(k.exec_replace_count), LU(k.exec_replace_tsc), LU(k.exec_image_count),
                   LU(k.exec_image_tsc), LU(k.exit_count), LU(k.exit_tsc), LU(k.mm_teardown_count), LU(k.mm_teardown_tsc));
    }
    lkl_zero(&fp, sizeof(fp));
    if (lkl_ext_user_fault_profile_snapshot(&fp) == 0)
    {
        lkl_printf("ps5: lease: fault calls=%llu wait=%llu lease=%llu mmfault=%llu\n", LU(fp.base.calls), LU(fp.base.wait_cycles), LU(fp.base.lease_cycles), LU(fp.base.mm_fault_cycles));
        lkl_printf("ps5: lease: fault2 project=%llu/%llu maxlease=%llu retries=%llu major=%llu/%llu\n", LU(fp.base.project_calls), LU(fp.base.project_cycles), LU(fp.base.max_lease_cycles),
                   LU(fp.base.retries), LU(fp.base.major_calls), LU(fp.base.major_cycles));
        lkl_printf("ps5: lease: fault3 write=%llu file=%llu (calls; major cycles above are the WHOLE handle_mm_fault wall incl. sleeps with the lease released)\n", LU(fp.base.write_calls), LU(fp.base.file_calls));
        /* project_fault_page by the faulting VMA's class (calls/cycles): 0 anon writable, 1 anon read-only, 2 private file exec, 3 private file read-only, 4 private file writable, 5 shared or special;
         * [6] fault-around projections (calls/granules/cycles) and [7] sequential prefaults (calls/pages/cycles).  Three lines so each stays under 199 characters. */
        lkl_printf("ps5: lease: fclass a_w=%llu/%llu a_r=%llu/%llu f_x=%llu/%llu\n", LU(fp.base.class_calls[0]), LU(fp.base.class_cycles[0]), LU(fp.base.class_calls[1]), LU(fp.base.class_cycles[1]),
                   LU(fp.base.class_calls[2]), LU(fp.base.class_cycles[2]));
        lkl_printf("ps5: lease: fclass2 f_r=%llu/%llu f_w=%llu/%llu shared=%llu/%llu\n", LU(fp.base.class_calls[3]), LU(fp.base.class_cycles[3]), LU(fp.base.class_calls[4]), LU(fp.base.class_cycles[4]),
                   LU(fp.base.class_calls[5]), LU(fp.base.class_cycles[5]));
        lkl_printf("ps5: lease: fclass3 around=%llu/%llu/%llu prefault=%llu/%llu/%llu (calls/granules-or-pages/cycles)\n", LU(fp.base.class_calls[6]), LU(fp.base.class_blocks[6]), LU(fp.base.class_cycles[6]),
                   LU(fp.base.class_calls[7]), LU(fp.base.class_blocks[7]), LU(fp.base.class_cycles[7]));
    }
    lkl_zero(&ir, sizeof(ir));
    if (lkl_cpu_acct_irqs_snapshot(&ir) == 0 && ir.version == 1) {
        for (i = 0; i < LKL_SNAP_IRQS; i++) {
            irq_n += ir.irq_count[i];
            irq_c += ir.irq_tsc[i];
        }
        for (i = 0; i < LKL_SNAP_SIRQS; i++) {
            sirq_n += ir.sirq_count[i];
            sirq_c += ir.sirq_tsc[i];
        }
        lkl_printf("ps5: lease: irq=%llu/%llu softirq=%llu/%llu irq_exit=%llu/%llu defer=%llu/%llu\n", LU(irq_n), LU(irq_c), LU(sirq_n), LU(sirq_c), LU(ir.irq_exit_count), LU(ir.irq_exit_tsc),
                   LU(ir.defer_count), LU(ir.defer_tsc));
        {   /* the worst single irq delivery delay (posted while another thread held the lease, delivered at the next poll point) and the three worst irq / softirq handlers: the completion->wake
             * leg of a block or network wake-up (a virtio completion irq that sat behind a long hold) */
            lkl_u32 bi[3] = {LKL_SNAP_IRQS, LKL_SNAP_IRQS, LKL_SNAP_IRQS}, bs[3] = {LKL_SNAP_SIRQS, LKL_SNAP_SIRQS, LKL_SNAP_SIRQS}, j, k;

            for (i = 0; i < LKL_SNAP_IRQS; i++) {
                for (j = 0; j < 3; j++)
                    if (bi[j] == LKL_SNAP_IRQS || ir.irq_max[i] > ir.irq_max[bi[j]])
                        break;
                if (j == 3 || ir.irq_max[i] == 0)
                    continue;
                for (k = 2; k > j; k--)
                    bi[k] = bi[k - 1];
                bi[j] = i;
            }
            for (i = 0; i < LKL_SNAP_SIRQS; i++) {
                for (j = 0; j < 3; j++)
                    if (bs[j] == LKL_SNAP_SIRQS || ir.sirq_max[i] > ir.sirq_max[bs[j]])
                        break;
                if (j == 3 || ir.sirq_max[i] == 0)
                    continue;
                for (k = 2; k > j; k--)
                    bs[k] = bs[k - 1];
                bs[j] = i;
            }
            lkl_printf("ps5: lease: irqmax defer_ms=%llu exit_ms=%llu irq %u:%llu %u:%llu %u:%llu sirq %u:%llu %u:%llu %u:%llu (cycles/1599000 = ms; irq number or softirq vector : max ms)\n",
                       LU(ir.defer_max / 1599000), LU(ir.irq_exit_max / 1599000), bi[0] < LKL_SNAP_IRQS ? bi[0] : 0, LU(bi[0] < LKL_SNAP_IRQS ? ir.irq_max[bi[0]] / 1599000 : 0),
                       bi[1] < LKL_SNAP_IRQS ? bi[1] : 0, LU(bi[1] < LKL_SNAP_IRQS ? ir.irq_max[bi[1]] / 1599000 : 0), bi[2] < LKL_SNAP_IRQS ? bi[2] : 0, LU(bi[2] < LKL_SNAP_IRQS ? ir.irq_max[bi[2]] / 1599000 : 0),
                       bs[0] < LKL_SNAP_SIRQS ? bs[0] : 0, LU(bs[0] < LKL_SNAP_SIRQS ? ir.sirq_max[bs[0]] / 1599000 : 0), bs[1] < LKL_SNAP_SIRQS ? bs[1] : 0, LU(bs[1] < LKL_SNAP_SIRQS ? ir.sirq_max[bs[1]] / 1599000 : 0),
                       bs[2] < LKL_SNAP_SIRQS ? bs[2] : 0, LU(bs[2] < LKL_SNAP_SIRQS ? ir.sirq_max[bs[2]] / 1599000 : 0));
        }
    }
    {   /* hold-duration histogram summed over the kinds (bucket b = holds of b significant bits of TSC cycles, ~2^b/3.5e9 s): a 1 s Linux-side stall is a count appearing in b >= 32 between two
         * lines; max = the longest single hold since boot (cumulative, with its kind and the releasing task's key) */
        static struct k_holdhist hh;
        lkl_u64 sum[HIST_BUCKETS];
        lkl_u32 b, kd;

        lkl_zero(&hh, sizeof(hh));
        if (lkl_cpu_acct_holdhist_snapshot(&hh) == 0) {
            for (b = 0; b < HIST_BUCKETS; b++) {
                sum[b] = 0;
                for (kd = 0; kd < HIST_KINDS; kd++)
                    sum[b] += hh.count[kd][b];
            }
            lkl_printf("ps5: lease: holdhist b22..b31 %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n", LU(sum[22]), LU(sum[23]), LU(sum[24]), LU(sum[25]), LU(sum[26]), LU(sum[27]), LU(sum[28]),
                       LU(sum[29]), LU(sum[30]), LU(sum[31]));
            lkl_printf("ps5: lease: holdhist b32..b41 %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu | max=%llu kind=%llu key=%llu sw=%llu\n", LU(sum[32]), LU(sum[33]), LU(sum[34]), LU(sum[35]),
                       LU(sum[36]), LU(sum[37]), LU(sum[38]), LU(sum[39]), LU(sum[40]), LU(sum[41]), LU(hh.max_tsc), LU(hh.max_kind), LU(hh.max_key), LU(hh.max_switches));
        }
    }
    if (lkl_mm_stats != 0) {
        static struct lkl_mm_stats ms;

        lkl_zero(&ms, sizeof(ms));
        lkl_mm_stats(&ms);
        lkl_printf("ps5: lease: ops n/cyc/max map=%llu/%llu/%llu unmap=%llu/%llu/%llu prot=%llu/%llu/%llu\n", LU(ms.op_n[0]), LU(ms.op_tsc[0]), LU(ms.op_max[0]), LU(ms.op_n[1]), LU(ms.op_tsc[1]),
                   LU(ms.op_max[1]), LU(ms.op_n[2]), LU(ms.op_tsc[2]), LU(ms.op_max[2]));
    }
    {   /* which tasks the long holds (>= 2^20 cycles = 0.65 ms) are made of: the all-time top (key, comm) aggregates, and the longest hold's own slices (key = syscall number, or 512 fault, 513 other
         * ext entry, 514 kthread, 515 idle, 516 bind, 517 import, 518 export, 519 unbind).  The second line is printed when the longest hold changed. */
        static struct k_longholds lh;
        static lkl_u64 last_long, last_end;
        lkl_u32 a, n, best[4], j, w, e, top[4];
        lkl_u64 tm;

        lkl_zero(&lh, sizeof(lh));
        if (lkl_cpu_acct_longholds_snapshot(&lh) == 0 && lh.version == 1 && lh.long_count != last_long) {
            last_long = lh.long_count;
            for (n = 0; n < 4; n++)
                best[n] = LH_AGG;
            for (a = 0; a < LH_AGG; a++) {
                if (lh.agg[a].tsc == 0)
                    continue;
                for (n = 0; n < 4; n++)
                    if (best[n] == LH_AGG || lh.agg[a].tsc > lh.agg[best[n]].tsc)
                        break;
                if (n == 4)
                    continue;
                for (j = 3; j > n; j--)
                    best[j] = best[j - 1];
                best[n] = a;
            }
            {
                char agg[3][16];
                lkl_u32 ak[3] = {0, 0, 0};
                lkl_u64 am[3] = {0, 0, 0};
                lkl_u32 ah[3] = {0, 0, 0};

                for (n = 0; n < 3; n++) {
                    agg[n][0] = '-';
                    agg[n][1] = 0;
                    if (best[n] != LH_AGG) {
                        lh_comm(agg[n], lh.agg[best[n]].comm);
                        ak[n] = lh.agg[best[n]].key;
                        am[n] = lh.agg[best[n]].tsc / 1599000;
                        ah[n] = lh.agg[best[n]].holds;
                    }
                }
                lkl_printf("ps5: lease: long n=%llu/%llu ms=%llu/%llu agg %s:%u=%llu/%u %s:%u=%llu/%u %s:%u=%llu/%u\n", LU(lh.long_count), LU(lh.all_count), LU(lh.long_tsc / 1599000),
                           LU(lh.all_tsc / 1599000), agg[0], (unsigned)ak[0], LU(am[0]), (unsigned)ah[0], agg[1], (unsigned)ak[1], LU(am[1]), (unsigned)ah[1], agg[2], (unsigned)ak[2],
                           LU(am[2]), (unsigned)ah[2]);
            }
            for (w = 0, tm = 0, j = 0; j < LH_HOLDS; j++)
                if (lh.hold[j].tsc > tm) {
                    tm = lh.hold[j].tsc;
                    w = j;
                }
            if (tm != 0 && lh.hold[w].end_tsc != last_end) {
                const struct lh_hold *h = &lh.hold[w];

                last_end = h->end_tsc;
                lkl_u64 cov = 0;       /* the on-CPU cycles the logged slices account for: ms far above cov = the holder was not running (preempted / waiting) for the rest of the hold */

                for (e = 0; e < LH_ENTS; e++)
                    cov += h->ent[e].tsc;
                for (n = 0; n < 3; n++)
                    top[n] = LH_ENTS;
                for (e = 0; e < LH_ENTS && h->ent[e].tsc != 0; e++) {
                    for (n = 0; n < 3; n++)
                        if (top[n] == LH_ENTS || h->ent[e].tsc > h->ent[top[n]].tsc)
                            break;
                    if (n == 3)
                        continue;
                    for (j = 2; j > n; j--)
                        top[j] = top[j - 1];
                    top[n] = e;
                }
                {
                    char e0[16], e1[16], e2[16];
                    lkl_u32 k0 = 0, k1 = 0, k2 = 0, s0 = 0, s1 = 0, s2 = 0;
                    lkl_u64 m0 = 0, m1 = 0, m2 = 0;

                    e0[0] = e1[0] = e2[0] = '-';
                    e0[1] = e1[1] = e2[1] = 0;
                    if (top[0] != LH_ENTS) { lh_comm(e0, h->ent[top[0]].comm); k0 = h->ent[top[0]].key; m0 = h->ent[top[0]].tsc / 1599000; s0 = h->ent[top[0]].slices; }
                    if (top[1] != LH_ENTS) { lh_comm(e1, h->ent[top[1]].comm); k1 = h->ent[top[1]].key; m1 = h->ent[top[1]].tsc / 1599000; s1 = h->ent[top[1]].slices; }
                    if (top[2] != LH_ENTS) { lh_comm(e2, h->ent[top[2]].comm); k2 = h->ent[top[2]].key; m2 = h->ent[top[2]].tsc / 1599000; s2 = h->ent[top[2]].slices; }
                    lkl_printf("ps5: lease: longest ms=%llu cov=%llu kind=%u sw=%u sl=%u/%u at=%llus %s:%u=%llu/%u %s:%u=%llu/%u %s:%u=%llu/%u\n", LU(h->tsc / 1599000), LU(cov / 1599000), (unsigned)h->kind,
                               (unsigned)h->switches, (unsigned)h->nslices, (unsigned)h->dropped, LU(h->end_tsc / 1599000000ull), e0, (unsigned)k0, LU(m0), (unsigned)s0, e1, (unsigned)k1, LU(m1),
                               (unsigned)s1, e2, (unsigned)k2, LU(m2), (unsigned)s2);
                }
            }
        }
    }
    {   /* the two kernel-side registries that can fill up: the hostshm window table (core/bridge/window.c, LKL_WIN_MAX slots, memfd chunks of 64 KiB) and the FreeBSD kernel_map mapping table of
         * the shm_map adapter (PS5_SHMMAP_MAX 16384 live entries; `shm_map refused: mapping table full` when it fills) */
        static struct lkl_win_stats ws;
        static struct ps5_shmmap_stats sm;

        lkl_zero(&ws, sizeof(ws));
        lkl_zero(&sm, sizeof(sm));
        if (lkl_win_stats_get != 0)
            lkl_win_stats_get(&ws);
        if (ps5_ad_shmmap_stats != 0)
            ps5_ad_shmmap_stats(&sm);
        lkl_printf("ps5: stats: win slots=%u/%u MiB=%llu imp=%llu rel=%llu ref=%llu stuck=%llu objs=%u/%llu chunks=%llu | shm live=%u/%u maps=%u unmaps=%u refused=%u\n", (unsigned)ws.slots_live,
                   (unsigned)LKL_WIN_MAX, LU(ws.bytes_live >> 20), LU(ws.imported), LU(ws.released), LU(ws.refused), LU(ws.unmap_stuck), (unsigned)ws.objs_live, LU(ws.objs_created), LU(ws.obj_chunks),
                   (unsigned)sm.live, (unsigned)PS5_SHMMAP_MAX, (unsigned)sm.maps, (unsigned)sm.unmaps, (unsigned)sm.refused);
    }
#if LKL_MM_DIAG
    lease_bridge_window_diag();
#endif
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}
