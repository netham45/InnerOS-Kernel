/* Host test of the cheap unlend (core/target/ps5/ps5_pri.c unlend_cheap, -DLKL_SMP=1 -DLKL_PRI_CEILING=680).  The reference is a C transcription of the firmware's own path, read from the 10.60 and 13.60
 * images (docs/PS5_UNLEND_CHEAP.md): sched_unlend_prio -> sched_thread_priority -> sched_resched with its peek and admission check.  Random scenarios (priority bands, queued threads, SMT flag, thread state,
 * stats flag, stopped scheduler, capped thread, admission verdict, an earlier TDF_NEEDRESCHED) run through the endpoint's lease-release path (ceiling_end) twice from the same state: with the cheap path off
 * (the reference does everything) and on.  The observable end state must be identical: thread fields, the per-CPU cached priority and pending byte, the context switches taken, the stats accounting.  Mode 3
 * may differ only by dropping a TDF_NEEDRESCHED the call itself raised.  Every call is classified by exactly one counter. */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "ps5_pri.c"                           /* the file under test, statics included */

int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid, struct lkl_host_priority *priority);
unsigned int lkl_host_pri_remote;
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
unsigned long long (*lkl_host_born_hook)(int path, void *creator_td, void *child_td, unsigned long long cookie);
int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }
void lkl_host_threads_each(void (*fn)(void *, const char *, int, void *), void *arg) { (void)fn; (void)arg; }
void *lkl_host_thread_pin(void *td) { return td; }
void lkl_host_thread_unpin(void *proc) { (void)proc; }
struct lkl_host_operations lkl_core_host_ops;
static void *g_cur;
void *lkl_host_curthread(void) { return g_cur; }
static struct lkl_ktask g_kt;
static void *g_ktd;
struct lkl_ktask *vec_ktask_of(void *td) { return td == g_ktd && td != NULL ? &g_kt : NULL; }
int vec_ktask_registered(void *td) { return vec_ktask_of(td) != NULL; }

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static void m_lock(void *td, int o, const char *f, int l) { (void)td; (void)o; (void)f; (void)l; }
static void m_unlock(void *word, int o, const char *f, int l) { (void)word; (void)o; (void)f; (void)l; }

#define TDSZ 0x700
#define RQSZ 0x5000
#define NONE_PRI 0x3feu
#define NCPU 4

/* ---- the universe the firmware model and the code under test both act on ---- */
struct universe {
    unsigned char td[TDSZ];
    unsigned char rq[RQSZ];
    int stats, stopped, cpu;
    unsigned best;                      /* the best queued priority the peek would return when the CPU's summary is nonzero (NONE_PRI = it finds nothing) */
    int summary_nonzero;
    int admit_ok, admit_flag;
    unsigned switches, hooks, stats_accounting, smt_path;
};
static struct universe U;
static unsigned char lock_obj[0x40];

static unsigned short rd16(const unsigned char *t, unsigned long off) { return *(const unsigned short *)(t + off); }
static void wr16(unsigned char *t, unsigned long off, unsigned short v) { *(unsigned short *)(t + off) = v; }
static unsigned rd32(const unsigned char *t, unsigned long off) { return *(const unsigned *)(t + off); }
static void wr32(unsigned char *t, unsigned long off, unsigned v) { *(unsigned *)(t + off) = v; }

static int m_stopped(void) { return U.stopped; }
static int m_admit(void *td, int cpu, unsigned cpu_byte, int *flag)
{
    (void)td; (void)cpu; (void)cpu_byte;
    *flag = U.admit_flag;
    return U.admit_ok;
}
static int m_cpu(void) { return U.cpu; }

