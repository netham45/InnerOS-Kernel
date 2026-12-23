/*
 * vec_wrec.h - the per-thread wait recorder (docs/PS5_LOAD_ATTRIBUTION.md, "Where a thread waits").
 *
 * What it answers: a guest thread that spends a load "waiting" - which call, which futex, which ioctl, which fault.  The sampling profiler sees the thread's CPU (pf) and the core's per-syscall
 * stage profile (sysprof) sums every thread; neither says where ONE thread blocked.  vec_handle (core/vec/vec_dispatch.c) brackets every entry into Linux with two TSC reads and notes, in
 * the thread's own record, the entry's duration under its key:
 *   - every entry:          count, total and longest duration of the thread;
 *   - a syscall >= LKL_WREC_ROW_TSC:   the syscall number (sys rows), the futex address and op of a futex wait (fx rows), the fd and request of an ioctl (io rows);
 *   - a page fault / trap:  count, total, longest and the address of the longest (always, every one);
 *   - in flight:            the entry the thread is in right now (number, first two arguments, since when), so a thread that is blocked at this moment is seen too;
 *   - >= LKL_WREC_SLOW_TSC and not a voluntary wait: one event in a bounded ring (thread, kind, number, arguments, duration): the 0.5-1 s stalls one by one;
 *   - the time in voluntary waits (futex waits, epoll / poll / select, sleeps, accept / recv) of any length is `wait_total`, so a thread's busy time is total - wait_total: an idle thread has none.
 * The core prints from its wake watchdog thread (core/entry/wrec.c, every 15 s: the top threads of the window and their rows; every tick: the new ring events).  Nothing prints, allocates or locks
 * on the thread's side: the record is the thread's own (plain stores of 8 aligned bytes, one writer), the reader copies it and accepts a torn read (a diagnostic, not a contract).
 *
 * Bounded: LKL_WREC_SLOTS thread records (a thread takes one at its first entry, gives it back when its ktask is unregistered; when the pool is full the coldest, by total
 * time, of LKL_WREC_PROBES slots is evicted and counted), LKL_WREC_SYS / FUTEX / IOCTL rows in each (a new key replaces the smallest row when it is longer than it, the replaced row's time goes to `other`), a ring of
 * LKL_WREC_SLOW_RING events.  About 570 KiB of static memory in all.  The functions are inline over a table the including file owns, so the host test (tests/core_wrec_host.c) drives
 * the real code with a table of its own.
 */
#ifndef LKL_VEC_WREC_H
#define LKL_VEC_WREC_H

#include "lkl_core_abi.h"

#define LKL_WREC_SLOTS      1024u               /* thread records (a power of two): a pool, a thread takes any free one */
#define LKL_WREC_PROBES     16u                 /* when the pool is full: the slots from the thread's hash looked at for the coldest */
#define LKL_WREC_SYS        6u
#define LKL_WREC_FUTEX      4u
#define LKL_WREC_IOCTL      3u
#define LKL_WREC_CNT        6u                  /* syscall numbers counted whatever their length (wrec_cnt) */
#define LKL_WREC_SLOW_RING  64u
#define LKL_WREC_ROW_TSC    (1ull << 18)        /* an entry this long (about 164 us at 1.6 GHz) gets a row */
#define LKL_WREC_SLOW_TSC   (1ull << 28)        /* an entry this long (about 168 ms at 1.6 GHz) is an event of the ring */
#define LKL_WREC_PARK_TSC   (1ull << 30)        /* a read this long (about 0.67 s at 1.6 GHz) is a thread parked in it (wrec_is_park) */

#define LKL_WREC_K_SYSCALL  1u
#define LKL_WREC_K_FAULT    2u                  /* a page fault or a trap: a0 = the address */
#define LKL_WREC_K_OTHER    3u                  /* a signal-resume, a vfork wait, a segment emulation */

/* Syscall numbers of the rows that are keyed by what the call waits on.  An ia32 (i386 table) entry has 1024 added; its arguments are in ebx / ecx (the caller passes them as a0 / a1: the first two
 * arguments of the call in either ABI).  hl2_linux is a 32-bit process: its futex is 1024 + 240, its poll 1024 + 168. */
