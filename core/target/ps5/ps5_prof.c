/*
 * ps5_prof.c - the PS5 always-on profile (docs/PS5_FIRST_CORE_RUN.md "Profiling blob"; LKL_TARGET_PROFILE).
 *
 * One sampler kthread (a SLEEPING timed wait every LKL_TARGET_PROFILE_SAMPLE_MS, never a spin; it takes neither the lease nor a lock) does two jobs:
 *
 *  1. Statistical sampling of the CPU lease. The holder's native state is
 *     read only through tdfind/PROC_LOCK, after resolving a self-published
 *     thread identity. A retired owner is O (unknown), never dereferenced.
 *     Classify R (on CPU), Q (runnable), B (blocked) and O (unknown);
 *     fold under class, task comm, syscall key, host phase and cooperative
 *     holder-taken stack. No foreign stack or saved frame is scanned.
 *
 *  2. Every LKL_TARGET_STATS_PERIOD_NS it prints the accumulated numbers that need no lease: per-syscall timing (lkl_vec_sysstats), the per-key slice maxima and slow slices with the
 *     host op inside them (kernel cpu_acct keystat), the function-level phase timers (cpu_acct phases), the PERF phase sums and the native fault split.
 *
 * Every line is ONE lkl_printf shorter than 199 characters (host_log.c formats into a 200 byte buffer).  Counters only; nothing here runs from a fault or mm path.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"
#include "snap_kernel_internal.h"
#include "lease_internal.h"
#include "ps5_kmirror.h"
#include "lkl_bridge_abi.h"
#include "lkl_dev.h"
#include "host_internal.h"
#include "lkl_vec.h"
#include "vec_fast.h"
#include "ps5_pri.h"

#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"
enum {
#define PF_KIND(name, value, desc) LKL_PF_CPU_##name = value,
#include "lkl_pf_kinds_cpu.h"
#undef PF_KIND
};
extern void lkl_proc_pf_sample(uint64_t tick);
/* Window-boundary heartbeat (ps5_pf.c): weak so host builds that do not link it see a null pointer. */
extern void lkl_pf_hb_samp(unsigned stage, unsigned idx, unsigned n, const void *td, unsigned tid) __attribute__((weak));
#define PF_HB_SAMP(...) do { if (lkl_pf_hb_samp) lkl_pf_hb_samp(__VA_ARGS__); } while (0)
extern void lkl_pf_kpc_request(unsigned int nr, unsigned long owner);
extern int lkl_pf_resolve_user_pc(lkl_u32 tid, unsigned long pc, char *buf,
                                  unsigned int len, lkl_u64 out[3]);
#endif

#define OPS (&lkl_core_host_ops)
#define LU(x) ((unsigned long long)(x))

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#ifdef LKL_SMP
void *
ps5_prof_owner_now_cpu(unsigned cpu)
{
    extern unsigned long lkl_cpu_owner(int);

    return (void *)lkl_cpu_owner((int)cpu);
}
#else
void *
ps5_prof_owner_now(void)
{
    struct k_peek p;

    if (lkl_cpu_lease_peek(&p) != 0)
        return (void *)0;
    return (void *)(unsigned long)p.owner;
}
#endif
extern int lkl_cpu_acct_keystat_snapshot(struct k_keystat *out);
extern int lkl_cpu_acct_runs_snapshot(struct k_runs *out);
extern int lkl_cpu_acct_idle_snapshot(struct k_idle *out);
extern int lkl_cpu_acct_irqs_snapshot(struct k_irq_timer *out);
extern int lkl_wq_acct_snapshot(struct k_wq *out);
extern int lkl_cpu_acct_switch_steps(struct k_switch *out);
extern int lkl_cpu_acct_syscall_steps(struct k_steps *out);
extern int lkl_sysprof_snapshot(struct k_sysprof *out);
extern int lkl_bind_why_snapshot(struct k_bindwhy *out);
extern int lkl_swtrace_snapshot(struct k_swtrace *out);
extern void lkl_proc_ept_probe(struct lkl_ept_probe *out);
extern int lkl_futex_acct_snapshot(struct k_futex *out);
#ifdef LKL_SMP
extern int lkl_cpu_samples_snapshot_cpu(unsigned cpu, lkl_u64 seen, struct k_samples *out);
extern _Bool lkl_cpu_sample_request_cpu(unsigned cpu, unsigned long owner);
extern void lkl_cpu_sample_missed_cpu(unsigned cpu);
#else
extern int lkl_cpu_samples_snapshot(struct k_samples *out);
extern _Bool lkl_cpu_sample_request(void);
extern void lkl_cpu_sample_missed(void);
#endif
extern int lkl_cpu_acct_phases_snapshot(struct k_phases *out);
extern int lkl_ext_user_fault_profile_snapshot(struct k_fault_profile_ext *out);
extern int lkl_ext_user_fault_split_snapshot(lkl_u64 *out, unsigned int n);     /* kernel ext_user.h LKL_FSPLIT_*: four counters per group (fast n, fast cycles, slow n, slow cycles) */
#define FSPLIT_N 23
extern void lkl_cpu_sample_configure(unsigned long text_lo, unsigned long text_hi);
extern int lkl_cpu_get(void);
extern char __core_text_start[] LKL_HIDDEN, __core_code_end[] LKL_HIDDEN;        /* blob-ps5.lds: the code range */
extern void ps5_ft_stats_line(void);       /* ps5_ft_stats.c: the function timers (strong: a build that drops the file must fail to link, not silently print nothing) */
extern void dev_blk_profile_line(void);    /* dev_blk.c: per-disk write/dispatch/host-call aggregates, FT profiling group */
extern void dev_blk_wlog_tick(void);       /* dev_blk.c: seal and print each disk's `blk wlog` line once it is 1 s old (the idle wait below is capped at 500 ms for it) */
extern void ps5_mw_stats_line(void);       /* ps5_mw_stats.c: the missed-wake table (same) */

#define WINDOW_NS     60000000000ull
#define TAB           512u
#define STACK_KEEP    6u
#define TOP_LINES     12u
#define RUNSTATE_RUNNING ((int)ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE))
#define RUNSTATE_INHIB ((int)ps5_fw(PS5_FW_PS5_CONST_RUNSTATE_INHIB))

/* ---- the folded-stack table (sampler thread only) ---- */
struct fold {
    lkl_u64 hash;
    lkl_u32 n, key, ph, used;
    char cls;
    char comm[16];
    lkl_u64 pc[STACK_KEEP];
};
static struct fold tab[TAB];
static struct {
    lkl_u32 window, samples, free_n, r, r_stack, r_nopoll, q, b, o, waiters_sum, tab_full;
    lkl_u64 start_ns;
} win;
#ifdef LKL_SMP
static struct {
    lkl_u32 samples, free, running, runnable, blocked, other, stacks;
} token_win[LKL_BOOT_MAX_CPUS];
#endif

static struct {
    lkl_u32 stop;
    lkl_u64 tid;
    lkl_u64 base;                           /* lkl_cpu_get: the symbolisation base */
    lkl_u64 tsc_khz;                        /* measured between dumps (1599000 until then) */
    lkl_u64 last_ns, last_tsc, last_dump_ns;
#ifdef LKL_SMP
    lkl_u64 smp_seen[LKL_BOOT_MAX_CPUS];
    lkl_u32 smp_missed[LKL_BOOT_MAX_CPUS];
#else
    lkl_u64 smp_seen;                       /* kernel stack sample ring: entries consumed */
#endif
    lkl_u32 dumps;
} P;
#if defined(LKL_PF) && LKL_PF
static lkl_u64 pf_overruns, pf_stretched_ticks;

lkl_u64 lkl_pf_sampler_overruns(void)
{
    return __atomic_exchange_n(&pf_overruns, 0, __ATOMIC_RELAXED);
}

lkl_u64 lkl_pf_sampler_stretched_ticks(void)
{
    return __atomic_exchange_n(&pf_stretched_ticks, 0, __ATOMIC_RELAXED);
}

/* A scan must never monopolize a native CPU. Sleep four times the entire
 * scan duration (including legacy sampling), or one millisecond if longer. */
static uint64_t pf_scan_sleep(uint64_t started)
{
    uint64_t finished = lkl_pf_now_ns();
    uint64_t elapsed = finished > started ? finished - started : 0;
    uint64_t sleep = elapsed > UINT64_MAX / 4 ? UINT64_MAX : elapsed * 4;

    if (elapsed >= 1000000)
        __atomic_fetch_add(&pf_overruns, elapsed / 1000000, __ATOMIC_RELAXED);
    if (sleep > 1000000)
        __atomic_fetch_add(&pf_stretched_ticks, 1, __ATOMIC_RELAXED);
    if (sleep < 1000000)
        sleep = 1000000;
    return finished + sleep;
}
#endif

static lkl_u64 prof_tsc(void)
{
    unsigned int aux;

    return __builtin_ia32_rdtscp(&aux);
}

