/*
 * wrec.c - prints the per-thread wait recorder (core/vec/vec_wrec.h, filled by vec_handle) from the wake watchdog thread; the line grammar is in wrec.h.
 *
 * Every 15 s the printer visits the thread records once (a bounded copy of each, LKL_WREC_SLOTS of them), takes the WR_TOP threads that spent the longest in entries into Linux that were NOT
 * voluntary waits since the previous visit (the record's `total` - `wait_total` against what the printer saw then: an idle worker's futex / epoll waits do not make a thread busy), and prints each with its rows.  The rows of a thread that was listed in the previous window are the window's
 * (against a copy of that thread's record kept here: WR_TOP copies, not one per thread); the first window a thread is listed they are since it started (cum=1).  The ring of entries of at
 * least 168 ms is read every tick.  All lines go through a small queue of formatted lines and at most WR_PER_TICK of them are printed a tick, so a dump never floods the log ring.
 * Nothing here takes a lock the guest can hold or calls into Linux; the thread that calls it is the wake watchdog's.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "vec_wrec.h"
#include "wrec.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

#define WR_WINDOW_NS     15000000000ull         /* the window of the thread lines */
#define WR_TOP           8u                     /* threads listed a window: the 8 with the most time that is not a voluntary wait */
#define WR_MAINS         3u                     /* and the main threads of their processes (up to 3) when they are not among them */
#define WR_LISTED        (WR_TOP + WR_MAINS)
#define WR_ROWS_SYS      3u
#define WR_ROWS_CNT      3u
#define WR_ROWS_FX       2u
#define WR_ROWS_IO       2u
#define WR_LINE          200u                   /* lkl_printf's buffer: a line is at most 199 characters, the newline included */
#define WR_QUEUE         160u                   /* formatted lines waiting to be printed (a full dump is WR_DUMP_LINES = 144) */
#define WR_PER_TICK      16u                    /* lines printed a tick */
#define WR_DUMP_LINES    (1u + WR_LISTED * (1u + WR_ROWS_SYS + WR_ROWS_CNT + WR_ROWS_FX + WR_ROWS_IO + 2u))
#define WR_SLOW_PER_TICK 8u                     /* ring events read a tick */
_Static_assert(WR_DUMP_LINES <= WR_QUEUE, "a full dump must fit the line queue or no window is ever printed");
_Static_assert(WR_ROWS_CNT <= WR_ROWS_SYS, "the row picks of a thread share one array");

struct wr_top {
    struct lkl_wrec rec;
    lkl_u64 d, d_in, d_wait;                    /* TSC cycles in the window: busy (the rank: time in entries that are not voluntary waits), all entries, voluntary waits */
};

static struct {
    lkl_u64 last_ns, seq, slow_next;
    lkl_u64 prev_total[LKL_WREC_SLOTS], prev_wait[LKL_WREC_SLOTS];
    lkl_u64 win_in[LKL_WREC_SLOTS], win_wait[LKL_WREC_SLOTS];       /* this window's time in entries and in voluntary waits, by slot */
    lkl_u32 prev_tid[LKL_WREC_SLOTS];
    lkl_u64 fl_start[LKL_WREC_SLOTS], fl_carry[LKL_WREC_SLOTS];     /* the entry in flight at the last window's end (its start TSC, 0 = none) and the cycles of it the windows so far were credited */
    unsigned char fl_wait[LKL_WREC_SLOTS];                          /* ... and whether it was a wait */
    struct lkl_wrec prev[WR_LISTED];            /* the threads listed in the previous window */
    struct wr_top top[WR_LISTED];
    unsigned ntop;
    char q[WR_QUEUE][WR_LINE];
    unsigned qhead, qn;
    lkl_u64 qdrop;
} wr;

