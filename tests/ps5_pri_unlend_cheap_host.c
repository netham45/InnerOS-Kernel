/* Host test of the cheap unlend (core/target/ps5/ps5_pri.c unlend_cheap, -DLKL_SMP=1 -DLKL_PRI_CEILING=680).  The reference is a C transcription of the firmware's own path, read from the 10.60 and 13.60
 * images (docs/PS5_UNLEND_CHEAP.md): sched_unlend_prio -> sched_thread_priority -> sched_resched with its peek of the run queue bitmaps and the admission check.
 *
 * 1. Random scenarios (priority bands, queued threads better / equal / worse, the run queue lock held or free, FIFO and RR classes, SMT flag, thread state, stats flag, stopped scheduler, capped
 *    thread, admission verdict, requests already pending) run through the endpoint's lease-release path (ceiling_end) twice from the same state: with the cheap path off (the reference does
 *    everything) and on.  The same preemption is taken, the thread and run queue end the same, and only the reschedule flag differs: the stock path leaves it set, the cheap path leaves what was
 *    pending before (plus its own for a FIFO thread with an equal queued).  Every call is classified by exactly one counter.
 * 2. A thread enqueued on another CPU while the release runs, under x86-TSO: every interleaving of the release's stores, fence and loads with the enqueuer's lock, bitmap stores, read of our
 *    priority and unlock, and with the draining of both store buffers.  A better thread must never be left queued without the kernel tail seeing it or an interrupt being sent.
 * 3. The priority of a thread through a call that sleeps (wake_lend). */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"

static void rq_store(void *p, unsigned long long v, unsigned n);
static unsigned long long rq_load64(const void *p);
static void rq_fence(void);
#define PS5_RQ_STORE8(p, v)  rq_store((void *)(p), (v), 1)
#define PS5_RQ_STORE16(p, v) rq_store((void *)(p), (v), 2)
#define PS5_RQ_LOAD64(p)     rq_load64((const void *)(p))
#define PS5_RQ_FENCE()       rq_fence()
#define PS5_RQ_WAIT          2u                /* every look at the lock word is a point where the other CPU may move */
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

#define TDSZ 0x700
#define RQSZ 0x5000
#define NONE_PRI 0x3feu
#define NCPU 4
#define MTX_FREE 4ull
#define CLASS_RR 2u
#define CLASS_FIFO 0xau
#define CLASS_TS 3u

/* ---- the universe the firmware model and the code under test both act on ---- */
struct universe {
    unsigned char td[TDSZ];
    unsigned char rq[RQSZ];
    unsigned long long lock;            /* the run queue lock word */
    int stats, stopped, cpu;
    int admit_ok, admit_flag;
    unsigned barred[4], nbarred;        /* queued priorities the admission check refuses on this CPU: in the bitmaps, not taken by the peek */
    unsigned switches, tails, hooks, stats_accounting, smt_path;
    int locked;                         /* the thread lock: interrupts and every writer of the reschedule flag are held off */
};
static struct universe U;
static unsigned char lock_obj[0x40];
static void m_lock(void *td, int o, const char *f, int l) { (void)td; (void)o; (void)f; (void)l; CHECK(U.locked == 0); U.locked++; }
static void m_unlock(void *word, int o, const char *f, int l) { (void)word; (void)o; (void)f; (void)l; CHECK(U.locked == 1); U.locked--; }

static unsigned short rd16(const unsigned char *t, unsigned long off) { return *(const unsigned short *)(t + off); }
static void wr16(unsigned char *t, unsigned long off, unsigned short v) { *(unsigned short *)(t + off) = v; }
static unsigned rd32(const unsigned char *t, unsigned long off) { return *(const unsigned *)(t + off); }
static void wr32(unsigned char *t, unsigned long off, unsigned v) { *(unsigned *)(t + off) = v; }
static unsigned long long *cpu_block(int cpu) { return (unsigned long long *)(U.rq + (unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE)); }
static unsigned nr_bit(const unsigned char *t) { return t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] & ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT); }
static void enqueue_bits(int cpu, unsigned pri) { cpu_block(cpu)[0] |= 1ull << (pri >> 6); cpu_block(cpu)[1 + (pri >> 6)] |= 1ull << (pri & 63); }
static int queued_at(unsigned pri) { return (cpu_block(U.cpu)[1 + (pri >> 6)] >> (pri & 63)) & 1; }
static int queued_better(unsigned pri) { unsigned p; for (p = 0; p < pri; p++) if (queued_at(p)) return 1; return 0; }

