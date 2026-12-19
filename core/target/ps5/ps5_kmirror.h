/*
 * ps5_kmirror.h - the PS5 profiler's mirrors of the kernel's profiling structs (kernel/arch/lkl/include/asm/cpu_acct.h and friends): the long-hold ring, per-key maxima, the bind / switch / wake
 * / swtrace tables and the stack samples.  Layout asserts included.  PS5 only (core/target/ps5 is outside the FreeBSD tier interface inventory; the portable core never includes this).
 */
#ifndef PS5_KMIRROR_H
#define PS5_KMIRROR_H
#include "lease_internal.h"

/* Mirror of the kernel's long-hold table (kernel/arch/lkl/include/asm/cpu_acct.h struct lkl_cpu_acct_longholds: the 32 longest lease holds of at least 2^20 cycles, each with the (key, comm) slices
 * that ran in it, plus the all-time aggregate per (key, comm)).  The size is asserted against the kernel's layout. */
#define LH_HOLDS 32
#define LH_ENTS 12
#define LH_AGG 128
struct lh_ent { lkl_u64 tsc; lkl_u32 key, slices; char comm[16]; };
struct lh_hold { lkl_u64 tsc; lkl_u32 kind, switches, nslices, dropped; lkl_u64 end_tsc; struct lh_ent ent[LH_ENTS]; };
struct lh_agg { lkl_u64 tsc, slices; lkl_u32 key, holds; char comm[16]; };
struct k_longholds { lkl_u64 version, long_count, long_tsc, all_count, all_tsc; struct lh_hold hold[LH_HOLDS]; struct lh_agg agg[LH_AGG]; };
_Static_assert(sizeof(struct lh_ent) == 32 && sizeof(struct lh_hold) == 32 + LH_ENTS * 32 && sizeof(struct lh_agg) == 40, "longholds mirror");
_Static_assert(sizeof(struct k_longholds) == 40 + LH_HOLDS * (32 + LH_ENTS * 32) + LH_AGG * 40, "longholds mirror");

/* Mirrors of kernel/arch/lkl/include/asm/cpu_acct.h: per-key slice maxima + the slow slice ring (struct lkl_cpu_acct_keystat), the holder stack samples (struct lkl_cpu_samples) and the
 * per-phase function timers (struct lkl_cpu_acct_phases).  Sizes asserted against the kernel's layout. */
#define KS_KEYS 520
#define KS_RING 32
struct ks_slow { lkl_u64 run, end_tsc, host_dur, host_ip, host_a, host_b; lkl_u32 key, host_ph; char comm[16]; };
struct k_keystat { lkl_u64 version; lkl_u64 run_max[KS_KEYS]; lkl_u64 slow_n[KS_KEYS]; lkl_u64 ring_n; struct ks_slow ring[KS_RING]; };
_Static_assert(sizeof(struct ks_slow) == 72 && sizeof(struct k_keystat) == 8 + 2 * 8 * KS_KEYS + 8 + KS_RING * 72, "keystat mirror");
/* Mirror of struct lkl_futex_acct (asm/cpu_acct.h): per-op futex accounting of the guest kernel (lkl_cpu_prof_configure bit 1). */
#define FX_GROUPS 5
#define FX_CLASSES 5
#define FX_ISSUERS 48
struct fx_issuer { char comm[16]; lkl_u64 calls, wake0, wait_calls, wait_eagain, cycles, nb_calls, nb_cycles; };
struct k_futex {
    lkl_u64 version;
    lkl_u64 n[FX_GROUPS][FX_CLASSES], cycles[FX_GROUPS][FX_CLASSES], max[FX_GROUPS][FX_CLASSES];
    lkl_u64 priv, shared, who_over;
    struct fx_issuer who[FX_ISSUERS];
};
_Static_assert(sizeof(struct fx_issuer) == 72 && sizeof(struct k_futex) == 8 + 3 * 8 * FX_GROUPS * FX_CLASSES + 24 + FX_ISSUERS * 72, "futex mirror");
/* Mirrors of struct lkl_cpu_acct_runs (lease time run per slice key: syscall nr, 512 fault, 513 ext other, 514 kthread, 515 idle, 516 bind, 517 import, 518 export, 519 unbind) and of
 * struct lkl_cpu_acct_idle (intervals where the lease sat free while a waiter was queued: [0] the woken reserved sleeper took it, [1] another thread did; hist[who][b] by significant bits). */