/* The next free line of the queue to format into, or NULL (counted) when it is full. */
static char *
wr_line(void)
{
    char *l;

    if (wr.qn >= WR_QUEUE) {
        wr.qdrop++;
        return (char *)0;
    }
    l = wr.q[(wr.qhead + wr.qn) % WR_QUEUE];
    wr.qn++;
    return l;
}
#define WR_PUT(...) do { char *wl_ = wr_line(); if (wl_ != (char *)0) host_snprintf(wl_, WR_LINE, __VA_ARGS__); } while (0)

static void
wr_flush(void)
{
    unsigned n;

    for (n = 0; n < WR_PER_TICK && wr.qn != 0; n++) {
        lkl_printf("%s", wr.q[wr.qhead]);
        wr.qhead = (wr.qhead + 1u) % WR_QUEUE;
        wr.qn--;
    }
}

void
lkl_wrec_reset(void)
{
    volatile lkl_u64 *d = (volatile lkl_u64 *)&wr;
    unsigned i;

    for (i = 0; i < sizeof(wr) / sizeof(lkl_u64); i++)
        d[i] = 0;
    lkl_vec_wrec_clear();
}

struct wr_pick {
    unsigned idx;
    lkl_u64 dt, rank;
    lkl_u32 dn;
};

/* The `want` rows of cur[0..n) with the most time (by_n: the most calls) since `prev` (the same rows a window ago, NULL: since the thread started), most first; returns how many. */
static unsigned
wr_pick_rows(const struct lkl_wrec_row *cur, unsigned n, const struct lkl_wrec_row *prev, unsigned pn, struct wr_pick *out, unsigned want, int by_n)
{
    unsigned i, j, m = 0;

    for (i = 0; i < n; i++) {
        lkl_u64 dt = cur[i].total;
        lkl_u32 dn = cur[i].n;
        lkl_u64 rank;
        unsigned at;

        if (cur[i].n == 0)
            continue;
        if (prev != (const struct lkl_wrec_row *)0) {
            for (j = 0; j < pn; j++) {
                if (prev[j].n != 0 && prev[j].key == cur[i].key && prev[j].aux == cur[i].aux) {
                    if (cur[i].total >= prev[j].total && cur[i].n >= prev[j].n) {
                        dt = cur[i].total - prev[j].total;
                        dn = cur[i].n - prev[j].n;
                    }
                    break;
                }
            }
        }
        rank = by_n ? (lkl_u64)dn : dt;
        if (rank == 0)
            continue;
        for (at = m; at > 0 && out[at - 1u].rank < rank; at--)
            ;
        if (at >= want)
            continue;
        if (m < want)
            m++;
        for (j = m - 1u; j > at; j--)
            out[j] = out[j - 1u];
        out[at].idx = i;
        out[at].dt = dt;
        out[at].rank = rank;
        out[at].dn = dn;
    }
    return m;
}