/* ---- x86-TSO: our store buffer, the other CPU's, and the other CPU's enqueue ---- */
struct store { unsigned char *at; unsigned long long v; unsigned n; };
struct buffer { struct store s[8]; unsigned n; };
static struct {
    int on;
    struct buffer ours, theirs;
    unsigned step;                      /* the enqueuer's next instruction: lock, summary, word, read our priority + interrupt, unlock */
    unsigned pri;                       /* what it enqueues */
    int ipi;
    unsigned char pick[96], wide[96];   /* the choices of this interleaving and how many each had (depth-first over all of them) */
    unsigned depth, len;
} X;

static void drain_one(struct buffer *b)
{
    memcpy(b->s[0].at, &b->s[0].v, b->s[0].n);
    memmove(&b->s[0], &b->s[1], (--b->n) * sizeof(b->s[0]));
}
static void drain(struct buffer *b) { while (b->n) drain_one(b); }
static void push(struct buffer *b, void *at, unsigned long long v, unsigned n) { b->s[b->n].at = at; b->s[b->n].v = v; b->s[b->n].n = n; b->n++; }

static void remote_step(void)
{
    unsigned long long *blk = cpu_block(U.cpu);

    switch (X.step++) {
    case 0: drain(&X.theirs); U.lock = 0x1000; break;                                                        /* locked cmpxchg */
    case 1: push(&X.theirs, &blk[0], blk[0] | 1ull << (X.pri >> 6), 8); break;
    case 2: push(&X.theirs, &blk[1 + (X.pri >> 6)], blk[1 + (X.pri >> 6)] | 1ull << (X.pri & 63), 8); break;
    case 3:                                                                                                  /* the chooser: a strictly better thread interrupts */
        if (X.pri < rd16(U.rq, ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO) + (unsigned long)U.cpu * 16))
            X.ipi = 1;
        break;
    default: push(&X.theirs, &U.lock, MTX_FREE, 8); break;
    }
}
static void remote_finish(void) { while (X.step < 5) remote_step(); drain(&X.theirs); }

static unsigned choose(unsigned n)
{
    if (X.depth == X.len) {
        X.pick[X.len] = 0;
        X.len++;
    }
    X.wide[X.depth] = (unsigned char)n;
    return X.pick[X.depth++];
}
static int next_interleaving(void)
{
    while (X.len && X.pick[X.len - 1] + 1u == X.wide[X.len - 1])
        X.len--;
    if (!X.len)
        return 0;
    X.pick[X.len - 1]++;
    return 1;
}

/* before each of our events the other CPU and both store buffers may advance by any amount */
static void interleave(void)
{
    if (!X.on)
        return;
    for (;;) {
        unsigned can[4], n = 0, what;

        can[n++] = 0;
        if (X.step < 5 && (X.step != 0 || U.lock == MTX_FREE))
            can[n++] = 1;
        if (X.theirs.n)
            can[n++] = 2;
        if (X.ours.n)
            can[n++] = 3;
        what = can[choose(n)];
        if (what == 0)
            return;
        if (what == 1)
            remote_step();
        else
            drain_one(what == 2 ? &X.theirs : &X.ours);
    }
}

static void rq_store(void *p, unsigned long long v, unsigned n)
{
    CHECK(U.locked == 1);
    interleave();
    if (X.on)
        push(&X.ours, p, v, n);
    else
        memcpy(p, &v, n);
}
static unsigned long long rq_load64(const void *p)
{
    CHECK(U.locked == 1);
    interleave();
    return *(const unsigned long long *)p;      /* our buffered stores are the pending byte and the cached priority: never what is loaded */
}
static void rq_fence(void)
{
    interleave();
    drain(&X.ours);
}

static int m_stopped(void) { return U.stopped; }
static int m_admit(void *td, int cpu, unsigned cpu_byte, int *flag)
{
    (void)td; (void)cpu; (void)cpu_byte;
    interleave();
    *flag = U.admit_flag;
    return U.admit_ok;
}
static int m_cpu(void) { return U.cpu; }

