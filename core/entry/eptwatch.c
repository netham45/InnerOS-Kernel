/*
 * eptwatch.c - the stranded-endpoint watch (core/entry/eptwatch.h).
 *
 * One kthread, started and stopped with the wake watchdog (wakewd.c), independent of every guest token.  Every 250 ms it takes the next slice of the endpoint registry
 * (lkl_proc_stall_sample) and feeds each sample to ew_note().  An endpoint is STRANDED while it makes no progress and its host thread is not executing guest code:
 *   user    in_entry == 0 and the native thread is not on a CPU (state != RUNNING): the guest's task is parked (/proc: R, off every runqueue) running user code that never runs;
 *   lease   phase == 1: inside lkl_cpu_get for a CPU token.
 * Progress = any change of td_uticks, of the entry counter, of in_entry/phase or of the native state class.  A stranded endpoint is reported at 10 s, 60 s and 300 s, then every
 * 600 s, as one line:
 *   ps5: eptwatch l=<n> why=user|lease tid=<guest task> ntid=<native tid> <comm> st=<TDS> cpu=<n> ent=<in_entry> ph=<phase> age_ms=<n> ut=<td_uticks> wk=<kind> wobj=<addr> wcyc=<tsc age>
 *              wchan=<addr> nr=<last syscall, 0 unless the endpoint tracker is on>
 * `wk` / `wobj` / `wcyc` name the host sleep (1 word32, 2 word64, 3 host mutex, 4 host semaphore; 0 = not asleep on a wake-protocol object) and how long it has lasted in TSC cycles;
 * `wchan` is the host sleep channel (0 = none).  The thread takes neither the CPU lease nor calls into Linux; the proc lock it may block on is why it is a thread of its own.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"
#include "eptwatch.h"

#define OPS (&lkl_core_host_ops)

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

#define EW_TICK_MS   250u
#define EW_SLOTS     1024u               /* stranded endpoints tracked at once; a full table drops the new sample, never evicts */
#define EW_FIRST_MS  10000ull
#if LKL_CORE_TEST
extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt) __attribute__((weak));      /* weak: the host test of this file links without the boot code */
#define EW_FIRST() (lkl_core_user_option != (void *)0 ? (lkl_u64)lkl_core_user_option("eptwatch_first_ms", EW_FIRST_MS) : EW_FIRST_MS)      /* test blobs: report a stranded endpoint after this many ms (the stall model's freezes last 2-10 s) */
#else
#define EW_FIRST() EW_FIRST_MS
#endif
#define EW_LAST_MS   300000ull
#define EW_REPEAT_MS 600000ull

struct ew_slot {
    lkl_u32 ntid;                       /* 0 = free */
    lkl_u32 uticks, state, in_entry, phase, gen;
    lkl_u64 entries, since_ns, next_ms;
    lkl_u32 level;
};

static struct {
    lkl_u32 stop, gen, cursor;
    lkl_u64 tid, census_next_ns;
    struct ew_slot slot[EW_SLOTS];
    struct lkl_ept_stall_sample buf[LKL_EPT_STALL_CAP];
    struct lkl_ept_census_cpu census[LKL_HOST_RQ_CPUS];
} ew;

#define EW_CENSUS_GAP_NS 10000000000ull  /* at most one per-CPU census per 10 s however many endpoints report at once */