static lkl_u64 mix(lkl_u64 h, lkl_u64 v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

static lkl_u64 comm_hash(const char *c)
{
    lkl_u64 h = 0;
    lkl_u32 i;

    for (i = 0; i < 16 && c[i] != 0; i++)
        h = mix(h, (lkl_u8)c[i]);
    return h;
}

static void copy_comm(char *dst, const char *src)
{
    lkl_u32 i;

    for (i = 0; i < 15 && src[i] != 0; i++)
        dst[i] = (src[i] > ' ' && src[i] < 127) ? src[i] : '_';
    dst[i] = 0;
}

static void fold_add(char cls, const char *comm, lkl_u32 key, lkl_u32 ph, const lkl_u64 *pc, lkl_u32 npc)
{
    lkl_u64 h = mix(mix(mix(cls, comm_hash(comm)), key), ph);
    lkl_u32 i, slot;

    if (npc > STACK_KEEP)
        npc = STACK_KEEP;
    for (i = 0; i < npc; i++)
        h = mix(h, pc[i]);
    h |= 1;
    for (i = 0, slot = (lkl_u32)(h % TAB); i < TAB; i++, slot = (slot + 1) % TAB) {
        struct fold *f = &tab[slot];

        if (!f->used) {
            f->used = 1;
            f->hash = h;
            f->cls = cls;
            f->key = key;
            f->ph = ph;
            copy_comm(f->comm, comm);
            for (i = 0; i < STACK_KEEP; i++)
                f->pc[i] = i < npc ? pc[i] : 0;
            f->n = 1;
            return;
        }
        if (f->hash == h) {
            f->n++;
            return;
        }
    }
    win.tab_full++;                         /* a full table drops the sample (counted) */
}

/* ---- sampling ---- */
#ifdef LKL_SMP
static void take_sample(unsigned cpu)
#else
static void take_sample(void)
#endif
{
    struct k_peek p;
    int rs;
    lkl_u32 key;
    char cls;
    char comm[16];
    lkl_u32 i;

#ifdef LKL_SMP
    if (lkl_cpu_lease_peek_cpu((int)cpu, &p) != 0) {
        ps5_pri_rescue_tick_cpu(cpu, NULL, 'O', 0);
        return;
    }
#else
    if (lkl_cpu_lease_peek(&p) != 0)
        return;
#endif
    win.samples++;
#ifdef LKL_SMP
    token_win[cpu].samples++;
#endif
    win.waiters_sum += (lkl_u32)(p.sleepers + p.handoffs);
#ifndef LKL_SMP
    lkl_cpu_sample_missed();                    /* a request from the previous tick that the holder did not take: it ran a whole period without a poll point */
#endif
    if (p.owner == 0) {
#ifdef LKL_SMP
        ps5_pri_rescue_tick_cpu(cpu, NULL, 'O', 0);
        token_win[cpu].free++;
#endif
        win.free_n++;
        return;
    }
    /* Resolve a self-published native tid and read state under
     * tdfind/PROC_LOCK; a retired lease owner has unknown state. */
    rs = lkl_host_thread_runstate((void *)(unsigned long)p.owner);
    cls = rs == RUNSTATE_RUNNING ? 'R' : rs == RUNSTATE_INHIB ? 'B' :
        ((unsigned)rs == PS5_RUNSTATE_CAN_RUN || (unsigned)rs == PS5_RUNSTATE_RUNQ) ? 'Q' : 'O';
    if (rs >= 0)
        ps5_pri_note_owner((void *)(unsigned long)p.owner, cls);
#ifdef LKL_SMP
    ps5_pri_rescue_tick_cpu(cpu, (void *)(unsigned long)p.owner, cls, LU(p.held_ms));
#else
    ps5_pri_rescue_tick((void *)(unsigned long)p.owner, cls, (unsigned long long)p.held_ms);
#endif
    for (i = 0; i < 16; i++)
        comm[i] = p.cur_comm[i];
    comm[15] = 0;
    key = p.cur_key;
    if (cls == 'R') {
        win.r++;
#ifdef LKL_SMP
        token_win[cpu].running++;
#endif
    } else if (cls == 'Q') {
        win.q++;
#ifdef LKL_SMP
        token_win[cpu].runnable++;
#endif
    } else if (cls == 'B') {
        win.b++;
#ifdef LKL_SMP
        token_win[cpu].blocked++;
#endif
    } else {
        win.o++;
#ifdef LKL_SMP
        token_win[cpu].other++;
#endif
    }
    if (LKL_TARGET_PROF_STACKS && cls != 'O')
#ifdef LKL_SMP
        (void)lkl_cpu_sample_request_cpu(cpu, (unsigned long)p.owner);
#else
        (void)lkl_cpu_sample_request();
#endif
    fold_add(cls, comm, key, (lkl_u32)p.hostop_ph, (const lkl_u64 *)0, 0);
}

/* Stack samples taken by the holder itself ('r' rows). */
#ifdef LKL_SMP
static void drain_holder_samples(unsigned cpu)
#else
static void drain_holder_samples(void)
#endif
{
    static struct k_samples ks;
    lkl_u64 i, from;

#ifdef LKL_SMP
    lkl_u64 *seen = &P.smp_seen[cpu];

    lkl_cpu_sample_missed_cpu(cpu);
    if (lkl_cpu_samples_snapshot_cpu(cpu, *seen, &ks) != 0 || ks.version != 1)
        return;
    from = ks.wr > *seen + SMP_RING ? ks.wr - SMP_RING : *seen;
#else
    if (lkl_cpu_samples_snapshot(&ks) != 0 || ks.version != 1)
        return;
    from = ks.wr > P.smp_seen + SMP_RING ? ks.wr - SMP_RING : P.smp_seen;
#endif
    for (i = from; i < ks.wr; i++) {
        const struct smp_ent *e = &ks.ring[i % SMP_RING];
        char comm[16];

        copy_comm(comm, e->comm);
        fold_add('r', comm, e->key, 0, e->pc, e->n);
        win.r_stack++;
#ifdef LKL_SMP
        token_win[cpu].stacks++;
#endif
    }
#ifdef LKL_SMP
    *seen = ks.wr;
    win.r_nopoll += (lkl_u32)ks.missed - P.smp_missed[cpu];
    P.smp_missed[cpu] = (lkl_u32)ks.missed;
#else
    P.smp_seen = ks.wr;
    win.r_nopoll = (lkl_u32)ks.missed;          /* cumulative since BOOT: the line prints the window's growth */
#endif
}

static lkl_s64 rel(lkl_u64 pc)
{
    return pc ? (lkl_s64)(pc - P.base) : 0;
}

/* The window's top entries, largest first. */
static void window_emit(void)
{
    lkl_u32 order[TOP_LINES], i, j, k, cnt = 0;

    for (i = 0; i < TOP_LINES; i++)
        order[i] = TAB;
    for (i = 0; i < TAB; i++) {
        if (!tab[i].used)
            continue;
        for (j = 0; j < cnt && j < TOP_LINES; j++)
            if (tab[i].n > tab[order[j]].n)
                break;
        if (j >= TOP_LINES)
            continue;
        for (k = cnt < TOP_LINES ? cnt : TOP_LINES - 1; k > j; k--)
            order[k] = order[k - 1];
        order[j] = i;
        if (cnt < TOP_LINES)
            cnt++;
    }
    lkl_printf("ps5: prof w=%u end n=%u free=%u R=%u(stk=%u nopoll=%u) Q=%u B=%u O=%u qavg=%u.%02u drop=%u base=%llx\n", win.window, win.samples, win.free_n, win.r, win.r_stack, win.r_nopoll,
               win.q, win.b, win.o, win.samples ? win.waiters_sum / win.samples : 0, win.samples ? (win.waiters_sum * 100u / win.samples) % 100u : 0, win.tab_full, LU(P.base));
#ifdef LKL_SMP
    for (i = 0; i < lkl_ncpus(); i++)
        lkl_printf("ps5: prof w=%u cpu=%u n=%u free=%u R=%u Q=%u B=%u O=%u stk=%u missed_total=%u\n",
                   win.window, i, token_win[i].samples, token_win[i].free, token_win[i].running,
                   token_win[i].runnable, token_win[i].blocked, token_win[i].other, token_win[i].stacks, P.smp_missed[i]);
#endif
    for (i = 0; i < cnt; i++) {
        const struct fold *f = &tab[order[i]];

        lkl_printf("ps5: prof w=%u #%u %c n=%u %s:%u ph=%u s=%llx,%llx,%llx,%llx,%llx,%llx\n", win.window, i, f->cls, f->n, f->comm, f->key, f->ph, (long long)rel(f->pc[0]), (long long)rel(f->pc[1]),
                   (long long)rel(f->pc[2]), (long long)rel(f->pc[3]), (long long)rel(f->pc[4]), (long long)rel(f->pc[5]));
    }
}

static void window_reset(lkl_u64 now)
{
    lkl_u32 w = win.window + 1, miss = win.r_nopoll;
    lkl_u32 i;

    for (i = 0; i < TAB; i++)
        tab[i].used = 0;
    win.window = w;
    win.samples = win.free_n = win.r = win.r_stack = win.q = win.b = win.o = win.waiters_sum = win.tab_full = 0;
#ifdef LKL_SMP
    lkl_zero(token_win, sizeof(token_win));
#endif
    win.r_nopoll = miss;                        /* cumulative base; the emitted number is cumulative since BOOT */
    win.start_ns = now;
}

/* ---- the periodic dump (counters only) ---- */
/* no memcpy in the blob: structure copies are explicit word loops */
static void copy_words(void *dst, const void *src, lkl_u32 bytes)
{
    lkl_u64 *d = dst;
    const lkl_u64 *s = src;
    lkl_u32 i;

    for (i = 0; i < bytes / 8; i++)
        d[i] = s[i];
}

static lkl_u64 ms_of(lkl_u64 cyc)
{
    return P.tsc_khz ? cyc / P.tsc_khz : 0;
}

static struct lkl_vec_sysstats ss, ss_prev;
static struct k_phases ph, ph_prev;
static struct k_keystat ks_now;
static lkl_u64 slow_sys_seen, slow_seg_seen;

#define SYS_TOP 4u

static void sys_entry_line(char name, lkl_u32 r0, lkl_u32 r1)
{
    const struct lkl_vec_sysrow *a = &ss.row[r0 < LKL_VEC_SYS_ROWS ? r0 : 0], *b = &ss.row[r1 < LKL_VEC_SYS_ROWS ? r1 : 0];
    const struct lkl_vec_sysrow *pa = &ss_prev.row[r0 < LKL_VEC_SYS_ROWS ? r0 : 0], *pb = &ss_prev.row[r1 < LKL_VEC_SYS_ROWS ? r1 : 0];

    if (r0 >= LKL_VEC_SYS_ROWS)
        return;
    /* nr:count/wall_ms(delta)/wall_max_ms/lease_wait_ms(delta)/linux_ms(delta)/slow(delta); rankings: w = by delta wall time, x = by longest entry, s = by slow entries */
    if (r1 >= LKL_VEC_SYS_ROWS) {
        lkl_printf("ps5: sys %c %u:%llu/%llu/%llu/%llu/%llu/%llu\n", name, r0, LU(a->n - pa->n), LU(ms_of(a->wall - pa->wall)), LU(ms_of(a->wall_max)), LU(ms_of(a->wait - pa->wait)),
                   LU(ms_of(a->linux_c - pa->linux_c)), LU(a->slow - pa->slow));
        return;
    }
    lkl_printf("ps5: sys %c %u:%llu/%llu/%llu/%llu/%llu/%llu %u:%llu/%llu/%llu/%llu/%llu/%llu\n", name,
               r0, LU(a->n - pa->n), LU(ms_of(a->wall - pa->wall)), LU(ms_of(a->wall_max)), LU(ms_of(a->wait - pa->wait)), LU(ms_of(a->linux_c - pa->linux_c)), LU(a->slow - pa->slow),
               r1, LU(b->n - pb->n), LU(ms_of(b->wall - pb->wall)), LU(ms_of(b->wall_max)), LU(ms_of(b->wait - pb->wait)), LU(ms_of(b->linux_c - pb->linux_c)), LU(b->slow - pb->slow));
}

static void dump_sys(void)
{
    lkl_u32 top[3][SYS_TOP], i, j, k, m;
    lkl_u64 val[3][SYS_TOP];

    lkl_vec_sysstats_get(&ss);
    for (j = 0; j < 3; j++)
        for (k = 0; k < SYS_TOP; k++)
            top[j][k] = LKL_VEC_SYS_ROWS, val[j][k] = 0;
    for (i = 0; i < LKL_VEC_SYS_ROWS; i++) {
        lkl_u64 v[3];

        v[0] = ss.row[i].wall - ss_prev.row[i].wall;
        v[1] = ss.row[i].wall_max;
        v[2] = ss.row[i].slow - ss_prev.row[i].slow;
        for (j = 0; j < 3; j++) {
            if (v[j] == 0)
                continue;
            for (k = 0; k < SYS_TOP; k++)
                if (v[j] > val[j][k])
                    break;
            if (k == SYS_TOP)
                continue;
            for (m = SYS_TOP - 1; m > k; m--)
                top[j][m] = top[j][m - 1], val[j][m] = val[j][m - 1];
            top[j][k] = i;
            val[j][k] = v[j];
        }
    }
    for (j = 0; j < 3; j++) {
        const char name = j == 0 ? 'w' : j == 1 ? 'x' : 's';

        for (k = 0; k < SYS_TOP; k += 2)
            sys_entry_line(name, top[j][k], top[j][k + 1]);
    }
    {   /* the individual stalls since the last dump (newest last; the ring keeps 32) */
        lkl_u64 from = ss.slow_n > slow_sys_seen + LKL_VEC_SLOW_RING ? ss.slow_n - LKL_VEC_SLOW_RING : slow_sys_seen, n;

        for (n = from; n < ss.slow_n && n < from + 8; n++) {
            const struct lkl_vec_slow *s = &ss.slow[n % LKL_VEC_SLOW_RING];

            lkl_printf("ps5: slowsys row=%u kind=%u wall=%llums wait=%llums lease=%llums ext=%llums other=%llums at=%llus\n", s->row, s->kind, LU(ms_of(s->wall)), LU(ms_of(s->wait)),
                       LU(ms_of(s->linux_c)), LU(ms_of(s->ext)), LU(ms_of(s->pre_post)), LU(s->tsc / (P.tsc_khz ? P.tsc_khz : 1) / 1000));
        }
        slow_sys_seen = ss.slow_n;
    }
    {   /* the address-space calls, one fixed row each (never ranked out by the top-N): window means in ns.  wall = dispatch entry -> return to user mode; wait = lease wait; lin = acquire -> release
         * of the entry, sleeps included; held = what the task itself ran Linux code (its run-time delta, sleeps excluded; profiling bit 3), over the entries held_n of them; blk = their lin - held
         * (queued behind other tasks / asleep).  max_* are since boot. */
        static const lkl_u32 fixed[] = { 9, 11, 10, 12, 25, 28, 231, 60 };
        const lkl_u64 khz = P.tsc_khz ? P.tsc_khz : 1;
        lkl_u32 f;

        for (f = 0; f < sizeof(fixed) / sizeof(fixed[0]); f++) {
            const struct lkl_vec_sysrow *a = &ss.row[fixed[f]], *pa = &ss_prev.row[fixed[f]];
            lkl_u64 n = a->n - pa->n, hn = a->held_n - pa->held_n, hns = 0, blk = 0, lin_h = 0;

            if (n == 0)
                continue;
            if (hn) {
                lin_h = (a->linux_held - pa->linux_held) / hn * 1000000 / khz;
                hns = (a->held_ns - pa->held_ns) / hn;
                blk = lin_h > hns ? lin_h - hns : 0;
            }
            lkl_printf("ps5: sysfix %u n=%llu wall_ns=%llu wait_ns=%llu lin_ns=%llu held_n=%llu held_ns=%llu blk_ns=%llu max_wall_us=%llu max_held_us=%llu\n", fixed[f], LU(n),
                       LU((a->wall - pa->wall) / n * 1000000 / khz), LU((a->wait - pa->wait) / n * 1000000 / khz), LU((a->linux_c - pa->linux_c) / n * 1000000 / khz), LU(hn), LU(hns), LU(blk),
                       LU(a->wall_max * 1000 / khz), LU(a->held_max_ns / 1000));
        }
    }
    copy_words(&ss_prev, &ss, sizeof(ss));
}

static void dump_keystat(void)
{
    lkl_u64 n, from;
    lkl_u32 b[4], i, j, k;

    if (lkl_cpu_acct_keystat_snapshot(&ks_now) != 0 || ks_now.version != 1)
        return;
    for (j = 0; j < 4; j++)
        b[j] = KS_KEYS;
    for (i = 0; i < KS_KEYS; i++) {
        if (ks_now.run_max[i] == 0)
            continue;
        for (j = 0; j < 4; j++)
            if (b[j] == KS_KEYS || ks_now.run_max[i] > ks_now.run_max[b[j]])
                break;
        if (j == 4)
            continue;
        for (k = 3; k > j; k--)
            b[k] = b[k - 1];
        b[j] = i;
    }
    lkl_printf("ps5: seg max key:ms/slow %u:%llu/%llu %u:%llu/%llu %u:%llu/%llu %u:%llu/%llu\n", b[0] < KS_KEYS ? b[0] : 0, LU(b[0] < KS_KEYS ? ms_of(ks_now.run_max[b[0]]) : 0), LU(b[0] < KS_KEYS ? ks_now.slow_n[b[0]] : 0),
               b[1] < KS_KEYS ? b[1] : 0, LU(b[1] < KS_KEYS ? ms_of(ks_now.run_max[b[1]]) : 0), LU(b[1] < KS_KEYS ? ks_now.slow_n[b[1]] : 0),
               b[2] < KS_KEYS ? b[2] : 0, LU(b[2] < KS_KEYS ? ms_of(ks_now.run_max[b[2]]) : 0), LU(b[2] < KS_KEYS ? ks_now.slow_n[b[2]] : 0),
               b[3] < KS_KEYS ? b[3] : 0, LU(b[3] < KS_KEYS ? ms_of(ks_now.run_max[b[3]]) : 0), LU(b[3] < KS_KEYS ? ks_now.slow_n[b[3]] : 0));
    from = ks_now.ring_n > slow_seg_seen + KS_RING ? ks_now.ring_n - KS_RING : slow_seg_seen;
    for (n = from; n < ks_now.ring_n && n < from + 8; n++) {
        const struct ks_slow *s = &ks_now.ring[n % KS_RING];
        char comm[16];

        copy_comm(comm, s->comm);
        lkl_printf("ps5: slowseg key=%u %s ms=%llu host=ph%u/%llums ip=%llx a=%llx b=%llx at=%llus\n", s->key, comm, LU(ms_of(s->run)), s->host_ph, LU(ms_of(s->host_dur)), LU(s->host_ip ? s->host_ip - P.base : 0),
                   LU(s->host_a), LU(s->host_b), LU(s->end_tsc / (P.tsc_khz ? P.tsc_khz : 1) / 1000));
    }
    slow_seg_seen = ks_now.ring_n;
}

static void dump_phases(void)
{
    lkl_u32 b[2][6], i, j, k, q;
    _Bool reacq_in_top_six = 0;
    lkl_u64 v;

    if (lkl_cpu_acct_phases_snapshot(&ph) != 0 || ph.version == 0)
        return;
    for (q = 0; q < 2; q++)
        for (j = 0; j < 6; j++)
            b[q][j] = PH_SLOTS;
    for (i = 0; i < PH_SLOTS; i++) {
        for (q = 0; q < 2; q++) {
            v = q == 0 ? ph.wall_tsc[i] - ph_prev.wall_tsc[i] : ph.max_tsc[i];
            if (v == 0)
                continue;
            for (j = 0; j < 6; j++) {
                lkl_u64 o = b[q][j] == PH_SLOTS ? 0 : (q == 0 ? ph.wall_tsc[b[q][j]] - ph_prev.wall_tsc[b[q][j]] : ph.max_tsc[b[q][j]]);

                if (v > o)
                    break;
            }
            if (j == 6)
                continue;
            for (k = 5; k > j; k--)
                b[q][k] = b[q][k - 1];
            b[q][j] = i;
        }
    }
    for (q = 0; q < 2; q++) {
        /* id:count/wall_ms(delta)/max_ms: delta wall time (w) or longest instance (x); LKL_CPU_ACCT_PH_* IDs, including rq_switch_window (56). */
        for (j = 0; j < 6; j++) {
            lkl_u32 id = b[q][j];

            if (id == PH_SLOTS)
                break;
            if (q == 0 && id == PH_EXIT_REACQ)
                reacq_in_top_six = 1;
            lkl_printf("ps5: ph%c %u:%llu/%llu/%llu\n", q == 0 ? 'w' : 'x', id, LU(ph.count[id] - ph_prev.count[id]), LU(ms_of(ph.wall_tsc[id] - ph_prev.wall_tsc[id])), LU(ms_of(ph.max_tsc[id])));
        }
    }
    if (!reacq_in_top_six && ph.count[PH_EXIT_REACQ] != ph_prev.count[PH_EXIT_REACQ])
        lkl_printf("ps5: phw %u:%llu/%llu/%llu\n", PH_EXIT_REACQ,
                   LU(ph.count[PH_EXIT_REACQ] - ph_prev.count[PH_EXIT_REACQ]),
                   LU(ms_of(ph.wall_tsc[PH_EXIT_REACQ] - ph_prev.wall_tsc[PH_EXIT_REACQ])),
                   LU(ms_of(ph.max_tsc[PH_EXIT_REACQ])));
    copy_words(&ph_prev, &ph, sizeof(ph));
}

static void dump_perf(void)
{
    static struct lkl_snap_perf pf;
    static struct k_fault_profile_ext fp;
    lkl_u32 i;

    lkl_zero(&pf, sizeof(pf));
    lkl_vec_perf_get(&pf);
    lkl_printf("ps5: perf entries sys=%llu flt=%llu oth=%llu sum_ms pre=%llu ext=%llu wait=%llu linux=%llu post=%llu\n", LU(pf.entries[0]), LU(pf.entries[1]), LU(pf.entries[2]),
               LU(ms_of(pf.phase_sum[LKL_PERF_PRE])), LU(ms_of(pf.phase_sum[LKL_PERF_EXT])), LU(ms_of(pf.phase_sum[LKL_PERF_LEASE_WAIT])), LU(ms_of(pf.phase_sum[LKL_PERF_LINUX])), LU(ms_of(pf.phase_sum[LKL_PERF_POST])));
    lkl_printf("ps5: perf max_ms pre=%llu ext=%llu wait=%llu linux=%llu post=%llu\n", LU(ms_of(pf.phase_max[LKL_PERF_PRE])), LU(ms_of(pf.phase_max[LKL_PERF_EXT])), LU(ms_of(pf.phase_max[LKL_PERF_LEASE_WAIT])),
               LU(ms_of(pf.phase_max[LKL_PERF_LINUX])), LU(ms_of(pf.phase_max[LKL_PERF_POST])));
    lkl_zero(&fp, sizeof(fp));
    if (lkl_ext_user_fault_profile_snapshot(&fp) == 0) {
        lkl_printf("ps5: fext ms queue=%llu bind=%llu release=%llu tail=%llu total=%llu contended=%llu handoff=%llu/%llums\n", LU(ms_of(fp.queue_cycles)), LU(ms_of(fp.bind_cycles)), LU(ms_of(fp.release_cycles)),
                   LU(ms_of(fp.tail_cycles)), LU(ms_of(fp.total_cycles)), LU(fp.contended_calls), LU(fp.handoff_calls), LU(ms_of(fp.handoff_cycles)));
        for (i = 0; i < 24; i += 8)
            lkl_printf("ps5: fqh %u-%u %llu %llu %llu %llu %llu %llu %llu %llu\n", i, i + 7, LU(fp.queue_hist[i]), LU(fp.queue_hist[i + 1]), LU(fp.queue_hist[i + 2]), LU(fp.queue_hist[i + 3]),
                       LU(fp.queue_hist[i + 4]), LU(fp.queue_hist[i + 5]), LU(fp.queue_hist[i + 6]), LU(fp.queue_hist[i + 7]));
    }
    {   /* where a fault's time goes: fast (< 2^16 cycles, ~41 us) vs slow (slept: page lock / readahead, mmap lock, IO) per handle_mm_fault outcome, the mmap lock wait and the whole fault (kernel ext_user.h LKL_FSPLIT_*) */
        lkl_u64 s[FSPLIT_N];

        lkl_zero(s, sizeof(s));
        if (lkl_ext_user_fault_split_snapshot(s, FSPLIT_N) == FSPLIT_N && (s[16] | s[18]) != 0) {
            lkl_printf("ps5: fsplit mm mf=%llu/%llu ms=%llu/%llu rf=%llu/%llu rs=%llu/%llu vma=%llu/%llu/%llu\n", LU(s[0]), LU(ms_of(s[1])), LU(s[2]), LU(ms_of(s[3])), LU(s[4]),
                       LU(ms_of(s[5])), LU(s[6]), LU(ms_of(s[7])), LU(s[20]), LU(s[21]), LU(s[22]));
            lkl_printf("ps5: fsplit io jf=%llu/%llu js=%llu/%llu lf=%llu/%llu ls=%llu/%llu ff=%llu/%llu fs=%llu/%llu thr_us=%llu\n", LU(s[8]), LU(ms_of(s[9])), LU(s[10]), LU(ms_of(s[11])), LU(s[12]),
                       LU(ms_of(s[13])), LU(s[14]), LU(ms_of(s[15])), LU(s[16]), LU(ms_of(s[17])), LU(s[18]), LU(ms_of(s[19])), LU((1ULL << 16) * 1000 / (P.tsc_khz ? P.tsc_khz : 1)));
        }
    }
}

/* Futex split (guest kernel counters, cumulative since BOOT; the per-class cells are n/avg_us/max_us, cycles = the whole futex handler: the lease-held time for a WAKE and a WAIT that returns
 * -EAGAIN, the sleep included for a WAIT that sleeps), the top issuing threads by comm, and the lease wait/linux time of syscall row 202 from the per-syscall table. */
static struct k_futex fx_now;

static void dump_futex(void)
{
    static const char *const gname[FX_GROUPS] = { "wake", "wait", "requeue", "pi", "other" };
    static const char *const cname[FX_GROUPS][FX_CLASSES] = {
        { "w0", "w1+", "err", "", "" }, { "ret0", "eagain", "timeout", "eintr", "othererr" }, { "ok", "eagain", "err", "", "" }, { "ok", "eagain", "timeout", "err", "" }, { "ok", "err", "", "", "" },
    };
    const lkl_u64 khz = P.tsc_khz ? P.tsc_khz : 1;
    unsigned g, c, i, shown = 0;
    unsigned char taken[FX_ISSUERS];

    if (lkl_futex_acct_snapshot(&fx_now) != 0 || fx_now.version != 1)
        return;
    for (g = 0; g < FX_GROUPS; g++) {
        lkl_u64 tot = 0;

        for (c = 0; c < FX_CLASSES; c++)
            tot += fx_now.n[g][c];
        if (tot == 0)
            continue;
        for (c = 0; c < FX_CLASSES; c += 3) {       /* three cells per line: one lkl_printf = one ring line (< 199 characters) */
            const unsigned c1 = c + 1 < FX_CLASSES ? c + 1 : c, c2 = c + 2 < FX_CLASSES ? c + 2 : c;
            const int h1 = c + 1 < FX_CLASSES, h2 = c + 2 < FX_CLASSES;

            lkl_printf("ps5: fx %s n=%llu %s=%llu/%llu/%llu %s=%llu/%llu/%llu %s=%llu/%llu/%llu (n/avg_us/max_us)\n", gname[g], LU(tot),
                       cname[g][c], LU(fx_now.n[g][c]), LU(fx_now.n[g][c] ? fx_now.cycles[g][c] * 1000 / khz / fx_now.n[g][c] : 0), LU(fx_now.max[g][c] * 1000 / khz),
                       h1 ? cname[g][c1] : "-", LU(h1 ? fx_now.n[g][c1] : 0), LU(h1 && fx_now.n[g][c1] ? fx_now.cycles[g][c1] * 1000 / khz / fx_now.n[g][c1] : 0), LU(h1 ? fx_now.max[g][c1] * 1000 / khz : 0),
                       h2 ? cname[g][c2] : "-", LU(h2 ? fx_now.n[g][c2] : 0), LU(h2 && fx_now.n[g][c2] ? fx_now.cycles[g][c2] * 1000 / khz / fx_now.n[g][c2] : 0), LU(h2 ? fx_now.max[g][c2] * 1000 / khz : 0));
        }
    }
    lkl_printf("ps5: fx flags private=%llu shared=%llu who_over=%llu\n", LU(fx_now.priv), LU(fx_now.shared), LU(fx_now.who_over));
    for (i = 0; i < FX_ISSUERS; i++)
        taken[i] = fx_now.who[i].comm[0] == '\0';
    while (shown < 3) {                                  /* the top 3 issuers by calls, one ring line each (the ring budget went to the lease runs / idle lines) */
        unsigned best = FX_ISSUERS;
        const struct fx_issuer *a;

        for (i = 0; i < FX_ISSUERS; i++)
            if (!taken[i] && (best == FX_ISSUERS || fx_now.who[i].calls > fx_now.who[best].calls))
                best = i;
        if (best == FX_ISSUERS)
            break;
        taken[best] = 1;
        a = &fx_now.who[best];
        shown++;
        lkl_printf("ps5: fx who %.15s calls=%llu wake0=%llu wait=%llu eagain=%llu nonblock_avg_us=%llu all_avg_us=%llu\n", a->comm, LU(a->calls), LU(a->wake0), LU(a->wait_calls), LU(a->wait_eagain),
                   LU(a->nb_calls ? a->nb_cycles * 1000 / khz / a->nb_calls : 0), LU(a->calls ? a->cycles * 1000 / khz / a->calls : 0));
    }
    {   /* per-entry lease wait / lease-held-plus-sleep time of every futex syscall (row 202 of the per-syscall table; cumulative) */
        const struct lkl_vec_sysrow *r = &ss.row[202];

        if (r->n != 0)
            lkl_printf("ps5: fx row202 n=%llu avg_wall_us=%llu avg_lease_wait_us=%llu avg_linux_us=%llu max_wait_us=%llu\n", LU(r->n), LU(r->wall * 1000 / khz / r->n), LU(r->wait * 1000 / khz / r->n),
                       LU(r->linux_c * 1000 / khz / r->n), LU(r->wait_max * 1000 / khz));
    }
}

/*
 * Lease time by slice key (kernel cpu_acct runs: the time the lease owner ran Linux code per syscall number / entry stage, summed over every hold, task switches inside a hold charged to the
 * task that ran): top keys of the last window by time, then the entry stages (the transport: bind / import / export / unbind) and the kernel-thread and idle shares.  n = slices, ms = time.
 */
static struct k_runs rn, rn_prev;

static void dump_runs(void)
{
    lkl_u32 top[8], i, j, k;
    lkl_u64 val[8], v;

    if (lkl_cpu_acct_runs_snapshot(&rn) != 0)
        return;
    for (j = 0; j < 8; j++)
        top[j] = KS_KEYS, val[j] = 0;
    for (i = 0; i < KS_KEYS; i++) {
        v = rn.run_tsc[i] - rn_prev.run_tsc[i];
        if (v == 0)
            continue;
        for (j = 0; j < 8; j++)
            if (v > val[j])
                break;
        if (j == 8)
            continue;
        for (k = 7; k > j; k--)
            top[k] = top[k - 1], val[k] = val[k - 1];
        top[j] = i;
        val[j] = v;
    }
#define RUN_E(m) top[m] < KS_KEYS ? top[m] : 0u, LU(top[m] < KS_KEYS ? rn.segs[top[m]] - rn_prev.segs[top[m]] : 0), LU(top[m] < KS_KEYS ? ms_of(val[m]) : 0)
    lkl_printf("ps5: runs n/ms by key (window): %u:%llu/%llu %u:%llu/%llu %u:%llu/%llu %u:%llu/%llu\n", RUN_E(0), RUN_E(1), RUN_E(2), RUN_E(3));
    lkl_printf("ps5: runsb n/ms by key (window): %u:%llu/%llu %u:%llu/%llu %u:%llu/%llu %u:%llu/%llu\n", RUN_E(4), RUN_E(5), RUN_E(6), RUN_E(7));
#undef RUN_E
#define RUN_D(key) LU(rn.segs[key] - rn_prev.segs[key]), LU(ms_of(rn.run_tsc[key] - rn_prev.run_tsc[key]))
    lkl_printf("ps5: runs2 n/ms fault=%llu/%llu extother=%llu/%llu kthread=%llu/%llu idle=%llu/%llu\n", RUN_D(512), RUN_D(513), RUN_D(514), RUN_D(515));
    lkl_printf("ps5: runs3 n/ms bind=%llu/%llu import=%llu/%llu export=%llu/%llu unbind=%llu/%llu\n", RUN_D(516), RUN_D(517), RUN_D(518), RUN_D(519));
#undef RUN_D
    copy_words(&rn_prev, &rn, sizeof(rn));
}

/*
 * Softirq time per vector (kernel cpu_acct irqs: every softirq action is timed wherever it runs, in irq exit or in ksoftirqd), cumulative since BOOT: n, total ms and the longest action in us.
 * Vectors: 0 HI 1 TIMER 2 NET_TX 3 NET_RX 4 BLOCK 5 IRQ_POLL 6 TASKLET 7 SCHED 8 HRTIMER 9 RCU.  Three lines (each < 199 characters).
 */
static void dump_sirq(void)
{
    static struct k_irq_timer it;
    static const char *const nm[LKL_SNAP_SIRQS] = { "HI", "TIMER", "NET_TX", "NET_RX", "BLOCK", "IRQ_POLL", "TASKLET", "SCHED", "HRTIMER", "RCU" };

    if (lkl_cpu_acct_irqs_snapshot(&it) != 0 || it.version != 1)
        return;
#define SIRQ_E(v) nm[v], LU(it.sirq_count[v]), LU(ms_of(it.sirq_tsc[v])), LU(P.tsc_khz ? it.sirq_max[v] * 1000ull / P.tsc_khz : 0)
    lkl_printf("ps5: sirq n/ms/max_us %s=%llu/%llu/%llu %s=%llu/%llu/%llu %s=%llu/%llu/%llu\n", SIRQ_E(0), SIRQ_E(1), SIRQ_E(2));
    lkl_printf("ps5: sirq n/ms/max_us %s=%llu/%llu/%llu %s=%llu/%llu/%llu %s=%llu/%llu/%llu\n", SIRQ_E(3), SIRQ_E(4), SIRQ_E(5));
    lkl_printf("ps5: sirq n/ms/max_us %s=%llu/%llu/%llu %s=%llu/%llu/%llu\n", SIRQ_E(6), SIRQ_E(7));
    lkl_printf("ps5: sirq n/ms/max_us %s=%llu/%llu/%llu %s=%llu/%llu/%llu\n", SIRQ_E(8), SIRQ_E(9));
#undef SIRQ_E
}

/*
 * Workqueue time per work function (kernel wq_acct.c: the stock workqueue tracepoints), cumulative since BOOT, top rows by wall time: `func` is relative to lkl_cpu_get (resolve with `nm -n
 * lkl-core.elf`, like the stack addresses), n items, wall ms (a blocked item's sleep included), run ms (items that finished without a worker context switch: pure CPU under the lease), max us,
 * sw = items whose worker switched.
 */
static void dump_wq(void)
{
    static struct k_wq wq;
    lkl_u32 top[6], i, j, k;
    lkl_u64 val[6];

    if (lkl_wq_acct_snapshot(&wq) != 0 || wq.version != 1)
        return;
    for (j = 0; j < 6; j++)
        top[j] = WQ_ROWS, val[j] = 0;
    for (i = 0; i < WQ_ROWS; i++) {
        if (wq.row[i].func == 0 || wq.row[i].wall == 0)
            continue;
        for (j = 0; j < 6; j++)
            if (wq.row[i].wall > val[j])
                break;
        if (j == 6)
            continue;
        for (k = 5; k > j; k--)
            top[k] = top[k - 1], val[k] = val[k - 1];
        top[j] = i;
        val[j] = wq.row[i].wall;
    }
    lkl_printf("ps5: wq overflow run=%llu rows=%llu\n", LU(wq.run_overflow), LU(wq.row_overflow));
    for (j = 0; j < 6 && top[j] < WQ_ROWS; j++) {
        const struct wq_row *r = &wq.row[top[j]];

        lkl_printf("ps5: wq %llx n=%llu wall_ms=%llu run_ms=%llu max_us=%llu sw=%llu\n", LU(r->func - P.base), LU(r->n), LU(ms_of(r->wall)), LU(ms_of(r->run)),
                   LU(P.tsc_khz ? r->max * 1000ull / P.tsc_khz : 0), LU(r->n_switched));
    }
}

/*
 * The bind (switch_to_host_task) decomposition, cumulative since BOOT: paths (0 = current is already the task, 1 = the schedule() round trip through a setjmp frame) with the mean cycles of
 * wake_up_process / the schedule() round trip / schedule_tail; the jump split of the round trip (pre = schedule() core up to __switch_to, glue = __switch_to's change_owner + sem_up, post = the
 * longjmp back + sem_down); the schedule() split (jb = after wake_up_process until __schedule() starts, pick = put_prev + pick_next_task, sw = psi / switch_mm / prepare_task_switch up to
 * __switch_to); who `current` was when a bind had to switch; and the exact mean per-stage cycles of every syscall hold (steps: bind import prebody body export unbind; class 0 = body < 65536
 * cycles, 1 = longer).  All TSC cycles.
 */
static void dump_bind(void)
{
    static struct k_switch sw;
    static struct k_bindwhy bw;
    static struct k_steps stp;
    lkl_u32 p, c;

    if (lkl_cpu_acct_switch_steps(&sw) == 0 && sw.version == 1) {
        for (p = 0; p < SW_PATHS; p++)
            if (sw.count[p])
                lkl_printf("ps5: bind path=%u n=%llu mean cycles: wake=%llu sched=%llu tail=%llu\n", p, LU(sw.count[p]), LU(sw.wake_tsc[p] / sw.count[p]), LU(sw.sched_tsc[p] / sw.count[p]),
                           LU(sw.tail_tsc[p] / sw.count[p]));
        if (sw.jump_n)
            lkl_printf("ps5: bind jump n=%llu mean cycles: pre=%llu glue=%llu post=%llu\n", LU(sw.jump_n), LU(sw.jump_pre / sw.jump_n), LU(sw.jump_glue / sw.jump_n), LU(sw.jump_post / sw.jump_n));
    }
    if (lkl_bind_why_snapshot(&bw) == 0 && bw.version == 1) {
        lkl_printf("ps5: bind calls=%llu entry=%llu nonentry=%llu same=%llu fresh=%llu\n", LU(bw.calls), LU(bw.entry_calls), LU(bw.nonentry_calls), LU(bw.same), LU(bw.fresh_child));
        lkl_printf("ps5: bind switched from idle=%llu kthread=%llu parked=%llu other=%llu\n", LU(bw.from_idle), LU(bw.from_kthread), LU(bw.from_parked), LU(bw.from_other));
        if (bw.sched_n)
            lkl_printf("ps5: bind sched n=%llu mean cycles: jb=%llu pick=%llu sw=%llu\n", LU(bw.sched_n), LU(bw.sched_jb / bw.sched_n), LU(bw.sched_pick / bw.sched_n), LU(bw.sched_sw / bw.sched_n));
        lkl_printf("ps5: bind mid switches kthread=%llu parked=%llu idle=%llu other=%llu\n", LU(bw.mid_kthread), LU(bw.mid_parked), LU(bw.mid_idle), LU(bw.mid_other));
        {   /* the __state the entering task had when its bind had to wake it (hex, count): the first six distinct values, then the rest */
            lkl_printf("ps5: bind wake n=%llu state:%llx=%llu %llx=%llu %llx=%llu %llx=%llu %llx=%llu %llx=%llu other=%llu\n", LU(bw.wake_n), LU(bw.wake_state[0].state), LU(bw.wake_state[0].n),
                       LU(bw.wake_state[1].state), LU(bw.wake_state[1].n), LU(bw.wake_state[2].state), LU(bw.wake_state[2].n), LU(bw.wake_state[3].state), LU(bw.wake_state[3].n),
                       LU(bw.wake_state[4].state), LU(bw.wake_state[4].n), LU(bw.wake_state[5].state), LU(bw.wake_state[5].n), LU(bw.wake_state_other));
        }
        for (p = 0; p < 10; p += 4) {         /* the tasks the bind's schedule() ran instead of the bound one (comm=count), 4 per line (comm <= 15 chars: far below the 199 limit) */
            lkl_u32 q;
            const char *nm[4] = { "-", "-", "-", "-" };
            lkl_u64 cn[4] = { 0, 0, 0, 0 };

            for (q = 0; q < 4 && p + q < 10; q++)
                if (bw.mid_comm[p + q].comm[0]) {
                    bw.mid_comm[p + q].comm[15] = 0;
                    nm[q] = bw.mid_comm[p + q].comm;
                    cn[q] = bw.mid_comm[p + q].n;
                }
            if (cn[0] | cn[1] | cn[2] | cn[3])
                lkl_printf("ps5: bind mid %s=%llu %s=%llu %s=%llu %s=%llu\n", nm[0], LU(cn[0]), nm[1], LU(cn[1]), nm[2], LU(cn[2]), nm[3], LU(cn[3]));
        }
        for (p = 0; p < 10; p += 4) {         /* WHO binds (comm=count of the binds that had to switch), 4 per line */
            lkl_u32 q;
            const char *nm[4] = { "-", "-", "-", "-" };
            lkl_u64 cn[4] = { 0, 0, 0, 0 };

            for (q = 0; q < 4 && p + q < 10; q++)
                if (bw.who_comm[p + q].comm[0]) {
                    bw.who_comm[p + q].comm[15] = 0;
                    nm[q] = bw.who_comm[p + q].comm;
                    cn[q] = bw.who_comm[p + q].n;
                }
            if (cn[0] | cn[1] | cn[2] | cn[3])
                lkl_printf("ps5: bind who %s=%llu %s=%llu %s=%llu %s=%llu\n", nm[0], LU(cn[0]), nm[1], LU(cn[1]), nm[2], LU(cn[2]), nm[3], LU(cn[3]));
        }
        if (bw.who_class[0] | bw.who_class[1] | bw.who_class[2] | bw.who_class[3] | bw.who_class[4] | bw.who_class[5])      /* exact, by comm class */
            lkl_printf("ps5: bind whoc lkl=%llu kworker=%llu ksoftirqd=%llu idle_host=%llu rcu=%llu other=%llu\n", LU(bw.who_class[0]), LU(bw.who_class[1]), LU(bw.who_class[2]), LU(bw.who_class[3]),
                       LU(bw.who_class[4]), LU(bw.who_class[5]));
        for (p = 0; p < 5; p++)       /* by the number of task switches the schedule() of the bind went through: 1 = the task was picked first (the machinery alone) */
            if (bw.nsw_n[p])
                lkl_printf("ps5: bind nsw=%s n=%llu mean cycles: tot=%llu valid=%llu jb=%llu pick=%llu sw=%llu\n", p == 0 ? "1" : p == 1 ? "2" : p == 2 ? "3" : p == 3 ? "4-7" : "8+", LU(bw.nsw_n[p]),
                           LU(bw.nsw_tot[p] / bw.nsw_n[p]), LU(bw.nsw_valid[p]), LU(bw.nsw_valid[p] ? bw.nsw_jb[p] / bw.nsw_valid[p] : 0), LU(bw.nsw_valid[p] ? bw.nsw_pick[p] / bw.nsw_valid[p] : 0),
                           LU(bw.nsw_valid[p] ? bw.nsw_sw[p] / bw.nsw_valid[p] : 0));
    }
    if (lkl_cpu_acct_syscall_steps(&stp) == 0 && stp.version == 1) {
        for (c = 0; c < 2; c++)
            if (stp.count[c]) {
                const lkl_u64 n = stp.count[c];

                lkl_printf("ps5: steps cls=%u n=%llu mean cycles: bind=%llu import=%llu prebody=%llu body=%llu export=%llu unbind=%llu\n", c, LU(n), LU(stp.cycles[c][0] / n), LU(stp.cycles[c][1] / n),
                           LU(stp.cycles[c][2] / n), LU(stp.cycles[c][3] / n), LU(stp.cycles[c][4] / n), LU(stp.cycles[c][5] / n));
            }
    }
}

/*
 * The context-switch trace of the guest test `wakecount` (kernel threads.c, LKL_TARGET_SWTRACE): the newest <= 64 switches, printed once per new switch batch.  p = previous task
 * comm:pid/state(hex), n = next task, f = flags (1 bind in flight, 2 prev parked, 4 jump, 8 prev on_rq, 16 next is the bound task, 32 prev inside an entry), +us = since the first line of the batch.
 */
static void dump_swtrace(void)
{
    static struct k_swtrace t;
    static lkl_u64 last_seq;
    lkl_u32 i;

    if (!LKL_TARGET_SWTRACE || lkl_swtrace_snapshot(&t) != 0 || t.version != 1 || t.n == 0 || t.seq == last_seq)
        return;
    last_seq = t.seq;
    for (i = 0; i < t.n; i++) {
        t.rec[i].pc[15] = 0;
        t.rec[i].nc[15] = 0;
        lkl_printf("ps5: swt %llu +%lluus p=%s:%d/%x n=%s:%d/%x f=%x\n", LU(t.seq - t.n + i), LU((t.rec[i].tsc - t.rec[0].tsc) / 1599), t.rec[i].pc, (int)t.rec[i].ppid,
                   (unsigned)t.rec[i].pstate, t.rec[i].nc, (int)t.rec[i].npid, (unsigned)t.rec[i].nstate, (unsigned)t.rec[i].flags);
    }
}

/*
 * Endpoint metadata is copied under the core registry lock. Native td
 * state is deliberately absent: neither that lock nor an endpoint ref pins
 * an exiting FreeBSD thread. Preserve the guest entry/idle/phase diagnostics.
 */
#define LKL_EPT_IDLE_MS 2000ull
static void dump_ept(void)
{
    static struct lkl_ept_probe pr;
    lkl_u32 i, ie = 0;

    if (!LKL_TARGET_EPT_PROBE)
        return;
    lkl_proc_ept_probe(&pr);
    for (i = 0; i < pr.n; i++)
        ie += pr.e[i].in_entry ? 1u : 0u;
    lkl_printf("ps5: ept n=%u in_entry=%u state=unavailable\n", pr.n, ie);
    {   /* an entry that waits for the lease (phase 1) or for its bind (phase 2) for more than LKL_EPT_IDLE_MS: the lease is never held that long (max slice 200 ms): a lost wake */
        lkl_u64 now = prof_tsc();
        lkl_u32 stuck_shown = 0;

        for (i = 0; i < pr.n && stuck_shown < 8; i++) {
            const struct lkl_ept_probe_one *e = &pr.e[i];
            lkl_u64 ms = e->phase_tsc && now > e->phase_tsc ? (now - e->phase_tsc) / 1599000ull : 0;

            if ((e->phase == 1 || e->phase == 2) && ms >= LKL_EPT_IDLE_MS) {
                lkl_printf("ps5: ept stuck %.15s:%d phase=%u(%s) ms=%llu\n", e->comm, (int)e->pid, e->phase, e->phase == 1 ? "lkl_cpu_get" : "bind", LU(ms));
                stuck_shown++;
            }
        }
    }
    {   /* every endpoint that is NOT in an entry and whose last syscall ended more than LKL_EPT_IDLE_MS ago: the guest's own code has run (or its thread slept natively) that long without a Linux entry */
        lkl_u64 now = prof_tsc();
        lkl_u32 idle_shown = 0;

        for (i = 0; i < pr.n && idle_shown < 8; i++) {
            const struct lkl_ept_probe_one *e = &pr.e[i];
            lkl_u64 ms = e->end_tsc && now > e->end_tsc ? (now - e->end_tsc) / 1599000ull : 0;

            if (e->in_entry || e->entries == 0 || ms < LKL_EPT_IDLE_MS)
                continue;
            lkl_printf("ps5: ept idle %.15s:%d ms=%llu entries=%llu last=%llu(%llx %llx %llx)%s\n", e->comm, (int)e->pid, LU(ms), LU(e->entries), LU(e->nr), LU(e->a0), LU(e->a1),
                       LU(e->a2), e->fast ? " fast" : "");
            idle_shown++;
        }
    }
}

/*
 * The microbenchmark thread's per-stage latency (core vec sclat; task comm "sclat"): per class (getpid, read, write, futex, clock_gettime, mmap, munmap, other) the p50/p99 in TSC cycles of
 * each stage of a syscall, for the entries of the last 15 s window.  Stages: pre, gap, lease, bind, import, prebody, body, export, unbind, release, post, tot (see lkl_vec.h).
 */
static void dump_sclat(void)
{
    static struct lkl_vec_sclat h;
    static const char *const cls[LKL_VEC_SCLAT_CLASSES] = { "getpid", "read", "write", "futex", "clock_gettime", "mmap", "munmap", "other" };
    static const char *const stg[LKL_VEC_SCLAT_STAGES] = { "pre", "gap", "lease", "bind", "import", "prebody", "body", "export", "unbind", "release", "post", "tot" };
    lkl_u32 c, s, b, g;
    lkl_u64 p50[LKL_VEC_SCLAT_STAGES], p99[LKL_VEC_SCLAT_STAGES];

    lkl_vec_sclat_take(&h);
    for (c = 0; c < LKL_VEC_SCLAT_CLASSES; c++) {
        if (h.n[c] == 0)
            continue;
        for (s = 0; s < LKL_VEC_SCLAT_STAGES; s++) {
            lkl_u64 acc = 0, n = h.n[c], a50 = (n + 1) / 2, a99 = (n * 99 + 99) / 100;

            p50[s] = p99[s] = 0;
            for (b = 0; b < LKL_VEC_SCLAT_BUCKETS; b++) {
                acc += h.h[c][s][b];
                if (!p50[s] && acc >= a50)
                    p50[s] = lkl_vec_sclat_bucket_mid(b) + 1;           /* +1: 0 means "not reached" */
                if (acc >= a99) {
                    p99[s] = lkl_vec_sclat_bucket_mid(b) + 1;
                    break;
                }
            }
        }
        for (g = 0; g < LKL_VEC_SCLAT_STAGES; g += 4)
            lkl_printf("ps5: sclat %s n=%llu %s=%llu/%llu %s=%llu/%llu %s=%llu/%llu %s=%llu/%llu\n", cls[c], LU(h.n[c]), stg[g], LU(p50[g] - 1),
                       LU(p99[g] - 1), stg[g + 1], LU(p50[g + 1] - 1), LU(p99[g + 1] - 1), stg[g + 2], LU(p50[g + 2] - 1), LU(p99[g + 2] - 1), stg[g + 3], LU(p50[g + 3] - 1), LU(p99[g + 3] - 1));
    }
}

/*
 * The virtio-gpu scanout (dev_gpu_scanout.c), per 15 s window (deltas): flushes / frames committed / pixel bytes copied into the presenter's buffers (a full frame is 4 * w * h bytes: the
 * mean KB per frame against that tells damage-limited from full-frame copies) / SET_SCANOUT_BLOB binds (a bound-source change); and the last RESOURCE_FLUSH rectangle the guest sent and the last
 * rectangle copied (w x h + x + y).  Zero without a scanout.
 */
static void dump_gpu(void)
{
    static struct lkl_gpu_stats gs;
    static lkl_u64 p_fl, p_fr, p_cb, p_bb;
    lkl_u64 fl, fr, cb, bb;

    lkl_dev_gpu_stats(&gs);
    fl = gs.sc_flushes; fr = gs.sc_frames; cb = gs.sc_copy_bytes; bb = gs.sc_blob_binds;
    if (fl == 0 && fr == 0 && bb == 0)
        return;
    lkl_printf("ps5: gpu sc window flushes=%llu frames=%llu copy_mb=%llu avg_kb_frame=%llu blob_binds=%llu | total frames=%llu\n", LU(fl - p_fl), LU(fr - p_fr), LU((cb - p_cb) >> 20),
               LU(fr > p_fr ? ((cb - p_cb) >> 10) / (fr - p_fr) : 0), LU(bb - p_bb), LU(fr));
    lkl_printf("ps5: gpu sc last flush=%llux%llu+%llu+%llu copy=%llux%llu+%llu+%llu\n", LU(gs.sc_last_flush >> 32 & 0xffff), LU(gs.sc_last_flush >> 48), LU(gs.sc_last_flush & 0xffff),
               LU(gs.sc_last_flush >> 16 & 0xffff), LU(gs.sc_last_copy >> 32 & 0xffff), LU(gs.sc_last_copy >> 48), LU(gs.sc_last_copy & 0xffff), LU(gs.sc_last_copy >> 16 & 0xffff));
    p_fl = fl; p_fr = fr; p_cb = cb; p_bb = bb;
}

/* The guest-owned pointer (docs: the visible cursor must be the guest's): UPDATE_CURSORs the device took (last image hash), and what the Wayland presenter did with them: wl_pointer.set_cursor sent
 * (image / hide) or skipped and why.  Printed once a cursor request ever arrived or was skipped; cumulative since BOOT. */
static void dump_cursor(void)
{
    static struct lkl_gpu_stats gs;
    lkl_u64 c[9];

    lkl_dev_gpu_stats(&gs);
    lkl_dev_gpu_wl_cursor_counts(c);
    if (gs.cursor_requests == 0 && gs.sc_cursor_updates == 0 && c[0] == 0)
        return;
    lkl_printf("ps5: gpu cursor requests=%llu updates=%llu hash=%08x | wl seen=%llu sent_image=%llu sent_hide=%llu skip: not_ready=%llu outside=%llu no_serial=%llu no_image=%llu | move sent=%llu skipped=%llu\n", LU(gs.cursor_requests),
               LU(gs.sc_cursor_updates), (unsigned)gs.sc_cursor_hash, LU(c[0]), LU(c[1]), LU(c[2]), LU(c[3]), LU(c[4]), LU(c[5]), LU(c[6]), LU(c[7]), LU(c[8]));
}

/*
 * The guest kernel's memcpy / memset / memmove host ops (core/target/ps5/ps5_mem.{h,c} behind core/host/host_str.c): calls by size class, cumulative since BOOT, and the total bytes.  Every memcpy / memset / memmove /
 * copy_page / clear_page / copy_to_user chunk of Linux ends here; sizes <= 64 are scalar moves, <= 512 a 32-byte loop, above that rep movsq / stosq.
 */
static void dump_mem(void)
{
    static struct lkl_host_mem_stat ms;
    static const char *const nm[3] = { "memcpy", "memset", "memmove" };
    lkl_u32 op;

    lkl_host_mem_stat_get(&ms);
    for (op = 0; op < 3; op++) {
        const unsigned long long *c = ms.calls[op];

        lkl_printf("ps5: mem %s <=8:%llu <=16:%llu <=32:%llu <=64:%llu <=128:%llu <=256:%llu\n", nm[op], LU(c[0]), LU(c[1]), LU(c[2]), LU(c[3]), LU(c[4]), LU(c[5]));
        lkl_printf("ps5: mem %s bytes=%llu <=512:%llu <=1K:%llu <=4K:%llu <=16K:%llu >16K:%llu\n", nm[op], LU(ms.bytes[op]), LU(c[6]), LU(c[7]), LU(c[8]), LU(c[9]), LU(c[10]));
    }
}

/* Percentile of an interval histogram (hist[b] = intervals of b significant bits of TSC cycles): the upper bound of the bucket holding it, in us. */
static lkl_u64 hist_pct_us(const lkl_u64 *h, lkl_u64 total, lkl_u32 pct)
{
    lkl_u64 c = 0, need = (total * pct + 99) / 100;
    lkl_u32 b;

    for (b = 0; b < IDLE_BUCKETS; b++) {
        c += h[b];
        if (c >= need && total)
            return P.tsc_khz ? ((1ull << (b < 63 ? b : 63)) * 1000ull) / P.tsc_khz : 0;
    }
    return 0;
}

/* Lease FREE while a waiter was queued (kernel cpu_acct idle: from the release that left a sleeper or a reservation to the next acquisition), cumulative since BOOT: who 0 = the woken
 * reserved sleeper took it (the hand-off wake latency), 1 = any other thread did (a barging arrival). */
static void dump_idle(void)
{
    static struct k_idle id;

    if (lkl_cpu_acct_idle_snapshot(&id) != 0)
        return;
    lkl_printf("ps5: idle woken n=%llu ms=%llu p50us<=%llu p99us<=%llu (free with a waiter queued until the reserved sleeper owned the lease)\n", LU(id.count[0]), LU(ms_of(id.tsc[0])),
               LU(hist_pct_us(id.hist[0], id.count[0], 50)), LU(hist_pct_us(id.hist[0], id.count[0], 99)));
    lkl_printf("ps5: idle other n=%llu ms=%llu p50us<=%llu p99us<=%llu barges=%llu\n", LU(id.count[1]), LU(ms_of(id.tsc[1])), LU(hist_pct_us(id.hist[1], id.count[1], 50)),
               LU(hist_pct_us(id.hist[1], id.count[1], 99)), LU(id.barges));
}

/* The private futex tables (LKL_BOOT_F_FASTFUTEX), cumulative since BOOT.  fastfx: the wake table, hits = answered "0 woken" without the lease, the refusals by class.  fastfx wait: FUTEX_WAIT
 * whose word differs, or changes during the bounded spin = -EAGAIN without the lease (hits); equal = the caller sleeps (ordinary entry); fault / refused = anything else. */
static void dump_fastfutex(void)
{
    struct lkl_vec_fastfutex_stats f;

    lkl_vec_fastfutex_stats_get(&f);
    if (f.attempts == 0 && f.wait_attempts == 0 && f.yield_attempts == 0)
        return;
    lkl_printf("ps5: fastfx attempts=%llu hits=%llu bitset_hits=%llu refused=%llu nonempty=%llu policy=%llu acct=%llu args=%llu\n", LU(f.attempts), LU(f.hits), LU(f.bitset_hits), LU(f.refused),
               LU(f.nonempty), LU(f.policy), LU(f.acct), LU(f.args));
    lkl_printf("ps5: fastfx wait attempts=%llu hits=%llu equal=%llu fault=%llu refused=%llu\n", LU(f.wait_attempts), LU(f.wait_hits), LU(f.wait_equal), LU(f.wait_fault), LU(f.wait_refused));
    lkl_printf("ps5: fastfx yield attempts=%llu hits=%llu busy=%llu refused=%llu\n", LU(f.yield_attempts), LU(f.yield_hits), LU(f.yield_busy), LU(f.yield_refused));
}

/*
 * Always-on per-syscall stage profile (kernel asm/sysprof.h, `ps5: sysprof`): the difference of two snapshots of the per-syscall stage table, once per stats period, as window MEANS in TSC cycles per call for
 * the top SP_TOP syscalls by transport cost (everything of the call except the lease wait and the Linux body: bind + import + prebody + export + unbind + release) and for every syscall together (nr=480).
 * Per syscall, five lines (each shorter than the log's 200 bytes with worst-case counters): call (n, share of the window's transport in per mille), stage (acq bind import prebody), stage2 (body export
 * unbind release), bind (the bind stage split: sw = switch_to_host_task, post = after it up to the end of the bind stage, pre = the rest), tail (transport, wall, p50 / p99 of the transport histogram as its
 * bucket's upper bound, max since boot).  wall = the vec span of the call (dispatch entry -> return to user mode, `ps5: sys`), so wall minus acq and the kernel stages is the Sony trap, the vec pre/post and
 * the return.  Then the histogram of all calls (`hist`, four lines of six buckets: b = the first bucket, n = the calls per bucket, bucket b's upper bound is 2^(7+b) cycles).  acq includes the real-time lend
 * (`ps5: pri ceiling cycles`), release the unlend (and lkl_sched_park and the lease put).
 */
#define SP_TOP 5u
#define SP_ALL SP_ROWS
static struct k_sysprof sp_cur, sp_prev;
static lkl_u64 sp_wall_prev[SP_ROWS], sp_wn_prev[SP_ROWS], sp_seq, sp_last_ns;

/* The upper bound, in cycles, of the bucket that holds the num/den quantile of a histogram (its own total: a call enters it when its release is known, one hold later than the sums). */
static lkl_u64 sp_quantile(const lkl_u32 *h, lkl_u32 num, lkl_u32 den)
{
    lkl_u64 total = 0, want, acc = 0;
    lkl_u32 b;

    for (b = 0; b < SP_HIST; b++)
        total += h[b];
    if (total == 0)
        return 0;
    want = (total * num + den - 1) / den;
    for (b = 0; b < SP_HIST; b++) {
        acc += h[b];
        if (acc >= want)
            return (lkl_u64)1 << (7 + b);
    }
    return (lkl_u64)1 << (7 + SP_HIST - 1);
}

static lkl_u64 sp_transport(const lkl_u64 *c)
{
    return c[1] + c[2] + c[3] + c[5] + c[6] + c[7];         /* bind import prebody export unbind release */
}

static void sp_row_lines(lkl_u32 id, lkl_u64 n, const lkl_u64 *c, const lkl_u32 *h, lkl_u64 max, lkl_u64 wall, lkl_u64 wn, lkl_u64 share)
{
    const lkl_u64 sw = c[8] / n, post = c[9] / n, bind = c[1] / n;

    lkl_printf("ps5: sysprof call nr=%u n=%llu share=%llu\n", id, LU(n), LU(share));
    lkl_printf("ps5: sysprof stage nr=%u acq=%llu bind=%llu import=%llu prebody=%llu\n", id, LU(c[0] / n), LU(bind), LU(c[2] / n), LU(c[3] / n));
    lkl_printf("ps5: sysprof stage2 nr=%u body=%llu export=%llu unbind=%llu release=%llu park=%llu put=%llu\n", id, LU(c[4] / n), LU(c[5] / n), LU(c[6] / n), LU(c[7] / n), LU(c[12] / n), LU(c[13] / n));
    lkl_printf("ps5: sysprof bind nr=%u sw=%llu post=%llu pre=%llu get=%llu beg=%llu\n", id, LU(sw), LU(post), LU(bind > sw + post ? bind - sw - post : 0), LU(c[10] / n), LU(c[11] / n));
    lkl_printf("ps5: sysprof tail nr=%u transport=%llu wall=%llu p50=%llu p99=%llu max=%llu\n", id, LU(sp_transport(c) / n), LU(wn ? wall / wn : 0), LU(sp_quantile(h, 50, 100)),
               LU(sp_quantile(h, 99, 100)), LU(max));
}

static void dump_sysprof(void)
{
    lkl_u32 top[SP_TOP], hall[SP_HIST], i, j, k, m, b;
    lkl_u64 val[SP_TOP], call[SP_STAGES], n_all = 0, tr_all = 0, wall_all = 0, wn_all = 0, max_all = 0, ms = 0;

    if (lkl_sysprof_snapshot(&sp_cur) != 0 || sp_cur.version != 1 || sp_cur.rows != SP_ROWS)
        return;
    for (k = 0; k < SP_TOP; k++)
        top[k] = SP_ROWS, val[k] = 0;
    for (j = 0; j < SP_STAGES; j++)
        call[j] = 0;
    for (b = 0; b < SP_HIST; b++)
        hall[b] = 0;
    for (i = 0; i < SP_ROWS; i++) {
        const struct sp_row *c = &sp_cur.row[i], *p = &sp_prev.row[i];
        lkl_u64 tr = 0;

        if (c->n <= p->n)
            continue;
        n_all += c->n - p->n;
        for (j = 0; j < SP_STAGES; j++)
            call[j] += c->cyc[j] - p->cyc[j];
        for (b = 0; b < SP_HIST; b++)
            hall[b] += c->hist[b] - p->hist[b];
        if (c->max > max_all)
            max_all = c->max;
        tr = sp_transport(c->cyc) - sp_transport(p->cyc);
        tr_all += tr;
        for (k = 0; k < SP_TOP; k++)
            if (tr > val[k])
                break;
        if (k == SP_TOP)
            continue;
        for (m = SP_TOP - 1; m > k; m--)
            top[m] = top[m - 1], val[m] = val[m - 1];
        top[k] = i;
        val[k] = tr;
    }
    for (i = 0; i < SP_ROWS && i < LKL_VEC_SYS_ROWS; i++) {      /* the vec span of the same calls: its own count and wall, differenced here */
        wall_all += ss.row[i].wall - sp_wall_prev[i];
        wn_all += ss.row[i].n - sp_wn_prev[i];
    }
    if (n_all) {
        if (sp_last_ns)
            ms = (P.last_dump_ns - sp_last_ns) / 1000000ull;
        lkl_printf("ps5: sysprof window seq=%llu ms=%llu calls=%llu\n", LU(++sp_seq), LU(ms), LU(n_all));
        sp_row_lines(SP_ALL, n_all, call, hall, max_all, wall_all, wn_all, 1000);
        for (k = 0; k < SP_TOP; k++) {
            const struct sp_row *c = &sp_cur.row[top[k] < SP_ROWS ? top[k] : 0], *p = &sp_prev.row[top[k] < SP_ROWS ? top[k] : 0];
            lkl_u64 rc[SP_STAGES], wall = 0, wn = 0;
            lkl_u32 rh[SP_HIST];

            if (top[k] >= SP_ROWS)
                break;
            for (j = 0; j < SP_STAGES; j++)
                rc[j] = c->cyc[j] - p->cyc[j];
            for (b = 0; b < SP_HIST; b++)
                rh[b] = c->hist[b] - p->hist[b];
            if (top[k] < LKL_VEC_SYS_ROWS) {
                wall = ss.row[top[k]].wall - sp_wall_prev[top[k]];
                wn = ss.row[top[k]].n - sp_wn_prev[top[k]];
            }
            sp_row_lines(top[k], c->n - p->n, rc, rh, c->max, wall, wn, tr_all ? val[k] * 1000 / tr_all : 0);
        }
        for (b = 0; b < SP_HIST; b += 6)
            lkl_printf("ps5: sysprof hist b=%u n=%llu/%llu/%llu/%llu/%llu/%llu\n", b, LU(hall[b]), LU(hall[b + 1]), LU(hall[b + 2]), LU(hall[b + 3]), LU(hall[b + 4]), LU(hall[b + 5]));
    }
    sp_last_ns = P.last_dump_ns;
    for (i = 0; i < SP_ROWS && i < LKL_VEC_SYS_ROWS; i++) {
        sp_wall_prev[i] = ss.row[i].wall;
        sp_wn_prev[i] = ss.row[i].n;
    }
    copy_words(&sp_prev, &sp_cur, sizeof(sp_cur));
}

/* Everything the sampler prints besides the window lines; the caller is the sampler thread. */
void ps5_prof_dump(void)
{
    ps5_pri_dump();
    dump_sys();
    dump_futex();
    dump_fastfutex();
    dump_keystat();
    dump_runs();
    dump_idle();
    dump_bind();
    dump_sysprof();
    dump_swtrace();
    dump_ept();
    dump_sclat();
    dump_gpu();
    dump_cursor();
#if LKL_TARGET_GPU_PIPE
    lkl_dev_gpu_pipe_dump(P.tsc_khz);
#endif
    dump_mem();
    dump_sirq();
    dump_wq();
    dump_phases();
    dump_perf();
    if (LKL_TARGET_PROF_FT)
        ps5_ft_stats_line();
    if (LKL_TARGET_PROF_BLK)
        dev_blk_profile_line();
    if (LKL_TARGET_PROF_MW)
        ps5_mw_stats_line();
}

#if defined(LKL_PF) && LKL_PF
/* Run in the PF printer after the window closes, so VMA, file and path
 * traversal never run on the vector or guest-kernel poll paths. */
void lkl_pf_cpu_closed(uint64_t w, const struct lkl_pf_record *rows, unsigned count,
                       unsigned *stop)
{
    static char path[PF_PATH_MAX];
    static struct {
        uint64_t start, end;
        uint32_t tgid;
    } seen[PF_MAX_LINES];
    unsigned int i, n = 0;

    (void)w;
    for (i = 0; i < count && n < PF_MAX_LINES; i++) {
        const struct lkl_pf_record *r = &rows[i];
        uint32_t tgid = (uint32_t)r->c;
        lkl_u64 vma[3];
        uint64_t hash;
        unsigned int j;
        if (__atomic_load_n(stop, __ATOMIC_ACQUIRE) ||
            ((i & 4095u) == 4095u && lkl_host_wait_ms(stop, 0, 1) != 2))
            return;

        if ((r->kind != LKL_PF_CPU_PC_ENTRY && r->kind != LKL_PF_CPU_PC_TRAP &&
             (r->kind != LKL_PF_CPU_PC || !(r->b & 1))) || !tgid || !r->a)
            continue;
        for (j = 0; j < n; j++)
            if (seen[j].tgid == tgid && r->a >= seen[j].start && r->a < seen[j].end)
                break;
        if (j != n)
            continue;
        if (__atomic_load_n(stop, __ATOMIC_ACQUIRE))
            return;
        if (lkl_pf_resolve_user_pc(r->tid, (unsigned long)r->a,
                                   path, sizeof(path), vma))
            continue;
        if (__atomic_load_n(stop, __ATOMIC_ACQUIRE))
            return;
        hash = path[0] ? lkl_pf_closed_path(r->t0, path) : 0;
        lkl_pf_closed_rec(LKL_PF_CPU_VMA, tgid, r->t0, r->t0, vma[0], vma[1], vma[2]);
        if (hash)
            lkl_pf_closed_rec(LKL_PF_CPU_VMA_PATH, tgid, r->t0, r->t0, vma[0], vma[1], hash);
        seen[n].start = vma[0];
        seen[n].end = vma[1];
        seen[n++].tgid = tgid;
    }
}

/* Nominal 1 kHz during PF windows; request the kernel poll before
 * walking native endpoints so the holder can answer concurrently. */
static void pf_sample(uint64_t tick, int active)
{
#ifdef LKL_SMP
    unsigned int cpu, ncpus = lkl_ncpus();

    for (cpu = 0; cpu < ncpus; cpu++) {
        struct k_peek p;
        unsigned long owner = 0;

        if (active)
            PF_HB_SAMP(1, cpu, ncpus, NULL, 0);
        if (active && lkl_cpu_lease_peek_cpu((int)cpu, &p) == 0 && p.owner &&
            lkl_host_thread_runstate((void *)(unsigned long)p.owner) == RUNSTATE_RUNNING)
            owner = (unsigned long)p.owner;
        lkl_pf_kpc_request(cpu, owner);
    }
#else
    struct k_peek p;
    unsigned long owner = 0;

    if (active && lkl_cpu_lease_peek(&p) == 0 && p.owner &&
        lkl_host_thread_runstate((void *)(unsigned long)p.owner) == RUNSTATE_RUNNING)
        owner = (unsigned long)p.owner;
    lkl_pf_kpc_request(0, owner);
#endif
    if (active)
        lkl_proc_pf_sample(tick);
}
#endif

static void sampler(void *unused)
{
    lkl_u32 wait_ms = LKL_TARGET_PROFILE_SAMPLE_MS ? LKL_TARGET_PROFILE_SAMPLE_MS : 2u;
#if defined(LKL_PF) && LKL_PF
    uint64_t legacy_next = 0, pf_next = 0;
    int pf_active = 0;
#endif

    (void)unused;
#if defined(LKL_PF) && LKL_PF
    if (!ps5_pf_priority("sampler", 767))
        return;
#endif
    P.last_ns = OPS->time();
    P.last_tsc = prof_tsc();
    P.last_dump_ns = P.last_ns;
    win.start_ns = P.last_ns;
    while (!__atomic_load_n(&P.stop, __ATOMIC_ACQUIRE)) {
        lkl_u64 now;
#if defined(LKL_PF) && LKL_PF
        uint64_t pf_tick = 0;
        uint64_t tsc = prof_tsc();
        uint64_t phase = tsc % PF_PERIOD_TSC;
        int r;

        if (!pf_active && phase >= PF_WINDOW_TSC) {
            uint64_t ticks = PF_PERIOD_TSC - phase;
            uint64_t delay = ticks * 1000000ULL / PF_TSC_KHZ;

            if (delay > 500000000ULL)
                delay = 500000000ULL;
            r = host_wait_ne_timed(&P.stop, 0, delay > 1000000 ? delay : 1000000);
        } else if (pf_active) {
            uint64_t t = lkl_pf_now_ns();

            if (t >= pf_next) {
                if (pf_next && t >= pf_next + 1000000)
                    __atomic_fetch_add(&pf_overruns, (t - pf_next) / 1000000,
                                       __ATOMIC_RELAXED);
                pf_next = t + 1000000;
            }
            r = host_wait_ne_timed(&P.stop, 0, pf_next - t);
        } else {
            r = lkl_host_wait_ms(&P.stop, 0, wait_ms);
        }
#else
        int r = lkl_host_wait_ms(&P.stop, 0, wait_ms);
#endif

        if (r != 2)                         /* stop requested, or the core is DEAD */
            break;
        dev_blk_wlog_tick();
        if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
            continue;
#if defined(LKL_PF) && LKL_PF
        {
            uint64_t tick = lkl_pf_now_ns();
            int active = lkl_pf_on(tick);

            if (active) {
                pf_tick = tick;
                pf_sample(tick, 1);
            } else if (pf_active) {
                /* Clear the kernel PC poll request once; do not walk native
                 * endpoints outside the capture window. */
                pf_sample(tick, 0);
            }
            pf_active = active;
            if (active && (!LKL_TARGET_PROF_SAMPLER || tick < legacy_next)) {
                pf_next = pf_scan_sleep(pf_tick);
                continue;
            }
            if (active)
                legacy_next = tick + (uint64_t)wait_ms * 1000000;
        }
        if (pf_active) {
#endif
#ifdef LKL_SMP
            unsigned cpu, ncpus = lkl_ncpus();

            for (cpu = 0; cpu < ncpus; cpu++) {
                if (LKL_TARGET_PROF_STACKS)
                    drain_holder_samples(cpu);
                take_sample(cpu);
            }
#else
            if (LKL_TARGET_PROF_STACKS)
                drain_holder_samples();
            take_sample();
#endif
#if defined(LKL_PF) && LKL_PF
            pf_next = pf_scan_sleep(pf_tick);
            continue;
        }
#endif
        now = OPS->time();
        if (now - P.last_dump_ns >= LKL_TARGET_STATS_PERIOD_NS) {
            lkl_u64 tsc = prof_tsc(), dns = now - P.last_ns;

            if (dns > 1000000000ull)
                P.tsc_khz = (tsc - P.last_tsc) * 1000000ull / dns;          /* kHz = cycles per ms */
            P.last_ns = now;
            P.last_tsc = tsc;
            P.last_dump_ns = now;
            P.dumps++;
            ps5_prof_dump();
#if defined(LKL_PF) && LKL_PF
            /* Legacy formatting is also sampler work: charge it to the
             * duty limit and sleep before the next scan. */
            pf_next = pf_scan_sleep(now);
            {
                uint64_t after = lkl_pf_now_ns();
                uint64_t delay = pf_next > after ? pf_next - after : 1000000;
                if (host_wait_ne_timed(&P.stop, 0, delay > 1000000 ? delay : 1000000) != 2)
                    break;
            }
#endif
        }
        if (now - win.start_ns >= WINDOW_NS) {
            window_emit();
            window_reset(now);
        }
    }
}

int lkl_target_prof_start(void)
{
    if (P.tid != 0)
        return 0;
    P.base = (lkl_u64)(unsigned long)&lkl_cpu_get;
    P.tsc_khz = 1599000ull;
    P.stop = 0;
#if defined(LKL_PF) && LKL_PF
    __atomic_store_n(&pf_overruns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&pf_stretched_ticks, 0, __ATOMIC_RELAXED);
#endif
#ifdef LKL_SMP
    lkl_zero(P.smp_seen, sizeof(P.smp_seen));
    lkl_zero(P.smp_missed, sizeof(P.smp_missed));
#else
    P.smp_seen = 0;
#endif
    lkl_zero(tab, sizeof(tab));
    lkl_zero(&win, sizeof(win));
#ifdef LKL_SMP
    lkl_zero(token_win, sizeof(token_win));
#endif
    if (LKL_TARGET_PROF_STACKS)
        lkl_cpu_sample_configure((unsigned long)__core_text_start, (unsigned long)__core_code_end);
    P.tid = OPS->thread_create(sampler, (void *)0);
    return P.tid == 0 ? LKL_ENOMEM : 0;
}

int lkl_target_prof_stop(void)
{
    if (P.tid == 0)
        return 0;
    __atomic_store_n(&P.stop, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&P.stop);
    if (lkl_host_thread_join_bounded(P.tid, 100) != 0)
        return LKL_EBUSY;
    P.tid = 0;
    if (LKL_TARGET_PROF_STACKS)
        lkl_cpu_sample_configure(0, 0);
    return 0;
}