struct k_runs { lkl_u64 version; lkl_u64 run_tsc[KS_KEYS]; lkl_u64 segs[KS_KEYS]; };
#define IDLE_BUCKETS 40
struct k_idle { lkl_u64 version; lkl_u64 count[2]; lkl_u64 tsc[2]; lkl_u64 hist[2][IDLE_BUCKETS]; lkl_u64 barges; };
_Static_assert(sizeof(struct k_runs) == 8 + 2 * 8 * KS_KEYS && sizeof(struct k_idle) == 8 + 2 * 8 * 2 + 8 * 2 * IDLE_BUCKETS + 8, "runs/idle mirrors");
/* Mirror of struct lkl_wq_acct (asm/cpu_acct.h, wq_acct.c): workqueue time per work function. */
#define WQ_ROWS 48
struct wq_row { lkl_u64 func, n, wall, run, max, n_switched; };
struct k_wq { lkl_u64 version, run_overflow, row_overflow; struct wq_row row[WQ_ROWS]; };
_Static_assert(sizeof(struct wq_row) == 48 && sizeof(struct k_wq) == 24 + WQ_ROWS * 48, "workqueue accounting mirror");
/* Mirrors of struct lkl_cpu_acct_switch / lkl_cpu_acct_steps / lkl_bind_why (asm/cpu_acct.h): the bind decomposition and the exact per-stage sums of every syscall hold. */
#define SW_PATHS 3
struct k_switch { lkl_u64 version, count[SW_PATHS], wake_tsc[SW_PATHS], sched_tsc[SW_PATHS], tail_tsc[SW_PATHS], jump_n, jump_pre, jump_glue, jump_post; };
#define ST_STEPS 6
struct k_steps { lkl_u64 version, count[2], cycles[2][ST_STEPS]; };
struct k_bindwhy { lkl_u64 version, calls, entry_calls, nonentry_calls, same, from_idle, from_kthread, from_parked, from_other, fresh_child, sched_n, sched_jb, sched_pick, sched_sw, nsw_n[5], nsw_tot[5], nsw_valid[5], nsw_jb[5], nsw_pick[5], nsw_sw[5], mid_kthread, mid_parked, mid_idle, mid_other, wake_n, wake_state_other; struct { lkl_u64 state, n; } wake_state[6]; struct { char comm[16]; lkl_u64 n; } mid_comm[10]; struct { char comm[16]; lkl_u64 n; } who_comm[10]; lkl_u64 who_class[6]; };
struct k_swtrace { lkl_u64 version, seq, n; struct { lkl_u64 tsc; char pc[16], nc[16]; lkl_s32 ppid, npid; lkl_u32 pstate, nstate, flags, pad; } rec[64]; };
_Static_assert(sizeof(struct k_swtrace) == (3 + 64 * 8) * 8, "swtrace mirror");
_Static_assert(sizeof(struct k_switch) == (1 + 4 * SW_PATHS + 4) * 8 && sizeof(struct k_steps) == (1 + 2 + 2 * ST_STEPS) * 8 && sizeof(struct k_bindwhy) == (14 + 30 + 4 + 2 + 12 + 30 + 30 + 6) * 8, "bind mirrors");
#define SMP_DEPTH 10
#define SMP_RING 64
struct smp_ent { lkl_u64 tsc; lkl_u64 pc[SMP_DEPTH]; lkl_u32 key, n; char comm[16]; };
struct k_samples { lkl_u64 version, requested, taken, missed, wr; struct smp_ent ring[SMP_RING]; };
_Static_assert(sizeof(struct smp_ent) == 8 + 8 * SMP_DEPTH + 8 + 16 && sizeof(struct k_samples) == 40 + SMP_RING * 112, "samples mirror");
#define PH_SLOTS 136
/* asm/cpu_acct.h enum lkl_cpu_acct_phase: EXIT_REACQ is not guaranteed to
 * rank in the six largest phases, but must be visible while exits happen. */
#define PH_EXIT_REACQ 87u
struct k_phases { lkl_u64 version, count[PH_SLOTS], wall_tsc[PH_SLOTS], off_tsc[PH_SLOTS], max_tsc[PH_SLOTS], max_aux[PH_SLOTS], aux_sum[PH_SLOTS]; };
_Static_assert(sizeof(struct k_phases) == 8 + 6 * 8 * PH_SLOTS, "phases mirror");
/* Mirror of struct lkl_sysprof (kernel/arch/lkl/include/asm/sysprof.h): the always-on per-syscall stage profile summed over the lease tokens.  Stage order: acquire, bind, import, prebody, body,
 * export, unbind, release, then bind_sw, bind_post (parts of bind), pre_get, pre_begin (the two halves of what precedes the switch inside bind), rel_park, rel_put (parts of release) (TSC cycles); hist = log2 buckets of the transport total (bucket b upper bound 2^(7+b) cycles).  tests/lkl_sysprof_host.c checks the two layouts against each other. */
#define SP_ROWS 480
#define SP_STAGES 14
#define SP_HIST 24
struct sp_row { lkl_u64 n, cyc[SP_STAGES], max; lkl_u32 hist[SP_HIST]; };
struct k_sysprof { lkl_u64 version, rows; struct sp_row row[SP_ROWS]; };
_Static_assert(sizeof(struct sp_row) == 8 + 8 * SP_STAGES + 8 + 4 * SP_HIST && sizeof(struct k_sysprof) == 16 + SP_ROWS * sizeof(struct sp_row), "sysprof mirror");

#endif /* PS5_KMIRROR_H */