/* sched_resched (0x6d19e0): called with the thread lock held (recursive); takes the run queue lock (a locked instruction; spins while the enqueuer holds it) */
static void ref_resched(void *tdp)
{
    unsigned char *t = tdp;
    unsigned mine, best = NONE_PRI, p, i;
    int cpu = U.cpu, flag = 0;
    const unsigned pend = ps5_fw(PS5_FW_PS5_OFF_RUNQ_PENDING), cache = ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO);

    CHECK(U.locked == 1);
    U.tails++;
    interleave();
    if (X.on) {
        drain(&X.ours);
        if (X.step > 0)
            remote_finish();
    }
    if (U.stats && U.rq[pend + (unsigned)cpu])
        U.stats_accounting++;
    U.rq[pend + (unsigned)cpu] = 0;
    mine = rd16(t, PS5_TD_PRIORITY);
    if ((int)rd32(t, PS5_TD_FLAG5A8) < 0 && mine > 0xff)
        mine = 0xff;
    wr16(U.rq, cache + (unsigned long)cpu * 16, rd16(t, PS5_TD_PRIORITY));
    for (p = 0; p < mine && best == NONE_PRI; p++)
        if (queued_at(p)) {
            for (i = 0; i < U.nbarred && U.barred[i] != p; i++)
                ;
            if (i == U.nbarred)
                best = p;
        }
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

/* sched_lend_prio (0x6d03a0) */
static void ref_lend(void *tdp, unsigned prio)
{
    wr32(tdp, PS5_TD_FLAGS, rd32(tdp, PS5_TD_FLAGS) | (unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT));
    ref_tprio(tdp, prio);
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
    unsigned base, user, np;
    unsigned i, n;

    memset(&U, 0, sizeof(U));
    for (i = 0; i < RQSZ; i++)
        U.rq[i] = (unsigned char)rnd();                         /* arbitrary stale per-CPU state */
    for (i = 0; i < NCPU; i++) {                                /* the other CPUs' bitmaps are busy, so reading the wrong CPU's words is caught */
        unsigned w;

        for (w = 0; w < 17; w++)
            cpu_block((int)i)[w] = pct(50) ? (unsigned long long)rnd() << 32 | rnd() : 0;
    }
    *(void **)t = lock_obj;
    /* base priority: the timeshare band (unlend target td_user_pri) or any other; some on the first or last bit of a run queue word */
    if (pct(35))
        base = ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_BASE) + rnd() % ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_SIZE);
    else if (pct(3))
        base = PS5_PRI_UNLEND_NONE + rnd() % 8;                 /* the sentinel itself or above: the lend branch of sched_unlend_prio */
    else
        base = pct(20) ? 64 * (3 + rnd() % 8) + (pct(50) ? 63 : 0) : 120 + rnd() % 640;
    user = 100 + rnd() % 800;
    wr16(t, PS5_TD_BASE_PRI, (unsigned short)base);
    wr16(t, PS5_TD_USER_PRI, (unsigned short)user);
    wr16(t, PS5_TD_PRIORITY, LKL_PRI_CEILING);                  /* ceiling_end only unlends a thread that is at the ceiling */
    wr16(t, PS5_TD_PRI_CLASS, (unsigned short)(pct(70) ? CLASS_RR : pct(70) ? CLASS_FIFO : CLASS_TS));
    wr32(t, PS5_TD_FLAGS, (pct(80) ? ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT) : 0) | (rnd() & 0xfff0ffeu));    /* pending signal, suspension and AST bits among them */
    wr32(t, PS5_TD_STATE, pct(92) ? ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE) : 1u + rnd() % 3);
    if (pct(4))
        wr32(t, PS5_TD_FLAG5A8, 0x80000000u | rnd());
    else
        wr32(t, PS5_TD_FLAG5A8, rnd() & 0x7fffffffu);
    t[ps5_fw(PS5_FW_PS5_OFF_TD_SMT_BYTE)] = (unsigned char)(pct(6) ? ps5_fw(PS5_FW_PS5_CONST_TD_SMT_BIT) | rnd() : rnd() & ~ps5_fw(PS5_FW_PS5_CONST_TD_SMT_BIT));
    t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] = (unsigned char)(rnd() & ~ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT));
    if (pct(30))                                                /* a request already pending: an expired slice, an affinity change, a priority change */
        t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)] |= (unsigned char)ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT);
    t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)] = (unsigned char)rnd();
    t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)] = (unsigned char)rnd();
    U.cpu = (int)(rnd() % NCPU);
    U.stats = pct(5);
    U.stopped = pct(3);
    U.lock = pct(8) ? (0xffffffff9f000000ull + 0x100u * (rnd() % 64)) | (rnd() & 3u) : MTX_FREE;
    /* queued for this CPU: nothing, or threads better than, equal to or worse than where the thread lands, some of them in another word, some the admission check refuses */
    for (i = 0; i < 17; i++)
        cpu_block(U.cpu)[i] = 0;
    np = (base & ~(ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_SIZE) - 1u)) == ps5_fw(PS5_FW_PS5_CONST_PRI_BAND_BASE) ? user : base;
    n = pct(40) ? 0 : 1 + rnd() % 3;
    for (i = 0; i < n; i++) {
        const unsigned how = rnd() % 10;
        int q = (int)np + (how == 0 ? -1 : how == 1 ? -(int)(2 + rnd() % 14) : how == 2 ? -64 - (int)(rnd() % 80) : how <= 5 ? 0 : how == 6 ? 1 : how <= 8 ? 2 + (int)(rnd() % 14) : 64 + (int)(rnd() % 80));

        if (q < 0 || q >= (int)NONE_PRI)
            continue;
        enqueue_bits(U.cpu, (unsigned)q);
        if (pct(15))
            U.barred[U.nbarred++] = (unsigned)q;
    }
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
    ceiling_end(U.td, 0, 0);
    CHECK(g_kt.pri_slept == 0);
    CHECK(g_kt.pri_yield == (nr_bit(U.td) != 0));               /* what the return to user mode will find */
    CHECK(U.locked == 0);
}

