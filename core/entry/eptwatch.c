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
    lkl_u64 tid;
    struct ew_slot slot[EW_SLOTS];
    struct lkl_ept_stall_sample buf[LKL_EPT_STALL_CAP];
} ew;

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
        sl->next_ms = EW_FIRST_MS;
        return;
    }
    age_ms = (now_ns - sl->since_ns) / 1000000ull;
    if (age_ms < sl->next_ms)
        return;
    why = cls;
    lkl_printf("ps5: eptwatch l=%u why=%s tid=%d ntid=%u %.15s st=%d cpu=%d ent=%u ph=%u age_ms=%llu ut=%u wk=%u wobj=%llx wcyc=%llu wchan=%llx nr=%llu\n", sl->level,
               why == 2 ? "lease" : "user", (int)s->linux_pid, s->ntid, s->comm, (int)s->state, (int)s->oncpu, s->in_entry, s->phase, (unsigned long long)age_ms, s->uticks,
               s->wait_kind, (unsigned long long)s->wait_obj, (unsigned long long)(s->wait_tsc ? __builtin_ia32_rdtsc() - s->wait_tsc : 0), (unsigned long long)s->wait_chan,
               (unsigned long long)s->nr);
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
