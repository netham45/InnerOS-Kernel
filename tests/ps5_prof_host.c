/* Host test of core/target/ps5/ps5_prof.c (the PS5 profile): the sampler's classification and folding with a mocked lease/host, the window lines, and that EVERY dump line is one lkl_printf shorter
 * than host_log's 200 byte buffer with worst-case counters, and that a dump + window fits the log ring many times over (no loss for a reader that polls once a second). */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "ps5_prof.c"                          /* the file under test, statics included */

struct lkl_keep lkl_keep;
struct lkl_host_operations lkl_core_host_ops;
static lkl_u64 now_ns;
void dev_blk_wlog_tick(void) {}                   /* core/dev/dev_blk.c: the sampler's write-log flush */
#if defined(LKL_PF) && LKL_PF
static unsigned pf_requests[2], pf_proc_samples;
static unsigned long pf_owner[2];
uint64_t lkl_pf_now_ns(void) { return now_ns; }
int lkl_pf_on(uint64_t t) { (void)t; return 1; }
uint64_t lkl_pf_window(uint64_t t) { return t / 1000000000ull; }
void lkl_proc_pf_sample(uint64_t tick) { (void)tick; pf_proc_samples++; }
void lkl_pf_kpc_request(unsigned int nr, unsigned long owner)
{
    pf_requests[nr]++;
    pf_owner[nr] = owner;
}
int lkl_pf_resolve_user_pc(lkl_u32 tid, unsigned long pc, char *buf,
                           unsigned int len, lkl_u64 out[3])
{
    (void)tid; (void)pc; (void)buf; (void)len; (void)out;
    return -1;
}
uint64_t lkl_pf_closed_path(uint64_t t, const char *path) { (void)t; (void)path; return 0; }
void lkl_pf_closed_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                       uint64_t a, uint64_t b, uint64_t c)
{
    (void)kind; (void)tid; (void)t0; (void)t1; (void)a; (void)b; (void)c;
}
int ps5_pf_priority(const char *role, unsigned priority)
{
    (void)role; (void)priority;
    return 1;
}
int host_wait_ne_timed(lkl_u32 *word, lkl_u32 val, lkl_u64 ns)
{
    (void)word; (void)val; (void)ns;
    return 2;
}
#endif
static long long mock_time(void) { return (long long)now_ns; }
char __core_text_start[4096], __core_code_end[1];
static int records, partial, longest;
static long ring_entries;                       /* 118 byte payload entries, like core/host/host_log.c */
static char ring[1 << 16];
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[1024];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    records++;
    if (l == 0 || rec[l - 1] != '\n')
        partial++;
    else if ((int)l - 1 > longest)
        longest = (int)l - 1;
    ring_entries += (l + 117) / 118;
    if (strlen(ring) + l < sizeof(ring) - 1)
        strcat(ring, rec);
    return 0;
}

static unsigned long long big = 1;
static struct k_peek mock_peek;
static int mock_runstate = 4, req_calls, missed_calls;
int lkl_cpu_lease_peek(struct k_peek *o) { *o = mock_peek; return 0; }
#ifdef LKL_SMP
static struct k_peek token_peek[2];
static struct k_samples token_samples[2];
static unsigned req_cpu[2], missed_cpu[2];
static unsigned long req_owner[2];
static lkl_u64 requested_seen[2];

unsigned lkl_ncpus(void) { return 2; }
unsigned long lkl_cpu_owner(int cpu) { return token_peek[cpu].owner; }
int lkl_cpu_lease_peek_cpu(int cpu, struct k_peek *out) { *out = token_peek[cpu]; return 0; }
int lkl_cpu_samples_snapshot_cpu(unsigned cpu, lkl_u64 seen, struct k_samples *out)
{
    requested_seen[cpu] = seen;
    *out = token_samples[cpu];
    return 0;
}
_Bool lkl_cpu_sample_request_cpu(unsigned cpu, unsigned long owner)
{
    req_cpu[cpu]++;
    req_owner[cpu] = owner;
    return 1;
}
void lkl_cpu_sample_missed_cpu(unsigned cpu) { missed_cpu[cpu]++; }
void ps5_pri_rescue_tick_cpu(unsigned cpu, void *td, char cls, unsigned long long held_ms)
{
    (void)cpu; (void)td; (void)cls; (void)held_ms;
}
#endif
int lkl_host_thread_runstate(void *td) { (void)td; return mock_runstate; }
_Bool lkl_cpu_sample_request(void) { req_calls++; return 1; }
void lkl_cpu_sample_missed(void) { missed_calls++; }
void lkl_cpu_sample_configure(unsigned long a, unsigned long b) { (void)a; (void)b; }
int lkl_cpu_get(void) { return 0; }
static struct k_samples mock_smp;
int lkl_cpu_samples_snapshot(struct k_samples *o) { *o = mock_smp; return 0; }
int lkl_host_wait_ms(lkl_u32 *w, lkl_u32 v, lkl_u32 ms) { (void)w; (void)v; (void)ms; return 2; }
void lkl_host_wake(const void *w) { (void)w; }
/* The profiler fixture never launches the sampler. If it does, join through
 * the supplied host op rather than treating an unfinished worker as done. */