/* sched_resched (0x6d19e0): called with the thread lock held (recursive); the runq lock is a no-op in the model */
static void ref_resched(void *tdp)
{
    unsigned char *t = tdp;
    unsigned mine, best;
    int cpu = U.cpu, flag = 0;
    const unsigned pend = ps5_fw(PS5_FW_PS5_OFF_RUNQ_PENDING), cache = ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO);

    if (U.stats && U.rq[pend + (unsigned)cpu])
        U.stats_accounting++;
    U.rq[pend + (unsigned)cpu] = 0;
    mine = rd16(t, PS5_TD_PRIORITY);
    if ((int)rd32(t, PS5_TD_FLAG5A8) < 0 && mine > 0xff)
        mine = 0xff;
    wr16(U.rq, cache + (unsigned long)cpu * 16, rd16(t, PS5_TD_PRIORITY));
    best = U.summary_nonzero ? U.best : NONE_PRI;
    if (best < mine)
        goto preempt;
    if (m_admit(t, cpu, t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)], &flag)) {
        t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)] = (unsigned char)((t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)] & ps5_fw(PS5_FW_PS5_CONST_TD_SCHED_BITS_KEEP)) |
                                                                  ((flag != 0) << ps5_fw(PS5_FW_PS5_CONST_TD_SCHED_BITS_SHIFT)));
        return;
    }
preempt:
    U.switches++;
    t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] &= (unsigned char)~ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT);      /* mi_switch consumes the request */
}

/* sched_thread_priority (0x6d03d0) for the current thread */
static void ref_tprio(unsigned char *t, unsigned np)
{
    unsigned pri = rd16(t, PS5_TD_PRIORITY);

    if (pri == np)
        return;
    if (U.stopped)
        U.hooks++;
    if (rd32(t, PS5_TD_STATE) == ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE)) {
        if (t[ps5_fw(PS5_FW_PS5_OFF_TD_SMT_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_SMT_BIT))
            U.smt_path++;                                       /* the sibling cached-priority path: counted, its effects are not modelled (the cheap path must leave these threads to the kernel) */
        if (rd16(t, PS5_TD_PRIORITY) >= np) {
            wr16(t, PS5_TD_PRIORITY, (unsigned short)np);
            return;
        }
        wr16(t, PS5_TD_PRIORITY, (unsigned short)np);
        t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] |= (unsigned char)ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT);
        ref_resched(t);
        return;
    }
    wr16(t, PS5_TD_PRIORITY, (unsigned short)np);               /* not running: just the store (the RUNQ re-queue is not modelled) */
}

/* sched_unlend_prio (0x6d1480) with prio = NONE */
static void ref_unlend(void *tdp, unsigned prio)
{
    unsigned char *t = tdp;
    unsigned bb = rd16(t, PS5_TD_BASE_PRI), b, np;

    b = (bb & ~(ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_SIZE) - 1u)) == ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_BASE) ? rd16(t, PS5_TD_USER_PRI) : bb;
    wr32(t, PS5_TD_FLAGS, rd32(t, PS5_TD_FLAGS) | (b > prio ? (unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT) : 0));     /* b > prio: the lend branch (never reached with the NONE sentinel in production) */
    if (b <= prio)
        wr32(t, PS5_TD_FLAGS, rd32(t, PS5_TD_FLAGS) & ~(unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT));
    np = b > prio ? prio : b;
    if ((int)rd32(t, PS5_TD_FLAG5A8) < 0 && np > 0xff)
        np = 0xff;
    ref_tprio(t, np);
}

static unsigned long long rng_state = 0x9e3779b97f4a7c15ull;
static unsigned rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return (unsigned)(rng_state >> 16);
}
static int pct(unsigned p) { return rnd() % 100 < p; }