static void
wr_thread(const struct wr_top *tp, lkl_u64 tsc, lkl_u64 khz, lkl_u64 win_ms)
{
    const struct lkl_wrec *c = &tp->rec;
    lkl_u64 d = tp->d;
    const struct lkl_wrec *p = (const struct lkl_wrec *)0;
    unsigned j, m, k;
    lkl_u64 dn = c->n, dfn = c->fault_n, dft = c->fault_total, dother = c->other_total;
    char cur[64];
    struct wr_pick pick[WR_ROWS_SYS];

    for (j = 0; j < WR_LISTED; j++) {
        if (wr.prev[j].owner != 0 && wr.prev[j].owner == c->owner && wr.prev[j].tid == c->tid) {
            p = &wr.prev[j];
            break;
        }
    }
    if (p != (const struct lkl_wrec *)0 && c->n >= p->n && c->fault_total >= p->fault_total && c->other_total >= p->other_total) {
        dn -= p->n;
        dfn -= p->fault_n;
        dft -= p->fault_total;
        dother -= p->other_total;
    } else {
        p = (const struct lkl_wrec *)0;
    }
    if (c->cur_start != 0 && tsc >= c->cur_start)
        host_snprintf(cur, sizeof(cur), "%u:%u/%llu/%llx/%llx", c->cur_kind, c->cur_nr, (unsigned long long)((tsc - c->cur_start) / khz), (unsigned long long)c->cur_a0,
                      (unsigned long long)c->cur_a1);
    else
        host_snprintf(cur, sizeof(cur), "-");
    WR_PUT("ps5: wrec t seq=%llu tid=%u tgid=%u %.15s busy_ms=%llu wait_ms=%llu usr_ms=%llu n=%llu max_ms=%llu cum=%d flt=%llu/%llu/%llu@%llx other=%llu cur=%s\n", (unsigned long long)wr.seq, c->tid, c->tgid,
           c->comm, (unsigned long long)(d / khz), (unsigned long long)(tp->d_wait / khz), (unsigned long long)(tp->d_in / khz < win_ms ? win_ms - tp->d_in / khz : 0), (unsigned long long)dn,
           (unsigned long long)(c->max / khz), p == (const struct lkl_wrec *)0, (unsigned long long)dfn, (unsigned long long)(dft / khz), (unsigned long long)(c->fault_max / khz),
           (unsigned long long)c->fault_addr, (unsigned long long)(dother / khz), cur);

    m = wr_pick_rows(c->sys, LKL_WREC_SYS, p ? p->sys : (const struct lkl_wrec_row *)0, LKL_WREC_SYS, pick, WR_ROWS_SYS, 0);
    for (k = 0; k < m; k++)
        WR_PUT("ps5: wrec s seq=%llu tid=%u nr=%u n=%u ms=%llu max_ms=%llu\n", (unsigned long long)wr.seq, c->tid, (unsigned)c->sys[pick[k].idx].key, pick[k].dn,
               (unsigned long long)(pick[k].dt / khz), (unsigned long long)(c->sys[pick[k].idx].max / khz));
    m = wr_pick_rows(c->cnt, LKL_WREC_CNT, p ? p->cnt : (const struct lkl_wrec_row *)0, LKL_WREC_CNT, pick, WR_ROWS_CNT, 1);
    for (k = 0; k < m; k++)
        WR_PUT("ps5: wrec c seq=%llu tid=%u nr=%u n=%u us=%llu max_us=%llu\n", (unsigned long long)wr.seq, c->tid, (unsigned)c->cnt[pick[k].idx].key, pick[k].dn,
               (unsigned long long)(pick[k].dt * 1000ull / khz), (unsigned long long)(c->cnt[pick[k].idx].max * 1000ull / khz));
    m = wr_pick_rows(c->fx, LKL_WREC_FUTEX, p ? p->fx : (const struct lkl_wrec_row *)0, LKL_WREC_FUTEX, pick, WR_ROWS_FX, 0);
    for (k = 0; k < m; k++)
        WR_PUT("ps5: wrec f seq=%llu tid=%u addr=%llx op=%u n=%u ms=%llu max_ms=%llu\n", (unsigned long long)wr.seq, c->tid, (unsigned long long)c->fx[pick[k].idx].key,
               c->fx[pick[k].idx].aux, pick[k].dn, (unsigned long long)(pick[k].dt / khz), (unsigned long long)(c->fx[pick[k].idx].max / khz));
    m = wr_pick_rows(c->io, LKL_WREC_IOCTL, p ? p->io : (const struct lkl_wrec_row *)0, LKL_WREC_IOCTL, pick, WR_ROWS_IO, 0);
    for (k = 0; k < m; k++)
        WR_PUT("ps5: wrec i seq=%llu tid=%u fd=%u req=%x n=%u ms=%llu max_ms=%llu\n", (unsigned long long)wr.seq, c->tid, (unsigned)(c->io[pick[k].idx].key >> 32),
               (unsigned)c->io[pick[k].idx].key, pick[k].dn, (unsigned long long)(pick[k].dt / khz), (unsigned long long)(c->io[pick[k].idx].max / khz));
    {   /* the host's side of the window and the futex entries by outcome (the lease-free fast paths answer before the record: these are the entries that went through Linux) */
        lkl_u64 run = c->user_ns, ft[LKL_WREC_FXC];
        lkl_u32 fn[LKL_WREC_FXC];
        unsigned q;

        for (q = 0; q < LKL_WREC_FXC; q++) {
            fn[q] = c->fxc_n[q];
            ft[q] = c->fxc_t[q];
        }
        if (p != (const struct lkl_wrec *)0 && run >= p->user_ns) {
            run -= p->user_ns;
            for (q = 0; q < LKL_WREC_FXC; q++) {
                if (fn[q] >= p->fxc_n[q] && ft[q] >= p->fxc_t[q]) {
                    fn[q] -= p->fxc_n[q];
                    ft[q] -= p->fxc_t[q];
                }
            }
        }
        WR_PUT("ps5: wrec x tid=%u run_ms=%llu wk0=%u/%llu wk1=%u/%llu wt0=%u/%llu eag=%u/%llu tmo=%u/%llu werr=%u/%llu rq=%u/%llu oth=%u/%llu\n", c->tid,
               (unsigned long long)(run / 1000000ull), fn[0], (unsigned long long)(ft[0] * 1000ull / khz), fn[1], (unsigned long long)(ft[1] * 1000ull / khz), fn[2],
               (unsigned long long)(ft[2] * 1000ull / khz), fn[3], (unsigned long long)(ft[3] * 1000ull / khz), fn[4], (unsigned long long)(ft[4] * 1000ull / khz), fn[5],
               (unsigned long long)(ft[5] * 1000ull / khz), fn[6], (unsigned long long)(ft[6] * 1000ull / khz), fn[7], (unsigned long long)(ft[7] * 1000ull / khz));
    }
    {   /* where the thread ran in the window: its user intervals by the CPU they returned on (n/us), the CPU / CCX / vCPU changes and the returns with the host reschedule flag set */
        lkl_u64 ut[3];
        lkl_u32 un[3], vmig = c->vmig, yields = c->yields;
        unsigned q;

        for (q = 0; q < 3u; q++) {
            un[q] = c->ui_n[q];
            ut[q] = c->ui_t[q];
        }
        if (p != (const struct lkl_wrec *)0 && vmig >= p->vmig && yields >= p->yields) {
            vmig -= p->vmig;
            yields -= p->yields;
            for (q = 0; q < 3u; q++) {
                if (un[q] >= p->ui_n[q] && ut[q] >= p->ui_t[q]) {
                    un[q] -= p->ui_n[q];
                    ut[q] -= p->ui_t[q];
                }
            }
        }
        WR_PUT("ps5: wrec m tid=%u mig=%u/%u vmig=%u yld=%u same=%u/%llu ccx=%u/%llu xccx=%u/%llu\n", c->tid, un[1] + un[2], un[2], vmig, yields, un[0], (unsigned long long)(ut[0] * 1000ull / khz),
               un[1], (unsigned long long)(ut[1] * 1000ull / khz), un[2], (unsigned long long)(ut[2] * 1000ull / khz));
    }
}