int lkl_host_thread_join_bounded(lkl_thread_t tid, lkl_u32 timeout_ms)
{
    (void)timeout_ms;
    return lkl_core_host_ops.thread_join ? lkl_core_host_ops.thread_join(tid) : LKL_EBUSY;
}


void lkl_vec_fastfutex_stats_get(struct lkl_vec_fastfutex_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->attempts = 1000 * big; o->hits = 600 * big; o->bitset_hits = 7; o->refused = 400 * big; o->nonempty = 390 * big; o->policy = 5; o->acct = 3; o->args = 2;
    o->wait_attempts = 5000 * big; o->wait_hits = 3500 * big; o->wait_equal = 1400 * big; o->wait_fault = 1; o->wait_refused = 99;
    o->yield_attempts = 9000 * big; o->yield_hits = 7000 * big; o->yield_busy = 1900 * big; o->yield_refused = 5;
}
static unsigned pri_owner_calls, pri_dump_calls; static char pri_owner_last;
void ps5_pri_note_owner(void *td, char cls) { (void)td; pri_owner_calls++; pri_owner_last = cls; }
void ps5_pri_rescue_tick(void *td, char cls, unsigned long long held_ms) { (void)td; (void)cls; (void)held_ms; }
void ps5_pri_dump(void) { pri_dump_calls++; lkl_printf("ps5: pri cfg elev=0 state=off\n"); }
void lkl_vec_sysstats_get(struct lkl_vec_sysstats *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    for (i = 0; i < LKL_VEC_SYS_ROWS; i++) {
        o->row[i].n = (i + 1) * 100 * big; o->row[i].wall = (i + 1) * 1599000ull * 7 * big; o->row[i].wall_max = (i + 1) * 1599000ull * 3 * big;
        o->row[i].wait = (i + 1) * 1599000ull * big; o->row[i].linux_c = (i + 1) * 1599000ull * 2 * big; o->row[i].slow = i % 7 * big;
        o->row[i].held_n = (i + 1) * 50 * big; o->row[i].held_ns = (i + 1) * 50 * big * 1500; o->row[i].linux_held = (i + 1) * 50 * big * 4000; o->row[i].held_max_ns = 123456789;
    }
    o->slow_n = 40 * big;
    for (i = 0; i < LKL_VEC_SLOW_RING; i++) {
        o->slow[i].tsc = 1599000ull * 1000 * 8000; o->slow[i].wall = 1599000ull * 929; o->slow[i].wait = 1599000ull * 3; o->slow[i].linux_c = 1599000ull * 920; o->slow[i].ext = 1599000ull * 925;
        o->slow[i].pre_post = 1599000ull * 4; o->slow[i].row = 202; o->slow[i].kind = 0;
    }
}
void lkl_vec_perf_get(struct lkl_snap_perf *o)
{
    unsigned i;

    for (i = 0; i < LKL_PERF_PHASES; i++) { o->phase_sum[i] = 1599000ull * 123456789 * big; o->phase_max[i] = 1599000ull * 929; }
    o->entries[0] = 99999999999ull * big; o->entries[1] = 88888888888ull * big; o->entries[2] = 7777777ull * big;
}
int lkl_ext_user_fault_profile_snapshot(struct k_fault_profile_ext *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    o->queue_cycles = 1599000ull * 1234567 * big; o->bind_cycles = 1599000ull * 7654321 * big; o->release_cycles = 1599000ull * 1111 * big; o->tail_cycles = 1599000ull * 222 * big;
    o->total_cycles = 1599000ull * 99999999 * big; o->contended_calls = 123456789ull * big; o->handoff_calls = 4444444ull * big; o->handoff_cycles = 1599000ull * 555 * big;
    for (i = 0; i < 24; i++) o->queue_hist[i] = 987654321ull * (big > 1 ? 100 : 1);
    return 0;
}
int lkl_ext_user_fault_split_snapshot(lkl_u64 *out, unsigned int n)
{
    for (unsigned i = 0; i < n && i < 20; i++)
        out[i] = (i % 2 == 0) ? 100 + i : 1599000ull * (10 + i);
    return 20;
}
int lkl_cpu_acct_keystat_snapshot(struct k_keystat *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    for (i = 0; i < KS_KEYS; i++) { o->run_max[i] = (i * 37 % 521) * 1599000ull * big; o->slow_n[i] = i % 5; }
    o->ring_n = 90 * big;
    for (i = 0; i < KS_RING; i++) {
        o->ring[i].run = 1599000ull * 926; o->ring[i].end_tsc = 1599000ull * 1000 * 8100; o->ring[i].host_dur = 1599000ull * 900; o->ring[i].host_ip = 0xffffffffc0000000ull; o->ring[i].host_a = 0x7fffffffffffull;
        o->ring[i].host_b = 0x123456789abcull; o->ring[i].key = 202; o->ring[i].host_ph = 101; strcpy(o->ring[i].comm, "Isolated Web Co");
    }
    return 0;
}
int lkl_cpu_acct_runs_snapshot(struct k_runs *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    for (i = 0; i < KS_KEYS; i++) { o->run_tsc[i] = (i * 7919ull % 1009) * 1599000ull * 99999ull * big; o->segs[i] = (i * 31ull % 977) * 1000003ull * big; }
    return 0;
}
int lkl_cpu_acct_idle_snapshot(struct k_idle *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    o->count[0] = 987654321ull * big; o->count[1] = 123456789ull * big; o->tsc[0] = 1599000ull * 99999999ull * big; o->tsc[1] = 1599000ull * 55555ull * big; o->barges = 4444444ull * big;
    for (i = 0; i < IDLE_BUCKETS; i++) { o->hist[0][i] = i >= 8 && i <= 17 ? 1000ull * (i - 7) : 0; o->hist[1][i] = i == 12 ? 5 : 0; }
    return 0;
}
int lkl_cpu_acct_irqs_snapshot(struct k_irq_timer *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    for (i = 0; i < LKL_SNAP_SIRQS; i++) { o->sirq_count[i] = 987654321ull * (i + 1) * big; o->sirq_tsc[i] = 1599000ull * 99999999ull * (i + 1) * big; o->sirq_max[i] = 1599ull * 12345678ull * big; }
    return 0;
}
int lkl_wq_acct_snapshot(struct k_wq *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    o->version = 1; o->run_overflow = 3; o->row_overflow = 4;
    for (i = 0; i < WQ_ROWS; i++) { o->row[i].func = 0xffffffffc0000000ull + i * 0x1000; o->row[i].n = 99999999ull * (i + 1) * big; o->row[i].wall = 1599000ull * 99999999ull * (i + 1) * big;
        o->row[i].run = o->row[i].wall / 2; o->row[i].max = 1599ull * 87654321ull * big; o->row[i].n_switched = 12345678ull * big; }
    return 0;
}
int lkl_cpu_acct_switch_steps(struct k_switch *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    for (i = 0; i < SW_PATHS; i++) { o->count[i] = 987654321ull * (i + 1) * big; o->wake_tsc[i] = o->count[i] * 1234; o->sched_tsc[i] = o->count[i] * 2345; o->tail_tsc[i] = o->count[i] * 345; }
    o->jump_n = 123456789ull * big; o->jump_pre = o->jump_n * 900; o->jump_glue = o->jump_n * 300; o->jump_post = o->jump_n * 200;
    return 0;
}
int lkl_cpu_acct_syscall_steps(struct k_steps *o)
{
    unsigned c, i;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    for (c = 0; c < 2; c++) { o->count[c] = 123456789ull * (c + 1) * big; for (i = 0; i < ST_STEPS; i++) o->cycles[c][i] = o->count[c] * (100 + i * 50); }
    return 0;
}
int lkl_sysprof_snapshot(struct k_sysprof *o)
{
    static const unsigned rows[] = { 0, 1, 2, 3, 9, 12, 202, 230, 231, 232, 233, 479 };    /* a dozen busy rows: more than the report's top eight, the last row is the overflow row */
    unsigned r, i, b;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    o->rows = SP_ROWS;
    for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        struct sp_row *w = &o->row[rows[r]];

        w->n = 1000000ull * (r + 1) * big;
        for (i = 0; i < SP_STAGES; i++)
            w->cyc[i] = w->n * (50 + 10 * i + 7 * r);
        w->cyc[8] = w->cyc[1] / 4;                              /* bind_sw and bind_post are parts of bind */
        w->cyc[9] = w->cyc[1] / 2;
        w->max = 987654321ull * big;
        for (b = 0; b < SP_HIST; b++)
            w->hist[b] = (lkl_u32)(w->n / SP_HIST);           /* every bucket non-empty: the longest report */
    }
    return 0;
}
int lkl_bind_why_snapshot(struct k_bindwhy *o)
{
    memset(o, 0, sizeof(*o));
    o->version = 1; o->calls = 987654321ull * big; o->entry_calls = 900000000ull * big; o->nonentry_calls = 87654321ull * big; o->same = 100000000ull * big; o->from_idle = 200000000ull * big;
    o->from_kthread = 3000000ull * big; o->from_parked = 600000000ull * big; o->from_other = 5000ull * big; o->fresh_child = 777ull * big; o->sched_n = 500000000ull * big;
    o->sched_jb = o->sched_n * 300; o->sched_pick = o->sched_n * 700; o->sched_sw = o->sched_n * 400;
    /* the switch-count histogram: bucket 0 (task picked first) with every stamp valid, bucket 1 with half valid, bucket 2 EMPTY (no line), bucket 3 valid = 0 (no division), bucket 4 all valid */
    o->nsw_n[0] = 6000000ull * big; o->nsw_tot[0] = o->nsw_n[0] * 2500; o->nsw_valid[0] = o->nsw_n[0]; o->nsw_jb[0] = o->nsw_valid[0] * 250; o->nsw_pick[0] = o->nsw_valid[0] * 750; o->nsw_sw[0] = o->nsw_valid[0] * 450;
    o->nsw_n[1] = 800000ull * big; o->nsw_tot[1] = o->nsw_n[1] * 20000; o->nsw_valid[1] = o->nsw_n[1] / 2; o->nsw_jb[1] = o->nsw_valid[1] * 12000; o->nsw_pick[1] = o->nsw_valid[1] * 800; o->nsw_sw[1] = o->nsw_valid[1] * 900;
    o->nsw_n[3] = 4000ull * big; o->nsw_tot[3] = o->nsw_n[3] * 90000;
    o->wake_n = 7000300ull * big; o->wake_state_other = 4ull * big; o->mid_kthread = 900000ull * big; o->mid_parked = 120000ull * big; o->mid_idle = 77ull * big; o->mid_other = 3ull * big;
    o->wake_state[0].state = 1; o->wake_state[0].n = 6000000ull * big; o->wake_state[1].state = 2; o->wake_state[1].n = 999996ull * big; o->wake_state[2].state = 0x402; o->wake_state[2].n = 300ull * big;
    strcpy(o->mid_comm[0].comm, "ksoftirqd/0"); o->mid_comm[0].n = 500000ull * big; strcpy(o->mid_comm[1].comm, "kworker/0:1"); o->mid_comm[1].n = 400000ull * big;
    o->who_class[0] = 443000ull * big; o->who_class[1] = 5ull * big; o->who_class[5] = 99ull * big;
    strcpy(o->who_comm[0].comm, "lkl-launcher"); o->who_comm[0].n = 443000ull * big; strcpy(o->who_comm[1].comm, "Xorg"); o->who_comm[1].n = 9ull * big;
    strcpy(o->mid_comm[2].comm, "123456789012345"); o->mid_comm[2].n = 9ull * big; strcpy(o->mid_comm[5].comm, "plasmashell"); o->mid_comm[5].n = 11ull * big;     /* a full 15-char comm; a second line */
    o->nsw_n[4] = 90ull * big; o->nsw_tot[4] = o->nsw_n[4] * 400000; o->nsw_valid[4] = o->nsw_n[4]; o->nsw_jb[4] = o->nsw_valid[4] * 300000; o->nsw_pick[4] = o->nsw_valid[4] * 700; o->nsw_sw[4] = o->nsw_valid[4] * 600;
    return 0;
}
void lkl_proc_ept_probe(struct lkl_ept_probe *o)
{
    memset(o, 0, sizeof(*o));
    o->n = 3;
    o->e[0].pid = 1789; o->e[0].state = 4; o->e[0].in_entry = 0; strcpy(o->e[0].comm, "vkcube");
    o->e[0].entries = 12; o->e[0].nr = 202; o->e[0].a0 = 0x7f001000; o->e[0].a1 = 1; o->e[0].a2 = 0; o->e[0].end_tsc = 1; o->e[0].fast = 1;
    o->e[1].pid = 900; o->e[1].state = 1; o->e[1].in_entry = 0; strcpy(o->e[1].comm, "Xorg");
    o->e[1].entries = 5; o->e[1].nr = 7; o->e[1].a0 = 0x10; o->e[1].a1 = 2; o->e[1].a2 = 0x20; o->e[1].end_tsc = 1;
    o->e[2].pid = 901; o->e[2].state = 1; o->e[2].in_entry = 1; strcpy(o->e[2].comm, "kwin_x11");
    o->e[2].phase = 1; o->e[2].phase_tsc = 1; o->e[0].phase = 4; o->e[1].phase = 4;
}
int lkl_swtrace_snapshot(struct k_swtrace *o)
{
    memset(o, 0, sizeof(*o));
    o->version = 1; o->seq = 1000; o->n = 2;
    o->rec[0].tsc = 1599000; strcpy(o->rec[0].pc, "wakecount"); strcpy(o->rec[0].nc, "ksoftirqd/0"); o->rec[0].ppid = 41; o->rec[0].npid = 12; o->rec[0].pstate = 2; o->rec[0].nstate = 0; o->rec[0].flags = 0x25;
    o->rec[1].tsc = 1599000 + 3198000; strcpy(o->rec[1].pc, "ksoftirqd/0"); strcpy(o->rec[1].nc, "wakecount"); o->rec[1].ppid = 12; o->rec[1].npid = 41; o->rec[1].pstate = 1; o->rec[1].nstate = 2; o->rec[1].flags = 0x14;
    return 0;
}
void lkl_vec_sclat_take(struct lkl_vec_sclat *o)
{
    unsigned c, s;

    memset(o, 0, sizeof(*o));
    for (c = 0; c < LKL_VEC_SCLAT_CLASSES; c++) {
        o->n[c] = 1000u * (c + 1);
        for (s = 0; s < LKL_VEC_SCLAT_STAGES; s++) { o->h[c][s][20 + s] = 900u * (c + 1); o->h[c][s][60 + s] = 99u * (c + 1); o->h[c][s][111] = 1u; }
    }
}
lkl_u64 lkl_vec_sclat_bucket_mid(lkl_u32 b) { return b < 4 ? b : (1ull << (b / 4 + 1)) + (b % 4) * (1ull << (b / 4 - 1)) + (1ull << (b / 4 - 1)) / 2; }
void lkl_dev_gpu_wl_cursor_counts(lkl_u64 out[9]) { out[0] = 12; out[1] = 9; out[2] = 1; out[3] = 0; out[4] = 2; out[5] = 3; out[6] = 4; out[7] = 77; out[8] = 5; }
void lkl_dev_gpu_stats(struct lkl_gpu_stats *o)
{
    memset(o, 0, sizeof(*o));
    o->sc_flushes = 123456789ull * big; o->sc_frames = 98765432ull * big; o->sc_copy_bytes = 8294400ull * 98765432ull * big; o->sc_blob_binds = 555ull * big;
    o->cursor_requests = 40; o->sc_cursor_updates = 12; o->sc_cursor_hash = 0xdeadbeefu;
    o->sc_last_flush = 100ull | 200ull << 16 | 1920ull << 32 | 1080ull << 48; o->sc_last_copy = 0ull | 0ull << 16 | 1920ull << 32 | 1080ull << 48;
}
void lkl_host_mem_stat_get(struct lkl_host_mem_stat *o)
{
    unsigned op, b;

    memset(o, 0, sizeof(*o));
    for (op = 0; op < 3; op++) { o->bytes[op] = 987654321987ull * big; for (b = 0; b < 11; b++) o->calls[op][b] = 98765432198ull * (b + 1) * big; }
}
void ps5_ft_stats_line(void) {}
void dev_blk_profile_line(void) {}
void ps5_mw_stats_line(void) {}
int lkl_futex_acct_snapshot(struct k_futex *o)
{
    unsigned g, c, i;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    for (g = 0; g < FX_GROUPS; g++)
        for (c = 0; c < FX_CLASSES; c++) { o->n[g][c] = (g * 10 + c + 1) * 999999ull * big; o->cycles[g][c] = o->n[g][c] * 1599ull * (c + 2); o->max[g][c] = 1599000ull * (c + 5); }
    o->priv = 123456789012ull; o->shared = 5;
    for (i = 0; i < 20; i++) { snprintf(o->who[i].comm, 16, "llvmpipe-%u", i); o->who[i].calls = 1000000ull * (i + 1); o->who[i].wake0 = 500 * i; o->who[i].wait_calls = 7 * i; o->who[i].wait_eagain = i; o->who[i].cycles = o->who[i].calls * 1599ull * 9; o->who[i].nb_calls = 3 * i + 1; o->who[i].nb_cycles = (3 * i + 1) * 1599ull * 3; }
    return 0;
}
int lkl_cpu_acct_phases_snapshot(struct k_phases *o)
{
    unsigned i;

    memset(o, 0, sizeof(*o));
    o->version = 1;
    for (i = 0; i < PH_SLOTS; i++) { o->count[i] = (i + 1) * 12345ull * big; o->wall_tsc[i] = (i + 1) * 1599000ull * 999 * big; o->max_tsc[i] = (i * 7 % 137) * 1599000ull * 11; }
    return 0;
}

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static void peek(lkl_u64 owner, const char *comm, lkl_u32 key, lkl_u64 sleepers, lkl_u64 ph)
{
    memset(&mock_peek, 0, sizeof(mock_peek));
    mock_peek.owner = owner; mock_peek.sleepers = sleepers; mock_peek.cur_key = key; mock_peek.hostop_ph = ph;
    strncpy(mock_peek.cur_comm, comm, 15);
}