/* The scheduler's view at the moment a stranded `user` thread is reported (ps5_pri.c rq_td_probe / rq_cpu_read): why could no CPU take it?  Printed as
 *   ps5: eptwatch td ntid= pri= base= user= cls= qpri= lcpu= pin= slice= sb= nr= cm= cpuset= gate= admit= elig=
 *     qpri = the priority it was queued with (!= pri: queued under a stale priority), lcpu = its CPU (the only one that may run it when pin != 0), slice = the RR counter (4 at a fresh slice, it
 *     counts down per statclock tick while running), sb = td+0x108 (bit 1 slice ended, bit 2 sibling busy), nr = td+0xe6 (bit 0: told to reschedule), cm = CPU-mode class/flags/override sum,
 *     cpuset / gate / admit = the CPU masks of the kernel set, of the core's gate model and of Sony's admission predicate now; elig = what the chooser would accept (cpuset & admit, or lcpu if pinned).
 *   ps5: eptwatch census pri= elig= seen= better= equal= worse=   (CPU masks: `seen` = CPUs whose eligibility word has a thread queued at pri; `better` / `equal` / `worse` = CPUs whose running
 *     priority is numerically below / equal / above pri)
 *   ps5: eptwatch cpu=<n> cur_pri= pend= sum= bit= sel= occ=<pid>/<ntid>:<comm> [o_pri= o_cls= o_slice= o_sb= o_nr=]   per CPU: running priority, the coalesced-IPI byte, the eligibility summary, whether
 *     the thread's priority bit is set, the chosen-for-this-CPU thread (`-` none, `ep<pid>` ours, `other`), the running thread when it is one of our endpoints (`-` idle or not ours: `other`). */
static void
ew_census(const struct lkl_ept_stall_sample *s, lkl_u64 now_ns)
{
    const struct lkl_host_td_sched *p = &s->probe;
    lkl_u64 elig = p->pin ? ((p->runq_cpu < 64u ? 1ull << p->runq_cpu : 0ull) & p->admit) : (p->cpuset & p->admit);
    lkl_u64 seen = 0, better = 0, equal = 0, worse = 0;
    lkl_u32 n, i;

    lkl_printf("ps5: eptwatch td ntid=%u pri=%u base=%u user=%u cls=%u qpri=%u lcpu=%u pin=%u slice=%d sb=%x nr=%x cm=%x/%x/%d cpuset=%llx gate=%llx admit=%llx elig=%llx\n", s->ntid, p->pri, p->base,
               p->user, p->cls, p->qpri, p->runq_cpu, p->pin, (int)p->slice, p->sched_bits, p->nr_byte, p->cm_class, p->cm_flags, (int)p->cm_ovr, (unsigned long long)p->cpuset,
               (unsigned long long)p->gate, (unsigned long long)p->admit, (unsigned long long)elig);
    if (now_ns < ew.census_next_ns || lkl_host_rq_cpu_read == (void *)0)
        return;
    ew.census_next_ns = now_ns + EW_CENSUS_GAP_NS;
    n = lkl_proc_cpu_census(p->pri, ew.census, LKL_HOST_RQ_CPUS);
    for (i = 0; i < n; i++) {
        const struct lkl_ept_census_cpu *c = &ew.census[i];
        const lkl_u64 bit = 1ull << c->cpu;

        if ((c->rq.bits >> (p->pri & 63u)) & 1ull)
            seen |= bit;
        if (c->rq.cur_pri < p->pri)
            better |= bit;
        else if (c->rq.cur_pri == p->pri)
            equal |= bit;
        else
            worse |= bit;
    }
    lkl_printf("ps5: eptwatch census pri=%u elig=%llx seen=%llx better=%llx equal=%llx worse=%llx cpus=%u\n", p->pri, (unsigned long long)elig, (unsigned long long)seen, (unsigned long long)better,
               (unsigned long long)equal, (unsigned long long)worse, n);
    for (i = 0; i < n; i++) {
        const struct lkl_ept_census_cpu *c = &ew.census[i];

        if (c->have_occ_probe)
            lkl_printf("ps5: eptwatch cpu=%u cur_pri=%u pend=%u sum=%llx bit=%u sel=%s%d occ=%d/%u:%.15s o_pri=%u o_cls=%u o_slice=%d o_sb=%x o_nr=%x\n", c->cpu, c->rq.cur_pri, c->rq.pending,
                       (unsigned long long)c->rq.summary, (unsigned)((c->rq.bits >> (p->pri & 63u)) & 1ull), c->rq.outstanding == 0 ? "-" : c->sel_pid != 0 ? "ep" : "other", c->sel_pid, c->occ_pid,
                       c->occ_ntid, c->occ_comm, c->occ.pri, c->occ.cls, (int)c->occ.slice, c->occ.sched_bits, c->occ.nr_byte);
        else
            lkl_printf("ps5: eptwatch cpu=%u cur_pri=%u pend=%u sum=%llx bit=%u sel=%s%d occ=%d/%u:%.15s\n", c->cpu, c->rq.cur_pri, c->rq.pending, (unsigned long long)c->rq.summary,
                       (unsigned)((c->rq.bits >> (p->pri & 63u)) & 1ull), c->rq.outstanding == 0 ? "-" : c->sel_pid != 0 ? "ep" : "other", c->sel_pid, c->occ_pid, c->occ_ntid, c->occ_comm);
    }
}