/* One visit of every record: the window line and the top threads. */
static void
wr_window(lkl_u64 now_ns, lkl_u64 tsc, lkl_u64 khz)
{
    static struct lkl_wrec cur;
    lkl_u64 sum = 0, claims, evicts, slow_n, win_ms = (now_ns - wr.last_ns) / 1000000ull;
    lkl_u64 win_start = tsc > win_ms * khz ? tsc - win_ms * khz : 0;
    lkl_u32 slot, live = 0, busy = 0;
    unsigned i, j;

    wr.ntop = 0;
    for (slot = 0; slot < LKL_WREC_SLOTS; slot++) {
        lkl_u64 d, d_in, d_wait, s, from, in_fl, carry;
        int cont, w;

        if (!lkl_vec_wrec_read(slot, &cur)) {
            wr.prev_tid[slot] = 0;
            wr.prev_total[slot] = wr.prev_wait[slot] = 0;
            wr.fl_start[slot] = wr.fl_carry[slot] = 0;
            wr.fl_wait[slot] = 0;
            wr.win_in[slot] = wr.win_wait[slot] = 0;
            continue;
        }
        cur.comm[sizeof(cur.comm) - 1u] = 0;
        live++;
        cont = wr.prev_tid[slot] == cur.tid && cur.total >= wr.prev_total[slot] && cur.wait_total >= wr.prev_wait[slot];
        if (cont) {
            d_in = cur.total - wr.prev_total[slot];
            d_wait = cur.wait_total - wr.prev_wait[slot];
        } else {
            d_in = cur.total;
            d_wait = cur.wait_total;
        }
        /* An entry is noted when it ends, with its whole length.  One that was in flight at the last window's end and has ended since: take back what that window was credited for it (below). */
        s = cur.cur_start;
        if (cont && wr.fl_start[slot] != 0 && wr.fl_start[slot] != s) {
            d_in -= wr.fl_carry[slot] < d_in ? wr.fl_carry[slot] : d_in;
            if (wr.fl_wait[slot])
                d_wait -= wr.fl_carry[slot] < d_wait ? wr.fl_carry[slot] : d_wait;
        }
        /* The entry in flight now has no total yet: credit this window with its time in it (a thread blocked the whole window in one call is all busy or all wait, not user time). */
        carry = 0;
        w = 0;
        if (s != 0 && tsc > s) {
            from = s > win_start ? s : win_start;
            in_fl = tsc - from;
            w = wrec_is_wait(cur.cur_kind, cur.cur_nr, cur.cur_a1) || (tsc - s >= LKL_WREC_PARK_TSC && wrec_is_park(cur.cur_kind, cur.cur_nr));
            carry = (cont && wr.fl_start[slot] == s ? wr.fl_carry[slot] : 0) + in_fl;
            d_in += in_fl;
            if (w)
                d_wait += in_fl;
        } else {
            s = 0;
        }
        wr.fl_start[slot] = s;
        wr.fl_carry[slot] = carry;
        wr.fl_wait[slot] = (unsigned char)w;
        wr.prev_tid[slot] = cur.tid;
        wr.prev_total[slot] = cur.total;
        wr.prev_wait[slot] = cur.wait_total;
        wr.win_in[slot] = d_in;
        wr.win_wait[slot] = d_wait;
        d = d_in > d_wait ? d_in - d_wait : 0;          /* the rank: time that was not a voluntary wait (an idle thread has none) */
        if (d == 0)
            continue;
        busy++;
        sum += d;
        for (i = wr.ntop; i > 0 && wr.top[i - 1u].d < d; i--)
            ;
        if (i >= WR_TOP)
            continue;
        if (wr.ntop < WR_TOP)
            wr.ntop++;
        for (j = wr.ntop - 1u; j > i; j--)
            wrec_copy(&wr.top[j], &wr.top[j - 1u], sizeof(wr.top[j]));
        wrec_copy(&wr.top[i].rec, &cur, sizeof(cur));
        wr.top[i].d = d;
        wr.top[i].d_in = d_in;
        wr.top[i].d_wait = d_wait;
    }
    /* The main thread of the process of each ranked thread, when it is not ranked itself (the game's main thread spends its window in user code and in short waits: it is the thread to see, and
     * it is not the busiest in non-wait entries).  Linux tgid 1 is the guest's own namespace root: not a process. */
    for (i = 0; i < wr.ntop && wr.ntop < WR_LISTED; i++) {
        const lkl_u32 tg = wr.top[i].rec.tgid;
        unsigned dup = 0;

        if (tg <= 1u || tg == wr.top[i].rec.tid)
            continue;
        for (j = 0; j < wr.ntop; j++)
            dup |= wr.top[j].rec.tid == tg;
        if (dup)
            continue;
        for (slot = 0; slot < LKL_WREC_SLOTS; slot++) {
            if (wr.prev_tid[slot] != tg || !lkl_vec_wrec_read(slot, &cur) || cur.tid != tg)
                continue;
            cur.comm[sizeof(cur.comm) - 1u] = 0;
            wrec_copy(&wr.top[wr.ntop].rec, &cur, sizeof(cur));
            wr.top[wr.ntop].d_in = wr.win_in[slot];
            wr.top[wr.ntop].d_wait = wr.win_wait[slot];
            wr.top[wr.ntop].d = wr.win_in[slot] > wr.win_wait[slot] ? wr.win_in[slot] - wr.win_wait[slot] : 0;
            wr.ntop++;
            break;
        }
    }
    wr.seq++;
    lkl_vec_wrec_stats(&claims, &evicts, &slow_n);
    WR_PUT("ps5: wrec win seq=%llu ms=%llu live=%u busy=%u busy_ms=%llu top=%u claims=%llu evict=%llu slow=%llu qdrop=%llu\n", (unsigned long long)wr.seq,
           (unsigned long long)win_ms, live, busy, (unsigned long long)(sum / khz), wr.ntop, (unsigned long long)claims, (unsigned long long)evicts,
           (unsigned long long)slow_n, (unsigned long long)wr.qdrop);
    for (i = 0; i < wr.ntop; i++)
        wr_thread(&wr.top[i], tsc, khz, win_ms);
    for (i = 0; i < WR_LISTED; i++) {
        if (i < wr.ntop)
            wrec_copy(&wr.prev[i], &wr.top[i].rec, sizeof(wr.prev[i]));
        else
            wrec_zero(&wr.prev[i], sizeof(wr.prev[i]));
    }
}