static unsigned long long stock_classes(void) { return PRI_SUM(ucs.fb_stopped) + PRI_SUM(ucs.fb_state) + PRI_SUM(ucs.fb_smt) + PRI_SUM(ucs.fb_stats) + PRI_SUM(ucs.fb_capped) + PRI_SUM(ucs.fb_band) + PRI_SUM(ucs.plain); }
static unsigned long long cheap_classes(void) { return PRI_SUM(ucs.hit) + PRI_SUM(ucs.queued) + PRI_SUM(ucs.fb_locked) + PRI_SUM(ucs.fb_better) + PRI_SUM(ucs.fb_admit); }

static void equivalence(void)
{
    static struct universe save, ref, got;
    unsigned long long it, kept_clear = 0, fifo_kept = 0, barred_skips = 0;

    for (it = 0; it < 200000; it++) {
        unsigned long long calls0, stock0, cheap0, yield0, locked0, better0, admit0, hit0, queued0;
        unsigned np, pending;
        const unsigned nrb = (unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_NR_BIT), nrat = (unsigned)ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE);

        scenario();
        save = U;
        pending = nr_bit(save.td) != 0;
        calls0 = PRI_SUM(ucs.calls);
        run(0);
        ref = U;
        CHECK(PRI_SUM(ucs.calls) == calls0);                             /* the kill switch: the cheap path is not even counted */
        U = save;
        calls0 = PRI_SUM(ucs.calls); stock0 = stock_classes(); cheap0 = cheap_classes(); yield0 = PRI_SUM(ucs.yield);
        locked0 = PRI_SUM(ucs.fb_locked); better0 = PRI_SUM(ucs.fb_better); admit0 = PRI_SUM(ucs.fb_admit); hit0 = PRI_SUM(ucs.hit); queued0 = PRI_SUM(ucs.queued);
        run(1);
        got = U;
        CHECK(PRI_SUM(ucs.calls) == calls0 + 1);
        CHECK(stock_classes() + cheap_classes() == stock0 + cheap0 + 1);   /* classified exactly once */
        CHECK(PRI_SUM(ucs.yield) == yield0 + (nr_bit(got.td) != 0));
        np = rd16(ref.td, PS5_TD_PRIORITY);
        if (cheap_classes() != cheap0) {
            const int owned = save.lock != MTX_FREE;
            int better, equal, any, want_nr;

            U = save;
            better = queued_better(np);
            equal = queued_at(np);
            any = cpu_block(U.cpu)[0] != 0;
            U = got;
            CHECK(PRI_SUM(ucs.fb_locked) - locked0 == (unsigned)owned);
            CHECK(PRI_SUM(ucs.fb_better) - better0 == (unsigned)(!owned && better));
            CHECK(PRI_SUM(ucs.fb_admit) - admit0 == (unsigned)(!owned && !better && !save.admit_ok));
            CHECK(PRI_SUM(ucs.queued) - queued0 == (unsigned)(!owned && !better && save.admit_ok && any));
            CHECK(PRI_SUM(ucs.hit) - hit0 == (unsigned)(!owned && !better && save.admit_ok && !any));
            CHECK(got.tails == (unsigned)(owned || better || !save.admit_ok));     /* the kernel's tail only when it can decide to switch */
            want_nr = (got.switches ? 0 : (int)pending) || ((rd16(save.td, PS5_TD_PRI_CLASS) & 8u) && equal);
            CHECK((nr_bit(got.td) != 0) == want_nr);
            CHECK((nr_bit(ref.td) != 0) == !ref.switches);     /* the stock path leaves its request whenever it keeps the thread */
            kept_clear += !want_nr && !got.switches;
            fifo_kept += !pending && want_nr;
            barred_skips += better && !got.switches;
            got.td[nrat] = (unsigned char)((got.td[nrat] & ~nrb) | (ref.td[nrat] & nrb));  /* compared above */
        }
        if (memcmp(ref.td, got.td, TDSZ) != 0 || memcmp(ref.rq, got.rq, RQSZ) != 0 || ref.switches != got.switches || ref.hooks != got.hooks || ref.stats_accounting != got.stats_accounting ||
            ref.smt_path != got.smt_path) {
            fprintf(stderr, "FAIL iteration %llu: end states differ (td %d rq %d switches %u/%u hooks %u/%u stats %u/%u smt %u/%u)\n", it, memcmp(ref.td, got.td, TDSZ),
                    memcmp(ref.rq, got.rq, RQSZ), ref.switches, got.switches, ref.hooks, got.hooks, ref.stats_accounting, got.stats_accounting, ref.smt_path, got.smt_path);
            fails++;
        }
        if (fails > 5)
            return;
    }
    /* every outcome was exercised */
    CHECK(PRI_SUM(ucs.hit) > 1000 && PRI_SUM(ucs.queued) > 1000 && PRI_SUM(ucs.plain) > 0 && kept_clear > 1000 && fifo_kept > 100 && barred_skips > 10);
    CHECK(PRI_SUM(ucs.fb_stopped) > 0 && PRI_SUM(ucs.fb_state) > 0 && PRI_SUM(ucs.fb_smt) > 0 && PRI_SUM(ucs.fb_stats) > 0 && PRI_SUM(ucs.fb_capped) > 0 && PRI_SUM(ucs.fb_locked) > 1000 && PRI_SUM(ucs.fb_better) > 1000 && PRI_SUM(ucs.fb_admit) > 0);
    fprintf(stderr, "calls=%llu hit=%llu queued=%llu plain=%llu yield=%llu fb stopped=%llu state=%llu smt=%llu stats=%llu capped=%llu band=%llu locked=%llu better=%llu admit=%llu\n", PRI_SUM(ucs.calls), PRI_SUM(ucs.hit),
            PRI_SUM(ucs.queued), PRI_SUM(ucs.plain), PRI_SUM(ucs.yield), PRI_SUM(ucs.fb_stopped), PRI_SUM(ucs.fb_state), PRI_SUM(ucs.fb_smt), PRI_SUM(ucs.fb_stats), PRI_SUM(ucs.fb_capped), PRI_SUM(ucs.fb_band), PRI_SUM(ucs.fb_locked), PRI_SUM(ucs.fb_better), PRI_SUM(ucs.fb_admit));
}