/* Stranded class of a sample: 0 progressing / not stranded, 1 user, 2 lease. */
static lkl_u32
ew_class(const struct lkl_ept_stall_sample *s)
{
    if (s->phase == 1)
        return 2;
    if (!s->in_entry && s->state != (lkl_s32)LKL_TARGET_TDS_RUNNING)
        return 1;
    return 0;
}

/* The slot of `ntid`, else the first free one, else NULL.  Only stranded endpoints are kept (a handful), so a linear scan is the right structure. */
static struct ew_slot *
ew_find(lkl_u32 ntid)
{
    struct ew_slot *freeslot = (struct ew_slot *)0;
    lkl_u32 i;

    for (i = 0; i < EW_SLOTS; i++) {
        if (ew.slot[i].ntid == ntid)
            return &ew.slot[i];
        if (ew.slot[i].ntid == 0 && freeslot == (struct ew_slot *)0)
            freeslot = &ew.slot[i];
    }
    return freeslot;
}

/* One sample at now_ns.  Exposed to the host test through the include. */
static void
ew_note(const struct lkl_ept_stall_sample *s, lkl_u64 now_ns)
{
    struct ew_slot *sl;
    lkl_u32 cls = ew_class(s), why;
    lkl_u64 age_ms;

    sl = ew_find(s->ntid);
    if (sl == (struct ew_slot *)0)
        return;
    if (cls == 0) {
        if (sl->ntid != 0)
            sl->ntid = 0;               /* it runs, or is back in Linux: forget it */
        return;
    }
    if (sl->ntid == 0) {
        sl->ntid = s->ntid;
        sl->since_ns = 0;               /* forces the "changed" branch below */
        sl->state = ~0u;
    }
    sl->gen = ew.gen;
    if (sl->since_ns == 0 || sl->uticks != s->uticks || sl->entries != s->entries || sl->in_entry != s->in_entry ||
        sl->phase != s->phase || sl->state != (lkl_u32)s->state) {
        sl->uticks = s->uticks;
        sl->entries = s->entries;
        sl->in_entry = s->in_entry;
        sl->phase = s->phase;
        sl->state = (lkl_u32)s->state;
        sl->since_ns = now_ns ? now_ns : 1;
        sl->level = 0;
        sl->next_ms = EW_FIRST();
        return;
    }
    age_ms = (now_ns - sl->since_ns) / 1000000ull;
    if (age_ms < sl->next_ms)
        return;
    why = cls;
    if (s->wait_kind != 0 || s->wait_obj != 0 || s->wait_chan != 0)
        lkl_printf("ps5: eptwatch l=%u why=%s tid=%d ntid=%u %.15s st=%d cpu=%d ent=%u ph=%u age_ms=%llu ut=%u wk=%u wobj=%llx wcyc=%llu wchan=%llx nr=%llu pri=%u cls=%u lcpu=%u cpuset=%llx\n",
                   sl->level, why == 2 ? "lease" : "user", (int)s->linux_pid, s->ntid, s->comm, (int)s->state, (int)s->oncpu, s->in_entry, s->phase, (unsigned long long)age_ms, s->uticks,
                   s->wait_kind, (unsigned long long)s->wait_obj, (unsigned long long)(s->wait_tsc ? __builtin_ia32_rdtsc() - s->wait_tsc : 0), (unsigned long long)s->wait_chan,
                   (unsigned long long)s->nr, s->have_probe ? s->probe.pri : 0u, s->have_probe ? s->probe.cls : 0u, s->have_probe ? s->probe.runq_cpu : 0u,
                   (unsigned long long)(s->have_probe ? s->probe.cpuset : 0ull));
    else                                    /* not asleep on anything (the stranded-in-the-run-queue case): the empty wait fields are dropped so the priority / class / last CPU / cpuset fit the 200-byte log record */
        lkl_printf("ps5: eptwatch l=%u why=%s tid=%d ntid=%u %.15s st=%d cpu=%d ent=%u ph=%u age_ms=%llu ut=%u wk=0 nr=%llu pri=%u cls=%u lcpu=%u cpuset=%llx\n", sl->level,
                   why == 2 ? "lease" : "user", (int)s->linux_pid, s->ntid, s->comm, (int)s->state, (int)s->oncpu, s->in_entry, s->phase, (unsigned long long)age_ms, s->uticks,
                   (unsigned long long)s->nr, s->have_probe ? s->probe.pri : 0u, s->have_probe ? s->probe.cls : 0u, s->have_probe ? s->probe.runq_cpu : 0u,
                   (unsigned long long)(s->have_probe ? s->probe.cpuset : 0ull));
    if (why == 1 && s->have_probe)
        ew_census(s, now_ns);
    sl->level++;
    sl->next_ms = age_ms < EW_LAST_MS ? (age_ms < 60000ull ? 60000ull : EW_LAST_MS) : age_ms + EW_REPEAT_MS;
}

