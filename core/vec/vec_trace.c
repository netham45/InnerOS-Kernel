/* vec_trace.c - the syscall / process-lifecycle trace ring.  See vec_trace.h for the protocol. */
#include "vec_internal.h"
#include "vec_trace.h"

#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"
enum {
#define PF_KIND(name, value, desc) name = value,
#include "lkl_pf_kinds_sys.h"
#undef PF_KIND
};

void
vec_pf_trace_syscall(u32 tid, u64 enter, u64 end, u32 nr, u64 result,
                     u32 flags, u32 pre, u32 post)
{
    if (!enter || end < enter) {
        enter = end;
        flags |= 0x20;                  /* completion of a call whose entry was not sampled */
    }
    if (post != ~0u)
        flags |= 0x80;
    if (pre == 0xfffffffeu || post == 0xfffffffeu)
        flags |= 1u << 13;
    lkl_pf_rec(SYS_CALL, tid, enter, end, (u64)flags << 32 | nr,
               flags & LKL_TRACE_FLAG_NORETURN ? 0 : result, (u64)post << 32 | pre);
}
#endif

lkl_u32 vec_trace_enabled;

static struct {
    struct lkl_trace_event *ring;
    lkl_u32 mask;                       /* nevents - 1 */
    lkl_u64 head;                       /* tickets taken (atomic): the last seq written or in progress */
    lkl_u64 not_ready;
    lkl_u64 torn;
    lkl_u64 dropped;                    /* events not recorded: their slot was still held by a writer a whole lap behind */
} T;