#define LKL_WREC_NR_IOCTL        16u
#define LKL_WREC_NR_FUTEX        202u
#define LKL_WREC_NR_FUTEX_WAITV  449u
#define LKL_WREC_NR_IA32         1024u
#define LKL_WREC_NR_IA32_IOCTL   54u
#define LKL_WREC_NR_IA32_FUTEX   240u
#define LKL_WREC_NR_IA32_FUTEX64 422u           /* futex_time64 */

#define LKL_WREC_FXC        8u                  /* futex outcome classes of a thread (wrec_futex_class) */
#define LKL_WREC_FXC_WAKE0  0u                  /* FUTEX_WAKE / WAKE_BITSET that woke nobody: the lease-free path refused it */
#define LKL_WREC_FXC_WAKE1  1u                  /* ... that woke one or more */
#define LKL_WREC_FXC_WAIT0  2u                  /* FUTEX_WAIT / WAIT_BITSET that slept and was woken (0) */
#define LKL_WREC_FXC_EAGAIN 3u                  /* ... that found the word changed */
#define LKL_WREC_FXC_TMO    4u                  /* ... that timed out */
#define LKL_WREC_FXC_WERR   5u                  /* ... any other error (EINTR, EFAULT) */
#define LKL_WREC_FXC_REQ    6u                  /* REQUEUE, CMP_REQUEUE, WAKE_OP */
#define LKL_WREC_FXC_OTHER  7u                  /* PI ops, futex_waitv, an error of a wake */

/* One row: key = syscall number (sys, cnt), futex address (fx: aux = the op), fd << 32 | request (io). */
struct lkl_wrec_row {
    lkl_u64 key, total, max;
    lkl_u32 n, aux;
};

struct lkl_wrec {
    lkl_u64 owner;                              /* the ktask's address: the claim word, 0 = free */
    lkl_u32 tid, tgid;                          /* Linux ids */
    char comm[16];                              /* the host thread's name, refreshed at entry 1, 2, 4, 8, ... */
    lkl_u64 n, total, max;                      /* every entry, TSC cycles */
    lkl_u64 fault_n, fault_total, fault_max, fault_addr;
    lkl_u64 cur_start, cur_a0, cur_a1;          /* in flight: since (TSC, 0 = not in an entry), the first two arguments */
    lkl_u32 cur_nr, cur_kind;
    lkl_u64 other_total;                        /* the time of the rows that were replaced or too short to take a row's place */
    lkl_u64 wait_total;                         /* of `total`, the time in calls that are voluntary waits (wrec_is_wait: futex waits, epoll / poll / select, sleeps): an idle thread is all of it */
    lkl_u32 other_n, last_uticks;               /* last_uticks: the native thread's td_uticks at its previous entry (the baseline of user_ns) */
    struct lkl_wrec_row sys[LKL_WREC_SYS], fx[LKL_WREC_FUTEX], io[LKL_WREC_IOCTL];
    struct lkl_wrec_row cnt[LKL_WREC_CNT];      /* every syscall by number, of any length: the calls too short for a row of `sys` (a pf230 HL2 main thread made 800,000 entries a window, 4 us each, and no row said which) */
    lkl_u64 user_ns;                            /* the time the native thread ran in user mode (td_uticks x the tick length), summed at its entries: what part of the window's user time (the window minus the entries) it was running, not descheduled */
    lkl_u64 fxc_t[LKL_WREC_FXC];                /* the futex entries by outcome (LKL_WREC_FXC_*): cycles ... */
    lkl_u32 fxc_n[LKL_WREC_FXC];                /* ... and counts, whatever the length (the entries that reach Linux: the lease-free fast paths answer before this record) */
    /* Where the thread ran (wrec_place_enter / _leave).  A user interval is from the end of one entry to the start of the next; it is classed by the physical CPU the next entry finds the
     * thread on against the one the previous entry found it on (where its user code ran before): 0 the same CPU, 1 another CPU of the same CCX, 2 the other CCX.  CPU changes = ui_n[1] +
     * ui_n[2], CCX changes = ui_n[2].  Entries answered by the lease-free fast paths are inside an interval. */
    lkl_u64 left_tsc;                           /* the end of the last entry, 0 = none is open */
    lkl_u64 ui_t[3];                            /* TSC cycles of the user intervals by class ... */
    lkl_u32 ui_n[3];                            /* ... and their number */
    lkl_u32 vmig, yields;                       /* entries that ended on another vCPU than the one before; entries that returned with the host reschedule flag set */
    lkl_u32 cpu, vcpu;                          /* the CPU at the last entry's start + 1, the vCPU at its end + 1; 0 = none yet */
    lkl_u32 place_pad;
};