/* A lap is complete when the cursor wrapped to 0: forget every slot the lap did not see (the endpoint exited). */
static void
ew_sweep(void)
{
    lkl_u32 i;

    for (i = 0; i < EW_SLOTS; i++)
        if (ew.slot[i].ntid != 0 && ew.slot[i].gen != ew.gen)
            ew.slot[i].ntid = 0;
    ew.gen++;
}

static void
ew_tick(lkl_u64 now_ns)
{
    lkl_u32 n, i, before = ew.cursor;

    n = lkl_proc_stall_sample(&ew.cursor, ew.buf, LKL_EPT_STALL_CAP);
    for (i = 0; i < n; i++)
        ew_note(&ew.buf[i], now_ns);
    if (ew.cursor == 0 && before != 0)
        ew_sweep();
}

static void
ew_thread(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&ew.stop, __ATOMIC_ACQUIRE)) {
        if (lkl_host_wait_ms_teardown(&ew.stop, 0, EW_TICK_MS) == 0)
            break;
        ew_tick(OPS->time());
    }
}

int
lkl_core_ept_watch_start(void)
{
    lkl_u32 i;

    if (ew.tid != 0)
        return 0;
    __atomic_store_n(&ew.stop, 0, __ATOMIC_RELEASE);
    for (i = 0; i < EW_SLOTS; i++)
        ew.slot[i].ntid = 0;
    ew.gen = 1;
    ew.cursor = 0;
    ew.tid = OPS->thread_create(ew_thread, (void *)0);
    return ew.tid == 0 ? LKL_ENOMEM : 0;
}

int
lkl_core_ept_watch_stop(void)
{
    if (ew.tid == 0)
        return 0;
    __atomic_store_n(&ew.stop, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&ew.stop);
    if (lkl_host_thread_join_bounded(ew.tid, 100) != 0)
        return LKL_EBUSY;
    ew.tid = 0;
    return 0;
}