/* A thread at the ceiling (default priority 740, RR) releases while another CPU enqueues `pri` for its CPU; `equal` = a 740 thread was queued already. */
static unsigned long long race(unsigned pri, int equal, unsigned mode)
{
    unsigned long long paths = 0, lost = 0;

    memset(&X, 0, sizeof(X));
    do {
        memset(&U, 0, sizeof(U));
        *(void **)U.td = lock_obj;
        wr16(U.td, PS5_TD_BASE_PRI, 740);
        wr16(U.td, PS5_TD_USER_PRI, 740);
        wr16(U.td, PS5_TD_PRIORITY, LKL_PRI_CEILING);
        wr16(U.td, PS5_TD_PRI_CLASS, CLASS_RR);
        wr32(U.td, PS5_TD_FLAGS, (unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT));
        wr32(U.td, PS5_TD_STATE, (unsigned)ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE));
        U.cpu = 1;
        U.lock = MTX_FREE;
        U.admit_ok = 1;
        wr16(U.rq, ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO) + 16, LKL_PRI_CEILING);
        if (equal)
            enqueue_bits(U.cpu, 740);
        X.pri = pri;
        X.step = 0;
        X.ipi = 0;
        X.ours.n = X.theirs.n = 0;
        X.depth = 0;
        X.on = 1;
        run(mode);
        interleave();
        X.on = 0;
        drain(&X.ours);
        remote_finish();
        paths++;
        lost += pri < 740 && !X.ipi && !U.switches;            /* nobody will run it before this thread blocks or its slice ends */
        CHECK(nr_bit(U.td) == 0 || mode == 0);
    } while (next_interleaving() && paths < 3000000 && !fails);
    if (lost) {
        fprintf(stderr, "FAIL enqueue of %u (equal queued %d, mode %u): %llu of %llu interleavings lose the preemption\n", pri, equal, mode, lost, paths);
        fails++;
    }
    CHECK(paths < 3000000);
    return paths;
}