static void scenario(void)
{
    unsigned char *t = U.td;
    unsigned base, user;
    unsigned i;

    memset(&U, 0, sizeof(U));
    for (i = 0; i < RQSZ; i++)
        U.rq[i] = (unsigned char)rnd();                         /* arbitrary stale per-CPU state */
    *(void **)t = lock_obj;
    /* base priority: the timeshare band (unlend target td_user_pri) or any other */
    if (pct(35))
        base = ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_BASE) + rnd() % ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_SIZE);
    else if (pct(3))
        base = PS5_PRI_UNLEND_NONE + rnd() % 8;                 /* the sentinel itself or above: the lend branch of sched_unlend_prio */
    else
        base = 120 + rnd() % 640;
    user = 100 + rnd() % 800;
    wr16(t, PS5_TD_BASE_PRI, (unsigned short)base);
    wr16(t, PS5_TD_USER_PRI, (unsigned short)user);
    wr16(t, PS5_TD_PRIORITY, LKL_PRI_CEILING);                  /* ceiling_end only unlends a thread that is at the ceiling */
    wr32(t, PS5_TD_FLAGS, (pct(80) ? ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT) : 0) | (rnd() & 0xfff0ffeu));
    wr32(t, PS5_TD_STATE, pct(92) ? ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE) : 1u + rnd() % 3);
    if (pct(4))
        wr32(t, PS5_TD_FLAG5A8, 0x80000000u | rnd());
    else
        wr32(t, PS5_TD_FLAG5A8, rnd() & 0x7fffffffu);
    t[ps5_fw(PS5_FW_PS5_OFF_TD_SMT_BYTE)] = (unsigned char)(pct(6) ? ps5_fw(PS5_FW_PS5_CONST_TD_SMT_BIT) | rnd() : rnd() & ~ps5_fw(PS5_FW_PS5_CONST_TD_SMT_BIT));
    t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] = (unsigned char)(pct(30) ? ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT) : 0);
    t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)] = (unsigned char)rnd();
    t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)] = (unsigned char)rnd();
    U.cpu = (int)(rnd() % NCPU);
    U.stats = pct(5);
    U.stopped = pct(3);
    U.summary_nonzero = pct(30);
    for (i = 0; i < NCPU; i++)                                  /* the other CPUs' summaries: zero or nonzero, so reading the wrong CPU's word is caught */
        *(unsigned long long *)(U.rq + (unsigned long)i * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE)) = pct(50) ? 1ull + rnd() : 0;
    *(unsigned long long *)(U.rq + (unsigned long)U.cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE)) = U.summary_nonzero ? 1ull + rnd() : 0;     /* this CPU's summary word */
    /* queued priority: better than, equal to or worse than where the thread lands, or nothing (summary nonzero but the peek filters everything) */
    U.best = pct(15) ? NONE_PRI : (base > 20 && pct(50) ? base - 1 - rnd() % 15 : base + rnd() % 20);
    U.admit_ok = pct(92);
    U.admit_flag = pct(50);
}

static void run(unsigned mode)
{
    g_cur = U.td;
    g_ktd = U.td;
    memset(&g_kt, 0, sizeof(g_kt));
    g_kt.pri_slept = 1;                                         /* the lend this entry made */
    unlend_mode = mode;
    ceiling_end(U.td, 0);
    CHECK(g_kt.pri_slept == 0);
}