/* New entries of at least LKL_WREC_SLOW_TSC from the ring, a few a tick. */
static void
wr_slow(lkl_u64 tsc, lkl_u64 khz)
{
    struct lkl_wrec_slow ev[WR_SLOW_PER_TICK];
    lkl_u64 next, lost;
    lkl_u32 n, i;

    n = lkl_vec_wrec_slow_read(wr.slow_next, ev, WR_SLOW_PER_TICK, &next, &lost);
    if (lost != 0)
        WR_PUT("ps5: wrec slow lost=%llu\n", (unsigned long long)lost);
    for (i = 0; i < n; i++) {
        ev[i].comm[sizeof(ev[i].comm) - 1u] = 0;
        WR_PUT("ps5: wrec slow tid=%u tgid=%u %.15s k=%u nr=%u a0=%llx a1=%llx ms=%llu ago_ms=%llu\n", ev[i].tid, ev[i].tgid, ev[i].comm, ev[i].kind, ev[i].nr,
               (unsigned long long)ev[i].a0, (unsigned long long)ev[i].a1, (unsigned long long)(ev[i].dur / khz), (unsigned long long)(tsc >= ev[i].end_tsc ? (tsc - ev[i].end_tsc) / khz : 0));
    }
    wr.slow_next = next;
}

void
lkl_wrec_tick(lkl_u64 now_ns, lkl_u64 tsc, lkl_u64 tsc_khz)
{
    if (tsc_khz == 0)
        return;
    if (wr.last_ns == 0) {
        lkl_u64 c, e, s;

        wr.last_ns = now_ns;
        lkl_vec_wrec_stats(&c, &e, &s);
        wr.slow_next = s;                       /* the events before this boot's start are not this window's */
        return;
    }
    wr_slow(tsc, tsc_khz);
    if (now_ns > wr.last_ns && now_ns - wr.last_ns >= WR_WINDOW_NS && WR_QUEUE - wr.qn >= WR_DUMP_LINES) {
        wr_window(now_ns, tsc, tsc_khz);
        wr.last_ns = now_ns;
    }
    wr_flush();
}