struct lkl_wrec_slow {
    lkl_u64 end_tsc, dur, a0, a1;
    lkl_u32 tid, tgid, nr, kind;
    char comm[16];
};
_Static_assert(sizeof(struct lkl_wrec_slow) == 64, "wrec slow event layout");
_Static_assert(sizeof(struct lkl_wrec_row) == 32 && sizeof(struct lkl_wrec) == 560 + LKL_WREC_CNT * 32 + 8 + LKL_WREC_FXC * 12 + 64, "wrec record layout");

#define LKL_WREC_CCX_SHIFT  3u                  /* PS5: physical CPUs 0-7 are one CCX, 8-15 the other */

/* An entry begins on physical CPU `cpu` at `t0`: the user interval before it ends.  An entry nested in another finds no interval open. */
static inline void
wrec_place_enter(struct lkl_wrec *w, lkl_u32 cpu, lkl_u64 t0)
{
    if (w->left_tsc != 0 && t0 > w->left_tsc) {
        const lkl_u32 last = w->cpu - 1u;
        const unsigned k = cpu == last ? 0u : (cpu >> LKL_WREC_CCX_SHIFT) == (last >> LKL_WREC_CCX_SHIFT) ? 1u : 2u;

        w->ui_n[k]++;
        w->ui_t[k] += t0 - w->left_tsc;
    }
    w->left_tsc = 0;
    w->cpu = cpu + 1u;
}

/* The entry ends at `t1` on virtual CPU `vcpu`; `yield` = the return to user mode finds the host reschedule flag set. */
static inline void
wrec_place_leave(struct lkl_wrec *w, lkl_u32 vcpu, lkl_u32 yield, lkl_u64 t1)
{
    w->vmig += w->vcpu != 0 && w->vcpu != vcpu + 1u;
    w->vcpu = vcpu + 1u;
    w->yields += yield;
    w->left_tsc = t1;
}

struct lkl_wrec_table {
    struct lkl_wrec slot[LKL_WREC_SLOTS];
    lkl_u64 claims, evicts;                     /* records taken, records taken from another live thread */
    lkl_u64 slow_n;                             /* ring events produced: event i is ring[i % LKL_WREC_SLOW_RING] */
    struct lkl_wrec_slow ring[LKL_WREC_SLOW_RING];
};

/* The reader's side of the table in vec_dispatch.c (the table is that file's own). */
lkl_u32 lkl_vec_wrec_read(lkl_u32 slot, struct lkl_wrec *out);      /* 1 and *out = a copy of the record in `slot`, 0 = free */
struct lkl_ktask;
int lkl_vec_inflight(const struct lkl_ktask *kt, lkl_u32 *kind, lkl_u32 *nr, lkl_u64 *a0, lkl_u64 *a1, char comm[16]); /* the entry kt's thread is inside: 1, 0 = none */
lkl_u32 lkl_vec_wrec_slow_read(lkl_u64 from, struct lkl_wrec_slow *out, lkl_u32 max, lkl_u64 *next, lkl_u64 *lost);
void lkl_vec_wrec_stats(lkl_u64 *claims, lkl_u64 *evicts, lkl_u64 *slow_n);
void lkl_vec_wrec_clear(void);                                      /* BOOT: forget the previous boot's records */

static inline lkl_u32
wrec_hash(lkl_u64 owner)
{
    return (lkl_u32)(((owner >> 4) * 0x9E3779B97F4A7C15ull) >> 40) & (LKL_WREC_SLOTS - 1u);
}

static inline void
wrec_zero(void *p, unsigned long n)
{
    volatile unsigned char *b = p;

    while (n--)
        *b++ = 0;
}

/* Copy of n bytes (a multiple of 8) by words: the core is freestanding with no memcpy of its own for the compiler to call. */
static inline void
wrec_copy(void *dst, const void *src, unsigned long n)
{
    lkl_u64 *d = dst;
    const lkl_u64 *s = src;

    for (n /= sizeof(lkl_u64); n != 0; n--)
        *d++ = __atomic_load_n(s++, __ATOMIC_RELAXED);
}