int main(void)
{
    static struct lkl_kimports ki;
    static struct universe save, ref, got;
    unsigned long long calls0, it;
    unsigned total_nrdrop = 0;

    CHECK(ps5_fw_bind_golden() == 0);
    memset(&ki, 0, sizeof(ki));
    ki.thread_lock_flags_ = (void *)m_lock;
    ki.mtx_unlock_spin_flags_ = (void *)m_unlock;
    ps5_pri_unlend_override = ref_unlend;
    ps5_pri_resched_override = ref_resched;
    ps5_pri_admit_override = m_admit;
    ps5_pri_stopped_override = m_stopped;
    ps5_pri_runq_override = U.rq;
    ps5_pri_stats_override = &U.stats;
    ps5_pri_curcpu_override = m_cpu;
    ps5_pri_bind(0x1000, &ki);

    /* the default: unset -> the option (default 0 = OFF: the weak stub returns the default passed, and the cheap path is opt-in with ps5_unlend=1 / 3, 2026-12-20) */
    CHECK(unlend_mode == UNLEND_UNSET);
    scenario();
    save = U;
    g_cur = U.td; g_ktd = U.td; memset(&g_kt, 0, sizeof(g_kt)); g_kt.pri_slept = 1;
    ceiling_end(U.td, 0);
    CHECK(unlend_mode == 0);
    CHECK(ucs.calls == 0);                                      /* off by default: the stock sched_unlend_prio ran, the cheap path was never entered */

    for (it = 0; it < 200000; it++) {
        unsigned mode = it % 5 == 0 ? 3 : 1;
        unsigned long long before_calls, before_class;

        scenario();
        save = U;
        unlend_mode = 0;
        U = save;
        calls0 = ucs.calls;
        run(0);
        ref = U;
        CHECK(ucs.calls == calls0);                             /* the kill switch: the cheap path is not even counted */
        U = save;
        before_calls = ucs.calls;
        before_class = ucs.hit + ucs.plain + ucs.fb_stopped + ucs.fb_state + ucs.fb_smt + ucs.fb_stats + ucs.fb_capped + ucs.fb_band + ucs.fb_summary + ucs.fb_admit;
        {
            const unsigned long long nrd = ucs.nrdrop;

            run(mode);
            got = U;
            if (ucs.nrdrop != nrd) {                            /* mode 3 dropped the request it raised: the only allowed difference */
                CHECK((save.td[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT)) == 0);      /* ... and only when the thread had none before */
                CHECK(mode == 3);
                got.td[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] |= (unsigned char)ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT);
                CHECK((ref.td[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT)) != 0);
                total_nrdrop++;
            }
        }
        CHECK(ucs.calls == before_calls + 1);
        CHECK(ucs.hit + ucs.plain + ucs.fb_stopped + ucs.fb_state + ucs.fb_smt + ucs.fb_stats + ucs.fb_capped + ucs.fb_band + ucs.fb_summary + ucs.fb_admit == before_class + 1);   /* classified exactly once */
        if (memcmp(ref.td, got.td, TDSZ) != 0 || memcmp(ref.rq, got.rq, RQSZ) != 0 || ref.switches != got.switches || ref.hooks != got.hooks || ref.stats_accounting != got.stats_accounting ||
            ref.smt_path != got.smt_path) {
            fprintf(stderr, "FAIL iteration %llu mode %u: end states differ (td %d rq %d switches %u/%u hooks %u/%u stats %u/%u smt %u/%u)\n", it, mode, memcmp(ref.td, got.td, TDSZ),
                    memcmp(ref.rq, got.rq, RQSZ), ref.switches, got.switches, ref.hooks, got.hooks, ref.stats_accounting, got.stats_accounting, ref.smt_path, got.smt_path);
            fails++;
            if (fails > 5)
                break;
        }
    }
    /* every outcome class was exercised */
    CHECK(ucs.hit > 1000 && ucs.plain > 0 && ucs.nrdrop > 100);
    CHECK(ucs.fb_stopped > 0 && ucs.fb_state > 0 && ucs.fb_smt > 0 && ucs.fb_stats > 0 && ucs.fb_capped > 0 && ucs.fb_summary > 1000 && ucs.fb_admit > 0);
    CHECK(total_nrdrop == ucs.nrdrop);
    fprintf(stderr, "calls=%llu hit=%llu plain=%llu nrdrop=%llu fb stopped=%llu state=%llu smt=%llu stats=%llu capped=%llu band=%llu summary=%llu admit=%llu\n", ucs.calls, ucs.hit, ucs.plain, ucs.nrdrop,
            ucs.fb_stopped, ucs.fb_state, ucs.fb_smt, ucs.fb_stats, ucs.fb_capped, ucs.fb_band, ucs.fb_summary, ucs.fb_admit);
    if (fails) {
        fprintf(stderr, "ps5_pri_unlend_cheap_host: %d failures\n", fails);
        return 1;
    }
    printf("ps5_pri_unlend_cheap_host: ok\n");
    return 0;
}