static inline u64
trace_tsc_raw(void)
{
    u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

lkl_u64
vec_trace_tsc(void)
{
    return trace_tsc_raw();
}

void
lkl_vec_trace_start(void *buf, lkl_u32 nevents)
{
    if (buf == NULL || nevents < 4 || (nevents & (nevents - 1)) != 0)
        return;
    __atomic_store_n(&vec_trace_enabled, 0, __ATOMIC_RELEASE);
    T.ring = buf;
    T.mask = nevents - 1;
    {
        lkl_u32 i;

        for (i = 0; i < nevents; i++)                                   /* every slot starts "published, ticket 0" whatever the buffer held */
            __atomic_store_n(&T.ring[i].seq, 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&T.head, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&T.not_ready, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&T.torn, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&T.dropped, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&vec_trace_enabled, 1, __ATOMIC_RELEASE);
}

void *
lkl_vec_trace_stop(void)
{
    void *r = T.ring;

    __atomic_store_n(&vec_trace_enabled, 0, __ATOMIC_RELEASE);
    T.ring = NULL;
    T.mask = 0;
    return r;
}

/* Claim ticket t = head + 1 AND its slot, exclusively.  The slot's seq word is the lock: a published ticket (< BUSY) or BUSY | ticket of the
 * writer filling it.  The writer takes the slot with a CAS from a published value to BUSY|t and only then advances head, so no other writer
 * can ever be filling the same slot and a stalled writer is never overtaken.  A writer that finds the slot still BUSY with a ticket a whole
 * lap behind (the owner was preempted mid-record) records nothing - no ticket is consumed, so the stream stays gapless - and counts a drop.
 * Lock-free: a retry means another writer made progress; nothing sleeps or spins on someone else's progress. */
static struct lkl_trace_event *
trace_begin(lkl_u64 *seq_out)
{
    struct lkl_trace_event *ring = T.ring;

    if (ring == NULL)
        return NULL;
    for (;;) {
        lkl_u64 h = __atomic_load_n(&T.head, __ATOMIC_ACQUIRE);
        lkl_u64 t = h + 1;
        struct lkl_trace_event *e = &ring[h & T.mask];
        lkl_u64 v = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);

        if (v & LKL_TRACE_SEQ_BUSY) {
            lkl_u64 owner = v & ~LKL_TRACE_SEQ_BUSY;

            if (owner == t) {                                           /* its writer claimed t but has not advanced head yet: help, retry */
                lkl_u64 exp = h;

                __atomic_compare_exchange_n(&T.head, &exp, t, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                continue;
            }
            if (owner > t)                                              /* head was read before it moved on: retry */
                continue;
            __atomic_add_fetch(&T.dropped, 1, __ATOMIC_RELAXED);        /* held by a writer a lap behind */
            return NULL;
        }
        if (v >= t)                                                     /* head moved on since we read it */
            continue;
        if (__atomic_compare_exchange_n(&e->seq, &v, LKL_TRACE_SEQ_BUSY | t, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lkl_u64 exp = h;

            __atomic_compare_exchange_n(&T.head, &exp, t, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);   /* a helper may have done it */
            *seq_out = t;
            return e;
        }
    }
}

/* Fold of the seq and every other word but `check` itself (words 1..14 and the 4 path bytes before it).  Lapped writers (one stalled for
 * a whole ring while others wrote the same slot) can interleave their stores; such a record fails this check and the reader drops it. */
static lkl_u32
trace_check(const struct lkl_trace_event *e, lkl_u64 seq)
{
    const lkl_u64 *w = (const lkl_u64 *)e;
    lkl_u64 x = seq * 0x9e3779b97f4a7c15ull;
    lkl_u32 tail;
    unsigned i;

    for (i = 1; i < 15; i++)
        x = (x ^ w[i]) * 0xff51afd7ed558ccdull + (x >> 29);
    tail = *(const lkl_u32 *)((const lkl_u8 *)e + 120);
    x = (x ^ tail) * 0xff51afd7ed558ccdull;
    return (lkl_u32)(x ^ (x >> 32));
}

/* The record is built in a local copy and its check is a fold of the writer's OWN words (belt and braces: the slot is exclusively ours, so
 * the reader never sees a mix; a check folded from the slot's memory would have blessed whatever was there).  The slot's seq goes last and
 * releases the slot to the next lap. */
static inline void
trace_commit(struct lkl_trace_event *slot, struct lkl_trace_event *loc, lkl_u64 seq)
{
    lkl_u64 *d = (lkl_u64 *)slot;
    const lkl_u64 *w = (const lkl_u64 *)loc;
    unsigned i;

    loc->seq = seq;
    loc->check = trace_check(loc, seq);
    for (i = 1; i < sizeof(*loc) / 8; i++)
        __atomic_store_n(&d[i], w[i], __ATOMIC_RELAXED);             /* the slot's words are read by a concurrent reader (seqlock): relaxed atomics, the release store of seq publishes them */
    __atomic_store_n(&slot->seq, seq, __ATOMIC_RELEASE);
}

static inline void
trace_zero(struct lkl_trace_event *loc)
{
    lkl_u64 *w = (lkl_u64 *)loc;
    unsigned i;

    for (i = 0; i < sizeof(*loc) / 8; i++)
        w[i] = 0;
}

static void
ids(struct lkl_trace_event *e, const struct lkl_ktask *kt)
{
    e->pid = kt != NULL ? kt->linux_tgid : 0;
    e->tid = kt != NULL ? kt->linux_tid : 0;
}

void
vec_trace_syscall(const struct lkl_ktask *kt, lkl_u32 nr, lkl_u64 ts_entry, lkl_s64 result, lkl_u32 flags)
{
    lkl_u64 seq, ts_exit;
    struct lkl_trace_event loc, *e = &loc, *slot;

    if (!vec_trace_on())
        return;
    ts_exit = trace_tsc_raw();
    if ((slot = trace_begin(&seq)) == NULL)
        return;
    trace_zero(&loc);
    e->ts_entry = ts_entry;
    e->ts_exit = ts_exit;
    ids(e, kt);
    e->type = LKL_TRACE_SYSCALL;
    e->flags = flags;
    e->nr = nr;
    e->path_len = 0;
    e->value = result;
    e->aux = 0;
    trace_commit(slot, e, seq);
}

void
vec_trace_fork(const struct lkl_ktask *parent, lkl_s32 child_pid, lkl_s32 child_bsd_pid)
{
    lkl_u64 seq, ts;
    struct lkl_trace_event loc, *e = &loc, *slot;

    if (!vec_trace_on())
        return;
    ts = trace_tsc_raw();
    if ((slot = trace_begin(&seq)) == NULL)
        return;
    trace_zero(&loc);
    e->ts_entry = e->ts_exit = ts;
    ids(e, parent);
    e->type = LKL_TRACE_FORK;
    e->flags = 0;
    e->nr = 0;
    e->path_len = 0;
    e->value = child_pid;
    e->aux = child_bsd_pid;
    trace_commit(slot, e, seq);
}

void
vec_trace_exec(lkl_s32 pid, lkl_s32 tid, const char *path, lkl_u32 len)
{
    lkl_u64 seq, ts;
    struct lkl_trace_event loc, *e = &loc, *slot;
    lkl_u32 flags = 0, i;

    if (!vec_trace_on())
        return;
    ts = trace_tsc_raw();
    if ((slot = trace_begin(&seq)) == NULL)
        return;
    trace_zero(&loc);
    if (len > LKL_TRACE_PATH_MAX) {                                     /* keep the tail: the basename identifies the program */
        path += len - LKL_TRACE_PATH_MAX;
        len = LKL_TRACE_PATH_MAX;
        flags |= LKL_TRACE_FLAG_PATH_TAIL;
    }
    e->ts_entry = e->ts_exit = ts;
    e->pid = pid;
    e->tid = tid;
    e->type = LKL_TRACE_EXEC;
    e->flags = flags;
    e->nr = 0;
    e->path_len = len;
    e->value = 0;
    e->aux = 0;
    for (i = 0; i < len; i++)
        e->path[i] = (u8)path[i];
    trace_commit(slot, e, seq);
}

void
vec_trace_exit(const struct lkl_ktask *kt, lkl_s64 wait_status, lkl_u32 flags)
{
    lkl_u64 seq, ts;
    struct lkl_trace_event loc, *e = &loc, *slot;

    if (!vec_trace_on())
        return;
    ts = trace_tsc_raw();
    if ((slot = trace_begin(&seq)) == NULL)
        return;
    trace_zero(&loc);
    e->ts_entry = e->ts_exit = ts;
    ids(e, kt);
    e->type = LKL_TRACE_EXIT;
    e->flags = flags;
    e->nr = 0;
    e->path_len = 0;
    e->value = wait_status;
    e->aux = 0;
    trace_commit(slot, e, seq);
}

void
vec_trace_fault(struct lkl_ktask *kt, lkl_s32 linux_signal)
{
    lkl_u64 seq, ts;
    struct lkl_trace_event loc, *e = &loc, *slot;

    if (!vec_trace_on() || kt == NULL || !kt->fault_valid)
        return;
    ts = trace_tsc_raw();
    if ((slot = trace_begin(&seq)) == NULL)
        return;
    trace_zero(&loc);
    e->ts_entry = e->ts_exit = ts;
    ids(e, kt);
    e->type = LKL_TRACE_FAULT;
    e->flags = 0;
    e->nr = kt->fault_trap;
    e->path_len = 0;
    e->value = linux_signal;
    e->aux = (lkl_s64)kt->fault_addr;
    kt->fault_valid = 0;
    trace_commit(slot, e, seq);
}

lkl_u32
lkl_vec_trace_read(lkl_u64 from, struct lkl_trace_event *out, lkl_u32 max, lkl_u64 *next, lkl_u64 *lost, struct lkl_snap_trace *hdr)
{
    struct lkl_trace_event *ring = T.ring;
    lkl_u64 head, cap, first, s;
    lkl_u32 n = 0;

    if (lost != NULL)
        *lost = 0;
    if (hdr != NULL) {
        hdr->flags = ring != NULL ? LKL_TRACE_F_ON : 0;
        hdr->event_size = (lkl_u32)sizeof(struct lkl_trace_event);
    }
    if (ring == NULL) {
        if (next != NULL)
            *next = from;
        return 0;
    }
    head = __atomic_load_n(&T.head, __ATOMIC_SEQ_CST);
    cap = (lkl_u64)T.mask + 1;
    first = head > cap ? head - cap + 1 : (head != 0 ? 1 : 0);
    if (hdr != NULL) {
        hdr->written = head;
        hdr->overwritten = head > cap ? head - cap : 0;
        hdr->first_seq = first;
        hdr->not_ready = __atomic_load_n(&T.not_ready, __ATOMIC_RELAXED);
        hdr->torn = __atomic_load_n(&T.torn, __ATOMIC_RELAXED);
        hdr->dropped = __atomic_load_n(&T.dropped, __ATOMIC_RELAXED);
        hdr->ring_events = T.mask + 1;
    }
    s = from == 0 ? 1 : from;
    if (first != 0 && s < first) {
        if (lost != NULL)
            *lost = first - s;
        s = first;
    }
    while (n < max && s <= head) {
        const struct lkl_trace_event *e = &ring[(s - 1) & T.mask];
        lkl_u64 s1 = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE), s2;
        struct lkl_trace_event copy;
        unsigned i;

        if (s1 & LKL_TRACE_SEQ_BUSY) {                                  /* a writer holds the slot: for s itself that is "not ready", for a later lap s was overwritten */
            lkl_u64 owner = s1 & ~LKL_TRACE_SEQ_BUSY;

            if (owner > s) {
                if (lost != NULL)
                    *lost += owner - s;
                s = owner;
                continue;
            }
            __atomic_add_fetch(&T.not_ready, 1, __ATOMIC_RELAXED);
            break;
        }
        if (s1 > s) {                                                   /* overwritten while we read */
            if (lost != NULL)
                *lost += s1 - s;
            s = s1;
            continue;
        }
        if (s1 != s) {                                                  /* the producer has not published it yet */
            __atomic_add_fetch(&T.not_ready, 1, __ATOMIC_RELAXED);
            break;
        }
        for (i = 0; i < sizeof(copy) / 8; i++)                          /* the seqlock's data reads: relaxed atomic words (a writer may be storing the slot), validated by seq below */
            ((lkl_u64 *)&copy)[i] = __atomic_load_n(&((const lkl_u64 *)e)[i], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        s2 = __atomic_load_n(&e->seq, __ATOMIC_RELAXED);
        if (s2 != s)                                                    /* overwritten during the copy: retry this seq (-> lost) */
            continue;
        if (copy.check != trace_check(&copy, s)) {                      /* interleaved by lapped writers: never hand it out */
            __atomic_add_fetch(&T.torn, 1, __ATOMIC_RELAXED);
            if (lost != NULL)
                *lost += 1;
            s++;
            continue;
        }
        out[n++] = copy;
        s++;
    }
    if (hdr != NULL)
        hdr->torn = __atomic_load_n(&T.torn, __ATOMIC_RELAXED);        /* including the records this very read dropped */
    if (next != NULL)
        *next = s;
    return n;
}