int main(void)
{
    if (ps5_fw_bind_golden() != 0)
        return 2;
    lkl_u32 i;

    P.base = 0x100000; P.tsc_khz = 1599000;
    lkl_keep.state = LKL_STATE_RUNNING;
#if defined(LKL_PF) && LKL_PF
#ifdef LKL_SMP
    token_peek[0].owner = 0x111;
    token_peek[1].owner = 0x222;
    mock_runstate = RUNSTATE_RUNNING;
    pf_sample(100, 1);
    CHECK(pf_requests[0] == 1 && pf_requests[1] == 1 &&
          pf_owner[0] == 0x111 && pf_owner[1] == 0x222 &&
          pf_proc_samples == 1);
    mock_runstate = RUNSTATE_INHIB;
    pf_sample(200, 1);
    CHECK(pf_owner[0] == 0 && pf_owner[1] == 0 && pf_proc_samples == 2);
    pf_sample(300, 0);
    CHECK(pf_owner[0] == 0 && pf_owner[1] == 0 && pf_proc_samples == 2);
    token_peek[0].owner = token_peek[1].owner = 0;
#else
    peek(0x111, "owner", 202, 0, 0);
    mock_runstate = RUNSTATE_RUNNING;
    pf_sample(100, 1);
    CHECK(pf_requests[0] == 1 && pf_owner[0] == 0x111 && pf_proc_samples == 1);
    mock_runstate = RUNSTATE_INHIB;
    pf_sample(200, 1);
    CHECK(pf_owner[0] == 0 && pf_proc_samples == 2);
    pf_sample(300, 0);
    CHECK(pf_owner[0] == 0 && pf_proc_samples == 2);
#endif
    mock_runstate = RUNSTATE_RUNNING;
#endif
#ifdef LKL_SMP
    take_sample(0);                         /* free token never requests a stack */
    token_peek[0].owner = 0x100;
    token_peek[1].owner = 0x200;
    take_sample(1);
    take_sample(0);
    CHECK(req_cpu[0] == 1 && req_cpu[1] == 1 &&
          req_owner[0] == 0x100 && req_owner[1] == 0x200);
    CHECK(win.samples == 3 && win.free_n == 1 && win.r == 2);
    CHECK(token_win[0].samples == 2 && token_win[0].free == 1 &&
          token_win[1].samples == 1 && token_win[1].free == 0);
    for (i = 0; i < 2; i++) {
        token_samples[i].version = 1;
        token_samples[i].wr = i + 1;
        token_samples[i].missed = 2 * i + 1;
        drain_holder_samples(i);
        CHECK(requested_seen[i] == 0 && missed_cpu[i] == 1);
    }
    CHECK(win.r_stack == 3 && win.r_nopoll == 4 &&
          token_win[0].stacks == 1 && token_win[1].stacks == 2);
    drain_holder_samples(1);
    CHECK(requested_seen[1] == 2 && win.r_stack == 3 && win.r_nopoll == 4);
    window_emit();
    CHECK(strstr(ring, "cpu=0 n=2 free=1 R=1 Q=0 B=0 O=0 stk=1 missed_total=1") != NULL);
    CHECK(strstr(ring, "cpu=1 n=1 free=0 R=1 Q=0 B=0 O=0 stk=2 missed_total=3") != NULL);
    window_reset(1);
    CHECK(token_win[0].samples == 0 && token_win[1].stacks == 0);
    token_samples[0].missed = 4;
    drain_holder_samples(0);
    CHECK(requested_seen[0] == 1 && win.r_stack == 0 && win.r_nopoll == 7);
#else
    /* classification and folding; host mock returns a pinned state */
    peek(0, "", 0, 0, 0);
    for (i = 0; i < 10; i++) take_sample();
    CHECK(win.samples == 10 && win.free_n == 10 && win.r == 0);
    peek(0x1234500, "llvmpipe-0", 202, 3, 0);
    mock_runstate = 4;
    for (i = 0; i < 20; i++) take_sample();
    CHECK(win.r == 20 && req_calls == 20 && missed_calls == 30);
    mock_runstate = 1;
    for (i = 0; i < 7; i++) take_sample();
    mock_runstate = 3;
    for (i = 0; i < 4; i++) take_sample();
    mock_runstate = 0;
    take_sample();
    CHECK(win.b == 7 && win.q == 4 && win.o == 1 && win.waiters_sum == 3 * 32);
    CHECK(req_calls == 31);
    {   /* the holder-taken stack samples: class r rows */
        memset(&mock_smp, 0, sizeof(mock_smp));
        mock_smp.version = 1; mock_smp.wr = 5; mock_smp.missed = 17;
        for (i = 0; i < 5; i++) { mock_smp.ring[i].n = 2; mock_smp.ring[i].pc[0] = 0x102000 + i % 2; mock_smp.ring[i].pc[1] = 0x103000; mock_smp.ring[i].key = 202; strcpy(mock_smp.ring[i].comm, "llvmpipe-0"); }
        drain_holder_samples();
        CHECK(win.r_stack == 5 && P.smp_seen == 5 && win.r_nopoll == 17);
        drain_holder_samples();
        CHECK(win.r_stack == 5);                                                   /* consumed once */
    }
    records = longest = partial = 0; ring[0] = 0;
    window_emit();
    CHECK(strstr(ring, "ps5: prof w=0 end n=42 free=10 R=20(stk=5 nopoll=17) Q=4 B=7 O=1 qavg=") != NULL);
    CHECK(strstr(ring, " B n=7 llvmpipe-0:202 ph=0 s=") != NULL);
    CHECK(partial == 0 && records <= 13);
    printf("window: %d records\n", records);
    window_reset(1);
    CHECK(win.window == 1 && win.samples == 0 && win.r_nopoll == 17);
    /* a full table drops and counts */
    for (i = 0; i < TAB + 50; i++) { lkl_u64 one = 0x1000 + i; fold_add('B', "x", i, 0, &one, 1); }
    CHECK(win.tab_full == 50);
#endif

    /* the dump: counters of a long uptime, everything at its widest */
    for (int pass = 0; pass < 2; pass++) {
        big = pass ? 1000000000ull : 1;
        memset(&ss_prev, 0, sizeof(ss_prev)); memset(&ph_prev, 0, sizeof(ph_prev)); slow_sys_seen = slow_seg_seen = 0;
        records = longest = partial = 0; ring_entries = 0; ring[0] = 0;
        ps5_prof_dump();
        printf("dump pass %d: %d records, %ld ring entries, longest line %d\n", pass, records, ring_entries, longest);
        CHECK(partial == 0 && longest < 199);
        CHECK(records > 10 && records <= 181);                                       /* + the ft / mw lines (stubbed here, ~40 real) stays within ~160 lines per 15 s dump (181 = 179 + the two fault-split lines of the fault-time split) */
        CHECK(ring_entries <= 240);                                                 /* a dump per 15 s at most 240 entries (worst-case counters; the sysprof report is about 40 of them) = 960 + a window's 26 per minute, under half of the 2048 of the ring */
        if (pass == 0) {   /* exact lines of the bind switch-count histogram (big == 1 in the first dump) */
            const char *l0 = strstr(ring, "ps5: bind nsw=1 n=6000000 mean cycles: tot=2500 valid=6000000 jb=250 pick=750 sw=450\n");
            const char *l1 = strstr(ring, "ps5: bind nsw=2 n=800000 mean cycles: tot=20000 valid=400000 jb=12000 pick=800 sw=900\n");
            const char *l3 = strstr(ring, "ps5: bind nsw=4-7 n=4000 mean cycles: tot=90000 valid=0 jb=0 pick=0 sw=0\n");
            const char *l4 = strstr(ring, "ps5: bind nsw=8+ n=90 mean cycles: tot=400000 valid=90 jb=300000 pick=700 sw=600\n");

            CHECK(l0 != NULL && l1 != NULL && l3 != NULL && l4 != NULL);
            CHECK(strstr(ring, "ps5: bind mid switches kthread=900000 parked=120000 idle=77 other=3\n") != NULL);
            CHECK(strstr(ring, "ps5: bind wake n=7000300 state:1=6000000 2=999996 402=300 0=0 0=0 0=0 other=4\n") != NULL);
            CHECK(strstr(ring, "ps5: bind mid ksoftirqd/0=500000 kworker/0:1=400000 123456789012345=9 -=0\n") != NULL);
            CHECK(strstr(ring, "ps5: bind who lkl-launcher=443000 Xorg=9 -=0 -=0\n") != NULL);
            CHECK(strstr(ring, "ps5: bind whoc lkl=443000 kworker=5 ksoftirqd=0 idle_host=0 rcu=0 other=99\n") != NULL);
            CHECK(strstr(ring, "ps5: ept n=3 in_entry=1 state=unavailable\n") != NULL && strstr(ring, "ps5: ept spin") == NULL);
            CHECK(strstr(ring, "ps5: ept stuck kwin_x11:901 phase=1(lkl_cpu_get) ms=") != NULL && strstr(ring, "ps5: ept stuck Xorg") == NULL);
            CHECK(strstr(ring, "ps5: ept idle vkcube:1789 ms=") != NULL && strstr(ring, " entries=12 last=202(7f001000 1 0) fast\n") != NULL);
            CHECK(strstr(ring, "ps5: ept idle Xorg:900 ms=") != NULL && strstr(ring, " entries=5 last=7(10 2 20)\n") != NULL);
            CHECK(strstr(ring, "ps5: swt 998 +0us p=wakecount:41/2 n=ksoftirqd/0:12/0 f=25\n") != NULL && strstr(ring, "ps5: swt 999 +2000us p=ksoftirqd/0:12/1 n=wakecount:41/2 f=14\n") != NULL);
            CHECK(strstr(ring, "ps5: bind mid -=0 plasmashell=11 -=0 -=0\n") != NULL);
            CHECK(strstr(ring, "ps5: bind nsw=3 ") == NULL);                              /* an empty bucket prints nothing */
            CHECK(l0 != NULL && l1 != NULL && l3 != NULL && l4 != NULL && l0 < l1 && l1 < l3 && l3 < l4);
            /* the always-on per-syscall stage report: the window header, the top five rows by transport (the overflow row 479 first, rows 12 and below ranked out), the all-calls row 480, the packed histogram */
            CHECK(strstr(ring, "ps5: sysprof window seq=1 ms=0 calls=78000000\n") != NULL);
            CHECK(strstr(ring, "ps5: sysprof call nr=480 n=78000000 share=1000\n") != NULL);
            CHECK(strstr(ring, "ps5: sysprof call nr=479 n=12000000 share=") != NULL && strstr(ring, "ps5: sysprof call nr=233 n=11000000 share=") != NULL);
            CHECK(strstr(ring, "ps5: sysprof stage nr=479 acq=127 bind=137 import=147 prebody=157\n") != NULL);
            CHECK(strstr(ring, "ps5: sysprof stage2 nr=479 body=167 export=177 unbind=187 release=197 park=247 put=257\n") != NULL);
            CHECK(strstr(ring, "ps5: sysprof bind nr=479 sw=34 post=68 pre=35 get=227 beg=237\n") != NULL);
            CHECK(strstr(ring, "ps5: sysprof tail nr=479 transport=1002 wall=") != NULL && strstr(ring, " p50=262144 p99=1073741824 max=987654321\n") != NULL);
            CHECK(strstr(ring, "ps5: sysprof call nr=230 ") != NULL && strstr(ring, "ps5: sysprof call nr=202 ") == NULL && strstr(ring, "ps5: sysprof call nr=3 ") == NULL);
            CHECK(strstr(ring, "ps5: sysprof hist b=0 n=3249996/3249996/3249996/3249996/3249996/3249996\n") != NULL && strstr(ring, "ps5: sysprof hist b=18 n=3249996/3249996/3249996/3249996/3249996/3249996\n") != NULL);
            CHECK(strstr(ring, "ps5: fastfx wait attempts=5000 hits=3500 equal=1400 fault=1 refused=99\n") != NULL);
            CHECK(strstr(ring, "ps5: fastfx yield attempts=9000 hits=7000 busy=1900 refused=5\n") != NULL);
        }
    }
    CHECK(strstr(ring, "ps5: runs n/ms by key (window): ") != NULL && strstr(ring, "ps5: runsb n/ms") != NULL && strstr(ring, "ps5: runs2 n/ms fault=") != NULL && strstr(ring, "ps5: runs3 n/ms bind=") != NULL);
    CHECK(strstr(ring, "ps5: bind path=1 n=") != NULL && strstr(ring, "ps5: bind jump n=") != NULL && strstr(ring, "ps5: bind calls=") != NULL && strstr(ring, "ps5: bind switched from idle=") != NULL && strstr(ring, "ps5: bind sched n=") != NULL && strstr(ring, "ps5: steps cls=0 n=") != NULL);
    CHECK(strstr(ring, "ps5: sclat getpid n=") != NULL && strstr(ring, "ps5: sclat other n=") != NULL && strstr(ring, " tot=") != NULL);
    CHECK(strstr(ring, "ps5: gpu sc window flushes=") != NULL && strstr(ring, "ps5: gpu sc last flush=1920x1080+100+200 copy=1920x1080+0+0") != NULL);
    CHECK(strstr(ring, "ps5: gpu cursor requests=40 updates=12 hash=deadbeef | wl seen=12 sent_image=9 sent_hide=1 skip: not_ready=0 outside=2 no_serial=3 no_image=4 | move sent=77 skipped=5\n") != NULL);
    CHECK(strstr(ring, "ps5: mem memcpy <=8:") != NULL && strstr(ring, "ps5: mem memmove bytes=") != NULL);
    CHECK(strstr(ring, "ps5: sirq n/ms/max_us HI=") != NULL && strstr(ring, "RCU=") != NULL && strstr(ring, "ps5: wq overflow run=3 rows=4") != NULL && strstr(ring, "ps5: wq ") != NULL && strstr(ring, " wall_ms=") != NULL);
    CHECK(strstr(ring, "ps5: idle woken n=") != NULL && strstr(ring, "ps5: idle other n=") != NULL && strstr(ring, " p50us<=") != NULL);
    CHECK(strstr(ring, "ps5: slowsys row=202 kind=0 wall=929ms") != NULL);
    CHECK(pri_owner_calls > 0 && pri_dump_calls == 2 && strstr(ring, "ps5: pri cfg elev=0 state=off") != NULL);
    CHECK(strstr(ring, "ps5: sysfix 9 n=1000000000000 wall_ns=70000 wait_ns=10000 lin_ns=20000 held_n=500000000000 held_ns=1500 blk_ns=1001 max_wall_us=") != NULL);
    CHECK(strstr(ring, "ps5: sysfix 11 n=") != NULL && strstr(ring, "ps5: sysfix 231 n=") != NULL && strstr(ring, "ps5: sysfix 60 n=") != NULL && strstr(ring, "ps5: sysfix 25 n=") != NULL);
    CHECK(strstr(ring, "ps5: slowseg key=202 Isolated_Web_Co ms=926 host=ph101/900ms") != NULL);
    CHECK(strstr(ring, "ps5: perf entries sys=") != NULL && strstr(ring, "ps5: fext ms queue=") != NULL && strstr(ring, "ps5: fqh 16-23 ") != NULL);
    CHECK(strstr(ring, "ps5: fsplit mm mf=100/11 ms=102/13 rf=104/15 rs=106/17 (n/ms: minor and retry handle_mm_fault, fast/slow)\n") != NULL);
    CHECK(strstr(ring, "ps5: fsplit io jf=108/19 js=110/21 lf=112/23 ls=114/25 ff=116/27 fs=118/29 thr_us=40\n") != NULL);
    CHECK(strstr(ring, "ps5: fx wake n=") != NULL && strstr(ring, "ps5: fx wait n=") != NULL && strstr(ring, "w0=") != NULL && strstr(ring, "eagain=") != NULL && strstr(ring, "ps5: fx flags private=123456789012 shared=5") != NULL);
    CHECK(strstr(ring, "ps5: fx who llvmpipe-19 calls=20000000 wake0=9500 ") != NULL && strstr(ring, "ps5: fx who llvmpipe-17 ") != NULL && strstr(ring, "ps5: fx who llvmpipe-16 ") == NULL);
    CHECK(strstr(ring, "ps5: fastfx attempts=") != NULL && strstr(ring, " bitset_hits=7 ") != NULL);
    CHECK(strstr(ring, "ps5: phw ") != NULL && strstr(ring, "ps5: phx ") != NULL && strstr(ring, "ps5: seg max key:ms/slow ") != NULL);
    CHECK(strstr(ring, "ps5: phw 87:") != NULL);
    if (getenv("DUMP")) printf("%s", ring);
    printf("ps5_prof_host: %d failures\n", fails);
    return fails != 0;
}