/* A guest thread of base priority `base` in user mode on an idle machine. */
static void computing(unsigned base)
{
    memset(&U, 0, sizeof(U));
    *(void **)U.td = lock_obj;
    wr16(U.td, PS5_TD_BASE_PRI, (unsigned short)base);
    wr16(U.td, PS5_TD_USER_PRI, (unsigned short)base);
    wr16(U.td, PS5_TD_PRIORITY, (unsigned short)base);
    wr16(U.td, PS5_TD_PRI_CLASS, CLASS_RR);
    wr32(U.td, PS5_TD_STATE, (unsigned)ps5_fw(PS5_FW_HELPERS_THREAD_RUNNING_STATE));
    U.cpu = 1;
    U.lock = MTX_FREE;
    U.admit_ok = 1;
    g_cur = g_ktd = U.td;
    memset(&g_kt, 0, sizeof(g_kt));
    unlend_mode = 1;
}
static unsigned at(void) { return rd16(U.td, PS5_TD_PRIORITY); }
static unsigned lent(void) { return rd32(U.td, PS5_TD_FLAGS) & (unsigned)ps5_fw(PS5_FW_PS5_CONST_TD_FLAGS_LENT); }

/* 3. A call that sleeps: the thread holds its token at 680, sleeps and wakes at 739, holds its token at 680 again and computes at 740. */
static void sleeping(void)
{
    void (*pri)(int) = lkl_core_host_ops.sleep_pri;
    const unsigned long long held = PRI_SUM(ce.lent) - PRI_SUM(ce.ended), relent0 = PRI_SUM(ce.relent);
    unsigned n;

    CHECK(LKL_PRI_WAKE == 739 && wake_mode == UNLEND_UNSET);
    computing(740);
    enqueue_bits(1, 740);                                       /* a computing thread waits for this CPU */
    pri(6);
    CHECK(at() == 680 && lent() && g_kt.pri_slept == 4);
    for (n = 0; n < 3; n++) {                                   /* it may sleep more than once in a call: one lend for all of it */
        pri(8);
        CHECK(at() == 739 && lent() && g_kt.pri_slept == 12 && U.tails == 0 && !nr_bit(U.td));
        pri(6);
        CHECK(at() == 680 && lent() && g_kt.pri_slept == 4);
    }
    CHECK(rd16(U.td, PS5_TD_BASE_PRI) == 740 && rd16(U.td, PS5_TD_USER_PRI) == 740 && PRI_SUM(ce.relent) == relent0);
    pri(7);
    CHECK(at() == 740 && !lent() && g_kt.pri_slept == 0 && wake_mode == 1);
    CHECK(PRI_SUM(ce.lent) - PRI_SUM(ce.ended) == held);

    computing(740);                                             /* it dies in its sleep: the end of the entry ends the lend, no user code runs with it */
    enqueue_bits(1, 740);
    pri(6); pri(8);
    lkl_host_pri_hook(U.td, LKL_PRI_ROLE_LEAVE);
    CHECK(at() == 740 && !lent() && g_kt.pri_slept == 0);

    for (n = 0; n < 4; n++) {                                   /* real-time guests are better than 739 already; niced and idle ones go to the end of their line */
        static const unsigned bases[] = { 711, 719, 759, 765 };

        computing(bases[n]);
        enqueue_bits(1, 740);
        pri(6); pri(8);
        CHECK(at() == bases[n] && !lent() && g_kt.pri_slept == 0);
    }

    computing(740);                                             /* a computing thread waits, and those that wake first have had their half: this one, with what it ran itself, wakes as an equal */
    enqueue_bits(1, 740);
    wake_line[1].l = (struct lkl_wake_line){ __builtin_ia32_rdtsc() - LKL_WAKE_TSC / 2, LKL_WAKE_TSC / 4 };
    pri(6); pri(8);
    CHECK(at() == 739 && g_kt.pri_woke == 0);
    pri(6);
    CHECK(g_kt.pri_woke != 0);
    g_kt.pri_woke -= LKL_WAKE_TSC / 3;
    pri(8);
    CHECK(at() == 740 && !lent() && g_kt.pri_slept == 0 && g_kt.pri_woke == 0);
    computing(740);                                             /* a sleep of another kind: it wakes as an equal, what it ran is charged, and the sleep itself is not */
    enqueue_bits(1, 740);
    wake_line[1].l = (struct lkl_wake_line){ __builtin_ia32_rdtsc(), 0 };
    pri(6); pri(8); pri(6);
    g_kt.pri_woke -= LKL_WAKE_TSC / 3;
    pri(9);
    CHECK(at() == 740 && !lent() && g_kt.pri_slept == 0 && g_kt.pri_woke == 0 && wake_line[1].l.used >= LKL_WAKE_TSC / 3);
    pri(6); pri(8);
    CHECK(at() == 739);
    pri(6); pri(7);
    computing(740);                                             /* nobody it could go ahead of: only the line of another CPU, and a worse thread in line */
    enqueue_bits(0, 740); enqueue_bits(1, 741);
    pri(6); pri(8);
    CHECK(at() == 740 && !lent() && g_kt.pri_slept == 0);

    computing(740);                                             /* the kill switch */
    enqueue_bits(1, 740);
    wake_mode = 0;
    pri(6); pri(8);
    CHECK(at() == 740 && !lent() && g_kt.pri_slept == 0);
    wake_mode = 1;
}