static inline void
wrec_name(struct lkl_wrec *w, const char *name)
{
    unsigned i;

    if (name == (const char *)0)
        return;
    for (i = 0; i < sizeof(w->comm) - 1u && name[i] != 0; i++)
        w->comm[i] = name[i];
    w->comm[i] = 0;
}

/* The record of `owner` (a ktask address; tid and tgid its Linux ids): the one it has, or the first free one of the pool.  Only when every record is a live thread's does the coldest (by total time)
 * of the LKL_WREC_PROBES slots from the owner's hash give its record up, and that is counted (`evicts`); its owner finds the claim word changed at its next entry and takes another. */
static inline struct lkl_wrec *
wrec_claim(struct lkl_wrec_table *t, lkl_u64 owner, lkl_u32 tid, lkl_u32 tgid, const char *name)
{
    lkl_u32 h = wrec_hash(owner), i, victim = h;
    struct lkl_wrec *w;
    lkl_u64 least = ~0ull;

    for (i = 0; i < LKL_WREC_SLOTS; i++) {
        lkl_u64 cur;

        w = &t->slot[(h + i) & (LKL_WREC_SLOTS - 1u)];
        cur = __atomic_load_n(&w->owner, __ATOMIC_ACQUIRE);
        if (cur == owner) {
            if (w->tid == 0) {                  /* the thread's Linux identity was not known at its first entry */
                w->tid = tid;
                w->tgid = tgid;
            } else if (tid != 0 && w->tid != tid) {     /* a record of an earlier thread at the same ktask address that was never unregistered */
                wrec_zero((char *)w + sizeof(w->owner), sizeof(*w) - sizeof(w->owner));
                w->tid = tid;
                w->tgid = tgid;
            }
            return w;
        }
        if (cur == 0 && __atomic_compare_exchange_n(&w->owner, &cur, owner, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            wrec_zero((char *)w + sizeof(w->owner), sizeof(*w) - sizeof(w->owner));
            w->tid = tid;
            w->tgid = tgid;
            wrec_name(w, name);
            __atomic_fetch_add(&t->claims, 1, __ATOMIC_RELAXED);
            return w;
        }
    }
    for (i = 0; i < LKL_WREC_PROBES; i++) {
        w = &t->slot[(h + i) & (LKL_WREC_SLOTS - 1u)];
        if (w->total < least) {
            least = w->total;
            victim = (h + i) & (LKL_WREC_SLOTS - 1u);
        }
    }
    w = &t->slot[victim];
    __atomic_store_n(&w->owner, owner, __ATOMIC_RELEASE);
    wrec_zero((char *)w + sizeof(w->owner), sizeof(*w) - sizeof(w->owner));
    w->tid = tid;
    w->tgid = tgid;
    wrec_name(w, name);
    __atomic_fetch_add(&t->claims, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&t->evicts, 1, __ATOMIC_RELAXED);
    return w;
}

/* The thread is gone (its ktask is unregistered): the record is free for the next one. */
static inline void
wrec_release(struct lkl_wrec_table *t, lkl_u32 slot, lkl_u64 owner)
{
    lkl_u64 cur = owner;

    if (slot < LKL_WREC_SLOTS)
        (void)__atomic_compare_exchange_n(&t->slot[slot].owner, &cur, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* The entry begins: what the thread is in, since when. */
static inline void
wrec_begin(struct lkl_wrec *w, lkl_u32 kind, lkl_u32 nr, lkl_u64 a0, lkl_u64 a1, lkl_u64 t0)
{
    w->cur_nr = nr;
    w->cur_kind = kind;
    w->cur_a0 = a0;
    w->cur_a1 = a1;
    __atomic_store_n(&w->cur_start, t0, __ATOMIC_RELEASE);
}

/* Add `dur` to the row of `key` in rows[0..n), or take a free row, or replace the smallest if `dur` is longer than it; else it goes to `other`. */
static inline void
wrec_row(struct lkl_wrec *w, struct lkl_wrec_row *rows, unsigned n, lkl_u64 key, lkl_u32 aux, lkl_u64 dur)
{
    unsigned i, least = 0;
    struct lkl_wrec_row *r;

    for (i = 0; i < n; i++) {
        r = &rows[i];
        if (r->n != 0 && r->key == key && r->aux == aux) {
            r->n++;
            r->total += dur;
            if (dur > r->max)
                r->max = dur;
            return;
        }
        if (r->n == 0) {
            r->key = key;
            r->aux = aux;
            r->n = 1;
            r->total = r->max = dur;
            return;
        }
        if (r->total < rows[least].total)
            least = i;
    }
    r = &rows[least];
    if (dur > r->total) {
        w->other_n += r->n;
        w->other_total += r->total;
        r->key = key;
        r->aux = aux;
        r->n = 1;
        r->total = r->max = dur;
    } else {
        w->other_n++;
        w->other_total += dur;
    }
}

/* Count the syscall `nr` of `dur` cycles, whatever its length: space-saving over LKL_WREC_CNT rows.  A number takes the row it has, else a free one, else the row with the fewest calls, whose
 * count and time it inherits: a number that makes more than 1 / LKL_WREC_CNT of the thread's calls is always in a row, and a row's n and total are upper bounds that exceed the truth by at
 * most what the least row held. */
static inline void
wrec_cnt(struct lkl_wrec *w, lkl_u32 nr, lkl_u64 dur)
{
    unsigned i, least = 0;
    struct lkl_wrec_row *r;

    for (i = 0; i < LKL_WREC_CNT; i++) {
        r = &w->cnt[i];
        if (r->n != 0 && r->key == nr) {
            r->n++;
            r->total += dur;
            if (dur > r->max)
                r->max = dur;
            return;
        }
        if (r->n == 0) {
            r->key = nr;
            r->n = 1;
            r->total = r->max = dur;
            return;
        }
        if (r->n < w->cnt[least].n)
            least = i;
    }
    r = &w->cnt[least];
    r->key = nr;
    r->n++;
    r->total += dur;
    r->max = dur;
}

/* FUTEX_WAIT, LOCK_PI, WAIT_BITSET, WAIT_REQUEUE_PI, LOCK_PI2 (the private and clock-realtime bits stripped): the ops a thread waits in. */
static inline int
wrec_futex_waits(lkl_u32 op)
{
    op &= 127u;
    return op == 0u || op == 6u || op == 9u || op == 11u || op == 13u;
}

static inline int
wrec_nr_is_futex(lkl_u32 nr)
{
    return nr == LKL_WREC_NR_FUTEX || nr == LKL_WREC_NR_IA32 + LKL_WREC_NR_IA32_FUTEX || nr == LKL_WREC_NR_IA32 + LKL_WREC_NR_IA32_FUTEX64;
}

static inline int
wrec_nr_is_futex_waitv(lkl_u32 nr)
{
    return nr == LKL_WREC_NR_FUTEX_WAITV || nr == LKL_WREC_NR_IA32 + LKL_WREC_NR_FUTEX_WAITV;
}

static inline int
wrec_nr_is_ioctl(lkl_u32 nr)
{
    return nr == LKL_WREC_NR_IOCTL || nr == LKL_WREC_NR_IA32 + LKL_WREC_NR_IA32_IOCTL;
}

/* A call that is a voluntary wait (the thread sleeps until something happens): the futex waits, epoll / poll / select, the sleeps, pause, sigsuspend / sigtimedwait, wait4 / waitid, accept / recv /
 * semop / msgrcv / io_getevents (a daemon's accept4 loop), and the same calls of the ia32 table (pause 29, sigsuspend 72, select 82, wait4 114, _newselect 142, nanosleep 162, poll 168,
 * rt_sigtimedwait 177, rt_sigsuspend 179, epoll_wait 256, clock_nanosleep 267, waitid 284, pselect6 308, ppoll 309, epoll_pwait 319, the time64 variants 407 / 413 / 414 / 421, epoll_pwait2 441).
 * `wait_total` is a thread's time in such calls, WHATEVER THEIR LENGTH: ranked out of its busy time and kept out of the stall ring.  (The first pf222 / pf226 console windows showed why a length
 * threshold does not work: the event loops and job-pool threads of a desktop wait in calls of 1-20 ms, thousands a window, and every one of them was "busy" the whole window; the game's three
 * pool threads sat above its main thread.)  What a thread waits FOR is in its futex rows, which a listed thread keeps. */
static inline int
wrec_is_wait(lkl_u32 kind, lkl_u32 nr, lkl_u64 a1)
{
    if (kind != LKL_WREC_K_SYSCALL)
        return 0;
    if (wrec_nr_is_futex(nr))
        return wrec_futex_waits((lkl_u32)a1);
    switch (nr) {
    case 7: case 23: case 34: case 35: case 61: case 128: case 130: case 230: case 232: case 247: case 270: case 271: case 281: case 441:
    case 43: case 45: case 47: case 65: case 70: case 208: case 220: case 243: case 288: case 299:       /* accept, recvfrom, recvmsg, semop, msgrcv, io_getevents, semtimedop, mq_timedreceive, accept4, recvmmsg */
    case LKL_WREC_NR_FUTEX_WAITV:
    case LKL_WREC_NR_IA32 + 7: case LKL_WREC_NR_IA32 + 29: case LKL_WREC_NR_IA32 + 72: case LKL_WREC_NR_IA32 + 82: case LKL_WREC_NR_IA32 + 114:
    case LKL_WREC_NR_IA32 + 142: case LKL_WREC_NR_IA32 + 162: case LKL_WREC_NR_IA32 + 168: case LKL_WREC_NR_IA32 + 177: case LKL_WREC_NR_IA32 + 179:
    case LKL_WREC_NR_IA32 + 256: case LKL_WREC_NR_IA32 + 267: case LKL_WREC_NR_IA32 + 284: case LKL_WREC_NR_IA32 + 308: case LKL_WREC_NR_IA32 + 309:
    case LKL_WREC_NR_IA32 + 319: case LKL_WREC_NR_IA32 + 407: case LKL_WREC_NR_IA32 + 413: case LKL_WREC_NR_IA32 + 414: case LKL_WREC_NR_IA32 + 421:
    case LKL_WREC_NR_IA32 + 441: case LKL_WREC_NR_IA32 + LKL_WREC_NR_FUTEX_WAITV:
        return 1;
    default:
        return 0;
    }
}

/* A call that blocks on something the thread cannot tell is idle or work (a read of a pipe, an eventfd, a socket or a file): when ONE entry lasts LKL_WREC_PARK_TSC or more the thread is parked in
 * it (a daemon's read of its command pipe), not working; its time is idle time like a known voluntary wait's, but the entry stays an event of the stall ring (a read of a file that stalls 1 s is
 * a stall).  read, readv and the ia32 read / readv. */
static inline int
wrec_is_park(lkl_u32 kind, lkl_u32 nr)
{
    return kind == LKL_WREC_K_SYSCALL && (nr == 0 || nr == 19 || nr == LKL_WREC_NR_IA32 + 3 || nr == LKL_WREC_NR_IA32 + 145);
}

/* The entry ends.  `nr` is the syscall number (ia32 entries 1024 + number); kind LKL_WREC_K_*; a0 / a1 the first two arguments (a fault: a0 = the address). */
static inline void
wrec_end(struct lkl_wrec_table *t, struct lkl_wrec *w, lkl_u32 kind, lkl_u32 nr, lkl_u64 a0, lkl_u64 a1, lkl_u64 t0, lkl_u64 t1)
{
    lkl_u64 dur = t1 > t0 ? t1 - t0 : 0;
    int known_wait = wrec_is_wait(kind, nr, a1);
    int waiting = known_wait || (dur >= LKL_WREC_PARK_TSC && wrec_is_park(kind, nr));

    __atomic_store_n(&w->cur_start, 0, __ATOMIC_RELAXED);
    w->n++;
    w->total += dur;
    if (waiting)
        w->wait_total += dur;
    if (dur > w->max)
        w->max = dur;
    if (kind == LKL_WREC_K_SYSCALL)
        wrec_cnt(w, nr, dur);
    if (kind == LKL_WREC_K_FAULT) {
        w->fault_n++;
        w->fault_total += dur;
        if (dur > w->fault_max) {
            w->fault_max = dur;
            w->fault_addr = a0;
        }
    } else if (dur >= LKL_WREC_ROW_TSC) {
        if (kind != LKL_WREC_K_SYSCALL) {
            w->other_n++;
            w->other_total += dur;
        } else if (wrec_nr_is_futex_waitv(nr)) {
            wrec_row(w, w->fx, LKL_WREC_FUTEX, a0, 0x100u, dur);
        } else if (wrec_nr_is_futex(nr) && wrec_futex_waits((lkl_u32)a1)) {
            wrec_row(w, w->fx, LKL_WREC_FUTEX, a0, (lkl_u32)(a1 & 127u), dur);
        } else if (wrec_nr_is_ioctl(nr)) {
            wrec_row(w, w->io, LKL_WREC_IOCTL, (a0 << 32) | (a1 & 0xffffffffull), 0, dur);
        } else {
            wrec_row(w, w->sys, LKL_WREC_SYS, nr, 0, dur);
        }
    }
    if (dur >= LKL_WREC_SLOW_TSC && !known_wait) {
        lkl_u64 i = __atomic_fetch_add(&t->slow_n, 1, __ATOMIC_RELAXED);
        struct lkl_wrec_slow *e = &t->ring[i % LKL_WREC_SLOW_RING];
        unsigned k;

        e->end_tsc = t1;
        e->dur = dur;
        e->a0 = a0;
        e->a1 = a1;
        e->tid = w->tid;
        e->tgid = w->tgid;
        e->nr = nr;
        e->kind = kind;
        for (k = 0; k < sizeof(e->comm); k++)
            e->comm[k] = w->comm[k];
    }
}

/* The class of a futex entry that has ended: `op` is the call's second argument (private and clock bits ignored), `res` the result Linux returned (a negative errno, or what the call
 * returned: the number woken for a wake). */
static inline lkl_u32
wrec_futex_class(lkl_u32 nr, lkl_u64 op, lkl_s64 res)
{
    if (wrec_nr_is_futex_waitv(nr))
        return LKL_WREC_FXC_OTHER;
    switch ((lkl_u32)op & 127u) {
    case 1u:                                    /* FUTEX_WAKE */
    case 10u:                                   /* FUTEX_WAKE_BITSET */
        return res < 0 ? LKL_WREC_FXC_OTHER : res == 0 ? LKL_WREC_FXC_WAKE0 : LKL_WREC_FXC_WAKE1;
    case 0u:                                    /* FUTEX_WAIT */
    case 9u:                                    /* FUTEX_WAIT_BITSET */
        return res == 0 ? LKL_WREC_FXC_WAIT0 : res == -11 ? LKL_WREC_FXC_EAGAIN : res == -110 ? LKL_WREC_FXC_TMO : LKL_WREC_FXC_WERR;
    case 3u:                                    /* FUTEX_REQUEUE */
    case 4u:                                    /* FUTEX_CMP_REQUEUE */
    case 5u:                                    /* FUTEX_WAKE_OP */
        return LKL_WREC_FXC_REQ;
    default:
        return LKL_WREC_FXC_OTHER;
    }
}

/* A futex entry ended after `dur` cycles with result `res`: counted under its class, whatever its length. */
static inline void
wrec_futex(struct lkl_wrec *w, lkl_u32 nr, lkl_u64 op, lkl_s64 res, lkl_u64 dur)
{
    lkl_u32 c = wrec_futex_class(nr, op, res);

    w->fxc_n[c]++;
    w->fxc_t[c] += dur;
}

/* The native thread's user-mode ticks at an entry (`now` = td_uticks, `tick_ns` the tick length): the first call of a record takes the baseline, later ones add the ticks since the previous.  A reading
 * that is not ahead of the baseline (a different native thread behind the same record, a reading older than the baseline: vec_note_user_time guards the same way) adds nothing and takes the
 * baseline over; the pf248 first console run printed run_ms of 2^32 ticks because a wrapped difference was added. */
static inline void
wrec_user(struct lkl_wrec *w, lkl_u32 now, lkl_u32 tick_ns)
{
    lkl_s32 d;

    if (tick_ns == 0)
        return;
    d = (lkl_s32)(now - w->last_uticks);
    if (w->n != 0 && d > 0 && d < 1000000)
        w->user_ns += (lkl_u64)(lkl_u32)d * tick_ns;
    w->last_uticks = now;
}

#endif /* LKL_VEC_WREC_H */