int main(void)
{
    static struct lkl_kimports ki;
    static const unsigned pris[] = { 256, 700, 720, 739, 740, 741 };
    unsigned long long paths = 0;
    unsigned i;
    int equal;

    CHECK(ps5_fw_bind_golden() == 0);
    memset(&ki, 0, sizeof(ki));
    ki.thread_lock_flags_ = (void *)m_lock;
    ki.mtx_unlock_spin_flags_ = (void *)m_unlock;
    ps5_pri_lend_override = ref_lend;
    ps5_pri_unlend_override = ref_unlend;
    ps5_pri_resched_override = ref_resched;
    ps5_pri_admit_override = m_admit;
    ps5_pri_stopped_override = m_stopped;
    ps5_pri_runq_override = U.rq;
    ps5_pri_runq_lock_override = &U.lock;
    ps5_pri_stats_override = &U.stats;
    ps5_pri_curcpu_override = m_cpu;
    ps5_pri_bind(0x1000, &ki);

    /* the kill switch default: unset -> the option (default 1 here, the weak stub) */
    CHECK(unlend_mode == UNLEND_UNSET);
    scenario();
    g_cur = U.td; g_ktd = U.td; memset(&g_kt, 0, sizeof(g_kt)); g_kt.pri_slept = 1;
    ceiling_end(U.td, 0, 0);
    CHECK(unlend_mode == 1);

    sleeping();
    equivalence();
    for (i = 0; i < sizeof(pris) / sizeof(pris[0]) && !fails; i++)
        for (equal = 0; equal < 2 && !fails; equal++) {
            paths += race(pris[i], equal, 1);
            paths += race(pris[i], equal, 0);
        }
    if (!fails)
        CHECK(paths > 10000);
    fprintf(stderr, "enqueue races: %llu interleavings\n", paths);
    if (fails) {
        fprintf(stderr, "ps5_pri_unlend_cheap_host: %d failures\n", fails);
        return 1;
    }
    printf("ps5_pri_unlend_cheap_host: ok\n");
    return 0;
}
