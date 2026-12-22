/*
 * Host test of the per-thread wait recorder: the record logic (core/vec/vec_wrec.h: the pool of records and the eviction of the coldest only when it is full, release, rows by syscall / futex
 * address / ioctl, the fault counters, the in-flight entry, which calls are voluntary waits and the idle time they make, the ring of stalls) and its printer (core/entry/wrec.c: the window's
 * top threads by BUSY time since the previous window, rows against that window's copy, line bounds, the queue and its per-tick pace, the ring).  The table is the test's own; the accessors
 * the printer calls are the same few lines as core/vec/vec_dispatch.c's (those are driven through the real dispatcher by core/vec/test/vec_host.c, t_wrec).  Time is a number the test
 * chooses: TSC = ns (a 1 GHz TSC, khz = 1e6).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/entry/wrec.c"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { failures++; printf("FAIL %s:%d: %s == %lld, want %s == %lld\n", __FILE__, __LINE__, #a, _a, #b, _b); } } while (0)

struct lkl_host_operations lkl_core_host_ops;

/* the table and the accessors (vec_dispatch.c's lkl_vec_wrec_*) */
static struct lkl_wrec_table T;
lkl_u32 lkl_vec_wrec_read(lkl_u32 slot, struct lkl_wrec *out)
{
    if (slot >= LKL_WREC_SLOTS || T.slot[slot].owner == 0)
        return 0;
    wrec_copy(out, &T.slot[slot], sizeof(*out));
    return out->owner != 0;
}
lkl_u32 lkl_vec_wrec_slow_read(lkl_u64 from, struct lkl_wrec_slow *out, lkl_u32 max, lkl_u64 *next, lkl_u64 *lost)
{
    lkl_u64 n = T.slow_n, i;
    lkl_u32 count;

    *lost = 0;
    if (from > n)
        from = n;
    if (n - from > LKL_WREC_SLOW_RING) {
        *lost = n - from - LKL_WREC_SLOW_RING;
        from = n - LKL_WREC_SLOW_RING;
    }
    count = (lkl_u32)(n - from < max ? n - from : max);
    for (i = 0; i < count; i++)
        wrec_copy(&out[i], &T.ring[(from + i) % LKL_WREC_SLOW_RING], sizeof(out[i]));
    *next = from + count;
    return count;
}
void lkl_vec_wrec_stats(lkl_u64 *claims, lkl_u64 *evicts, lkl_u64 *slow_n) { *claims = T.claims; *evicts = T.evicts; *slow_n = T.slow_n; }
void lkl_vec_wrec_clear(void) { memset(&T, 0, sizeof(T)); }

int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

static char out[1 << 16];
static int longest, nlines, last_tick_lines;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char rec[2048];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    nlines++;
    last_tick_lines++;
    if ((int)l - 1 > longest)
        longest = (int)l - 1;
    if (strlen(out) + l < sizeof(out))
        strcat(out, rec);
    return 0;
}
static void clear_out(void) { out[0] = 0; longest = 0; nlines = 0; }

#define KHZ 1000000ull          /* TSC cycles per ms: 1 GHz */
#define MS(x) ((lkl_u64)(x) * KHZ)
#define S(x) ((lkl_u64)(x) * 1000000000ull)

/* one entry of `ms` milliseconds noted on thread record w */
static void note(struct lkl_wrec *w, lkl_u32 kind, lkl_u32 nr, lkl_u64 a0, lkl_u64 a1, lkl_u64 start_ms, lkl_u64 ms)
{
    wrec_begin(w, kind, nr, a0, a1, MS(start_ms));
    wrec_end(&T, w, kind, nr, a0, a1, MS(start_ms), MS(start_ms + ms));
}

static struct lkl_wrec *thread(lkl_u64 owner, lkl_u32 tid, const char *name)
{
    return wrec_claim(&T, owner, tid, tid - 1, name);
}

/* an entry of no length at `at_ms`, on CPU `cpu`, leaving on vCPU `vcpu`: the user interval since the entry before ends */
static void placed(struct lkl_wrec *w, lkl_u32 cpu, lkl_u32 vcpu, lkl_u32 yield, lkl_u64 at_ms)
{
    wrec_place_enter(w, cpu, MS(at_ms));
    wrec_place_leave(w, vcpu, yield, MS(at_ms));
}
/* a thread that is its own process (tgid = tid): the main thread of its process is itself */
static struct lkl_wrec *solo(lkl_u64 owner, lkl_u32 tid, const char *name)
{
    return wrec_claim(&T, owner, tid, tid, name);
}

/* a tick: print what is due, count the lines of this tick */
static void tick(lkl_u64 ns)
{
    last_tick_lines = 0;
    lkl_wrec_tick(ns, ns, KHZ);
}

static const char *line_with(const char *needle, const char *from)
{
    const char *p = strstr(from ? from : out, needle);
    return p;
}

/* the value of key `k=` in the line starting at `line` (to its newline), as a string in a static buffer */
static const char *val(const char *line, const char *k)
{
    static char buf[64];
    const char *nl = strchr(line, '\n'), *p = line;
    size_t kl = strlen(k);

    while ((p = strstr(p, k)) != NULL && p < nl) {
        if ((p == line || p[-1] == ' ') && p[kl] == '=') {
            size_t n = 0;
            p += kl + 1;
            while (p[n] != ' ' && p[n] != '\n' && n < sizeof(buf) - 1)
                n++;
            memcpy(buf, p, n);
            buf[n] = 0;
            return buf;
        }
        p++;
    }
    return "";
}

static void t_record(void)
{
    struct lkl_wrec *a, *b;
    lkl_u64 c0, e0, s0;
    lkl_u32 i, firstslot;

    lkl_vec_wrec_clear();
    /* claim: the same owner gets the same record; another owner another one; the Linux identity learned late is adopted */
    a = thread(0x1000, 0, "early");
    CHECK_EQ(a->tid, 0);
    CHECK(thread(0x1000, 777, "early") == a);
    CHECK_EQ(a->tid, 777);
    CHECK_EQ(a->tgid, 776);
    b = thread(0x2000, 778, "other");
    CHECK(b != a);
    CHECK(!strcmp(a->comm, "early") && !strcmp(b->comm, "other"));
    /* an owner at a reused ktask address with another tid starts again */
    note(a, LKL_WREC_K_SYSCALL, 7, 0, 0, 0, 5);
    CHECK_EQ(a->n, 1);
    CHECK(thread(0x1000, 900, "reborn") == a);
    CHECK_EQ(a->n, 0);
    CHECK_EQ(a->tid, 900);

    /* a short entry is counted and makes no row; a long one makes one */
    note(b, LKL_WREC_K_SYSCALL, 39, 0, 0, 0, 0);
    CHECK_EQ(b->n, 1);
    CHECK_EQ(b->sys[0].n, 0);
    note(b, LKL_WREC_K_SYSCALL, 17, 0, 0, 10, 3);
    CHECK_EQ(b->sys[0].n, 1);
    CHECK_EQ(b->sys[0].key, 17);
    CHECK_EQ(b->sys[0].total, MS(3));
    note(b, LKL_WREC_K_SYSCALL, 17, 0, 0, 20, 9);
    CHECK_EQ(b->sys[0].n, 2);
    CHECK_EQ(b->sys[0].total, MS(12));
    CHECK_EQ(b->sys[0].max, MS(9));
    CHECK_EQ(b->total, MS(12));
    CHECK_EQ(b->max, MS(9));
    CHECK_EQ(b->wait_total, 0);

    /* futex: a wait is a row of its address (op in aux), a wake is an ordinary syscall row; futex_waitv has op 256 */
    note(b, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 9 | 128, 30, 4);
    note(b, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 9 | 128, 40, 6);
    note(b, LKL_WREC_K_SYSCALL, 202, 0x7f1c00b0, 0 | 128, 50, 1);
    note(b, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 1 | 128, 60, 2);          /* FUTEX_WAKE */
    note(b, LKL_WREC_K_SYSCALL, 449, 0x1000, 0, 70, 1);
    CHECK_EQ(b->fx[0].key, 0x7f1c00a0);
    CHECK_EQ(b->fx[0].n, 2);
    CHECK_EQ(b->fx[0].aux, 9);
    CHECK_EQ(b->fx[0].total, MS(10));
    CHECK_EQ(b->fx[1].key, 0x7f1c00b0);
    CHECK_EQ(b->fx[1].aux, 0);
    CHECK_EQ(b->fx[2].aux, 0x100);
    CHECK(b->fx[3].n == 0);
    {
        unsigned wake = 0;
        for (i = 0; i < LKL_WREC_SYS; i++)
            if (b->sys[i].n && b->sys[i].key == 202)
                wake = b->sys[i].n;
        CHECK_EQ(wake, 1);
    }
    CHECK_EQ(b->wait_total, MS(12));                                        /* 4 + 6 + 1 ms of futex waits and 1 ms of futex_waitv: every wait counts, the wake does not */
    /* ioctl: fd and request */
    note(b, LKL_WREC_K_SYSCALL, 16, 14, 0xc0406449ull, 80, 2);
    CHECK_EQ(b->io[0].key, (14ull << 32) | 0xc0406449ull);
    /* an ia32 call (1024 + number; the caller passes ebx / ecx as a0 / a1): plain calls are sys rows under the tagged number, a futex wait is a row of its address and an ioctl one of its fd and request,
     * the same rows as the x86-64 calls make (a 32-bit game's futex and ioctl are 1024 + 240 and 1024 + 54) */
    note(b, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 3, 0, 0, 90, 2);
    note(b, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 240, 0xf40c0878ull, 9 | 128, 92, 3);
    note(b, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 240, 0xf40c0878ull, 1 | 128, 95, 2);            /* wake: a sys row */
    note(b, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 54, 14, 0xc0406449ull, 97, 2);
    CHECK_EQ(b->fx[3].key, 0xf40c0878ull);
    CHECK_EQ(b->fx[3].aux, 9);
    CHECK_EQ(b->fx[3].n, 1);
    CHECK_EQ(b->io[0].n, 2);                                                                      /* the same fd and request as the x86-64 ioctl above: one row */
    {
        unsigned has_read = 0, has_wake = 0, has_ioctl = 0;
        for (i = 0; i < LKL_WREC_SYS; i++) {
            has_read |= b->sys[i].n && b->sys[i].key == LKL_WREC_NR_IA32 + 3;
            has_wake |= b->sys[i].n && b->sys[i].key == LKL_WREC_NR_IA32 + 240;
            has_ioctl |= b->sys[i].n && b->sys[i].key == LKL_WREC_NR_IA32 + 54;
        }
        CHECK(has_read && has_wake && !has_ioctl);
    }
    /* a fault: always counted, longest and its address; no row, however long */
    note(b, LKL_WREC_K_FAULT, 14, 0x7f0012345000ull, 0, 100, 0);
    note(b, LKL_WREC_K_FAULT, 14, 0x7f0099999000ull, 0, 101, 7);
    note(b, LKL_WREC_K_FAULT, 14, 0x7f0000001000ull, 0, 110, 3);
    CHECK_EQ(b->fault_n, 3);
    CHECK_EQ(b->fault_total, MS(10));
    CHECK_EQ(b->fault_max, MS(7));
    CHECK_EQ(b->fault_addr, 0x7f0099999000ull);
    /* other kinds are time only */
    note(b, LKL_WREC_K_OTHER, 2, 0, 0, 120, 4);
    CHECK_EQ(b->other_total, MS(4));
    /* in flight: set at the start, gone at the end */
    wrec_begin(b, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 9, MS(130));
    CHECK_EQ(b->cur_start, MS(130));
    CHECK_EQ(b->cur_nr, 202);
    wrec_end(&T, b, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 9, MS(130), MS(131));
    CHECK_EQ(b->cur_start, 0);
    /* rows full: a longer key replaces the smallest (its time goes to `other`), a shorter one only goes to `other` */
    {
        struct lkl_wrec *r = thread(0x3000, 790, "rows");
        lkl_u64 other0;

        for (i = 0; i < LKL_WREC_SYS; i++)
            note(r, LKL_WREC_K_SYSCALL, 100 + i, 0, 0, i * 10, 5 + i);       /* nr 100..105: 5..10 ms */
        CHECK_EQ(r->other_total, 0);
        other0 = r->other_total;
        note(r, LKL_WREC_K_SYSCALL, 200, 0, 0, 100, 1);                      /* 1 ms < the smallest (5 ms): `other` only */
        CHECK_EQ(r->other_n, 1);
        CHECK_EQ(r->other_total, other0 + MS(1));
        note(r, LKL_WREC_K_SYSCALL, 201, 0, 0, 110, 50);                      /* 50 ms: replaces nr 100 (5 ms) */
        {
            int has100 = 0, has201 = 0;
            for (i = 0; i < LKL_WREC_SYS; i++) {
                has100 |= r->sys[i].n && r->sys[i].key == 100;
                has201 |= r->sys[i].n && r->sys[i].key == 201;
            }
            CHECK(!has100 && has201);
        }
        CHECK_EQ(r->other_total, other0 + MS(1) + MS(5));
    }
    /* the ring: a stalled entry (LKL_WREC_SLOW_TSC or more) that is not a voluntary wait is an event of the thread; shorter ones are not */
    lkl_vec_wrec_stats(&c0, &e0, &s0);
    note(b, LKL_WREC_K_SYSCALL, 17, 5, 6, 200, 100);
    lkl_vec_wrec_stats(&c0, &e0, &s0);
    CHECK_EQ(s0, 0);
    wrec_end(&T, b, LKL_WREC_K_SYSCALL, 17, 5, 6, 0, LKL_WREC_SLOW_TSC);
    lkl_vec_wrec_stats(&c0, &e0, &s0);
    CHECK_EQ(s0, 1);
    CHECK_EQ(T.ring[0].tid, 778);
    CHECK_EQ(T.ring[0].nr, 17);
    CHECK_EQ(T.ring[0].a0, 5);
    CHECK_EQ(T.ring[0].dur, LKL_WREC_SLOW_TSC);
    CHECK(!strcmp(T.ring[0].comm, "other"));
    /* an idle thread's 250 ms epoll_wait is the same length and is no stall; its time is wait_total */
    {
        const lkl_u64 w0 = b->wait_total;

        wrec_end(&T, b, LKL_WREC_K_SYSCALL, 232, 5, 6, 0, LKL_WREC_SLOW_TSC);
        lkl_vec_wrec_stats(&c0, &e0, &s0);
        CHECK_EQ(s0, 1);
        CHECK_EQ(b->wait_total, w0 + LKL_WREC_SLOW_TSC);
    }

    /* release: the record is free again */
    firstslot = (lkl_u32)(b - T.slot);
    wrec_release(&T, firstslot, 0x9999);                  /* not the owner: nothing */
    CHECK(T.slot[firstslot].owner == 0x2000);
    wrec_release(&T, firstslot, 0x2000);
    CHECK(T.slot[firstslot].owner == 0);
}

/* which calls are voluntary waits, and the idle time they make */
static void t_wait(void)
{
    struct lkl_wrec *w;
    lkl_u64 idle;

    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 202, 0 | 128));             /* FUTEX_WAIT */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 202, 9 | 128 | 256));       /* FUTEX_WAIT_BITSET, private, clock realtime */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 202, 6));                   /* LOCK_PI */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 202, 11));                  /* FUTEX_WAIT_REQUEUE_PI */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 449, 0));                   /* futex_waitv */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 202, 1 | 128));            /* FUTEX_WAKE */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 202, 3));                  /* FUTEX_REQUEUE */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 202, 5 | 128));            /* FUTEX_WAKE_OP */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 232, 0));                   /* epoll_wait */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 281, 0));                   /* epoll_pwait */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 441, 0));                   /* epoll_pwait2 */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 7, 0));                     /* poll */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 271, 0));                   /* ppoll */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 23, 0));                    /* select */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 270, 0));                   /* pselect6 */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 35, 0));                    /* nanosleep */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 230, 0));                   /* clock_nanosleep */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 34, 0));                    /* pause */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 61, 0));                    /* wait4 */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 247, 0));                   /* waitid */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 128, 0));                   /* rt_sigtimedwait */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 130, 0));                   /* rt_sigsuspend */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 240, 9));       /* ia32 futex wait */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 240, 1));      /* ia32 futex wake */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 422, 9 | 128)); /* ia32 futex_time64 wait */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 422, 1));
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 449, 0));       /* ia32 futex_waitv */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 168, 0));       /* ia32 poll */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 256, 0));       /* ia32 epoll_wait */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 319, 0));       /* ia32 epoll_pwait */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 441, 0));       /* ia32 epoll_pwait2 */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 142, 0));       /* ia32 _newselect */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 309, 0));       /* ia32 ppoll */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 162, 0));       /* ia32 nanosleep */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 267, 0));       /* ia32 clock_nanosleep */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 114, 0));       /* ia32 wait4 */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 7, 0));         /* ia32 waitpid */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 329, 0));      /* ia32 epoll_create1 */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 54, 0));       /* ia32 ioctl */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 0, 0));                    /* read */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 17, 0));                   /* pread64 */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 16, 14));                  /* ioctl */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 9, 0));                    /* mmap */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 3, 0)); /* ia32 read */
    CHECK(!wrec_is_wait(LKL_WREC_K_FAULT, 232, 0));                    /* a fault is never one, whatever its first number is */
    CHECK(!wrec_is_wait(LKL_WREC_K_OTHER, 232, 0));

    lkl_vec_wrec_clear();
    w = thread(0x1000, 50, "w");
    /* every voluntary wait is idle time, however short: a 1 ms futex wait of a pool thread and a 30 ms epoll_wait of an event loop are not work */
    note(w, LKL_WREC_K_SYSCALL, 232, 0, 0, 0, 30);
    CHECK_EQ(w->wait_total, MS(30));
    CHECK_EQ(w->total, MS(30));
    note(w, LKL_WREC_K_SYSCALL, 202, 0x7f00, 9 | 128, 6, 1);
    CHECK_EQ(w->wait_total, MS(31));
    wrec_end(&T, w, LKL_WREC_K_SYSCALL, 232, 0, 0, 0, 1);                      /* one TSC cycle */
    CHECK_EQ(w->wait_total, MS(31) + 1);
    note(w, LKL_WREC_K_SYSCALL, 202, 0x7f00, 9 | 128, 10, 100);                /* a 100 ms futex wait */
    idle = MS(131) + 1;
    CHECK_EQ(w->wait_total, idle);
    note(w, LKL_WREC_K_SYSCALL, 202, 0x7f00, 1 | 128, 120, 100);              /* a long wake is not */
    note(w, LKL_WREC_K_SYSCALL, 0, 3, 0, 220, 100);                            /* nor a long read */
    note(w, LKL_WREC_K_SYSCALL, 16, 14, 1, 320, 100);                          /* nor a long ioctl */
    note(w, LKL_WREC_K_FAULT, 14, 0x7f0012345000ull, 0, 420, 100);            /* nor a long fault */
    CHECK_EQ(w->wait_total, idle);
    CHECK_EQ(w->total, MS(131) + 1 + MS(400));
    /* the futex row of the waits is there: the listed thread says what it waited for */
    CHECK_EQ(w->fx[0].key, 0x7f00);
    CHECK_EQ(w->fx[0].n, 2);
    CHECK_EQ(w->fx[0].total, MS(101));
    /* a 32-bit game's futex wait (ia32 240: ebx = the address, ecx = the op) is the same: a row of its address, idle time when long; its wake and its ioctl are not */
    note(w, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 240, 0xf40c0878ull, 9 | 128, 600, 100);
    CHECK_EQ(w->wait_total, idle + MS(100));
    CHECK_EQ(w->fx[1].key, 0xf40c0878ull);
    CHECK_EQ(w->fx[1].aux, 9);
    CHECK_EQ(w->fx[1].total, MS(100));
    note(w, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 240, 0xf40c0878ull, 1 | 128, 700, 100);
    note(w, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 54, 14, 0xc0406449ull, 800, 100);
    CHECK_EQ(w->wait_total, idle + MS(100));
    CHECK_EQ(w->fx[1].n, 1);
    CHECK_EQ(w->io[1].key, (14ull << 32) | 0xc0406449ull);
    CHECK_EQ(w->io[1].total, MS(100));
    /* the calls of a daemon's accept loop are voluntary waits */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 43, 0));                    /* accept */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 288, 0));                   /* accept4 */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 45, 0));                    /* recvfrom */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 47, 0));                    /* recvmsg */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 299, 0));                   /* recvmmsg */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 65, 0));                    /* semop */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 220, 0));                   /* semtimedop */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 70, 0));                    /* msgrcv */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 208, 0));                   /* io_getevents */
    CHECK(wrec_is_wait(LKL_WREC_K_SYSCALL, 243, 0));                   /* mq_timedreceive */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 44, 0));                   /* sendto */
    CHECK(!wrec_is_wait(LKL_WREC_K_SYSCALL, 46, 0));                   /* sendmsg */
    /* a read, readv (and the ia32 ones) is parked when ONE entry lasts LKL_WREC_PARK_TSC: idle time, and still an event of the ring; shorter: busy time; an ioctl never */
    {
        lkl_u64 c0, e0, s0, s1;

        lkl_vec_wrec_clear();
        w = thread(0x2000, 51, "p");
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, 0, 3, 0, 0, LKL_WREC_PARK_TSC - 1);
        CHECK_EQ(w->wait_total, 0);
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, 0, 3, 0, 0, LKL_WREC_PARK_TSC);
        CHECK_EQ(w->wait_total, LKL_WREC_PARK_TSC);
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, 19, 3, 0, 0, LKL_WREC_PARK_TSC);                          /* readv */
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 3, 3, 0, 0, LKL_WREC_PARK_TSC);        /* ia32 read */
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 145, 3, 0, 0, LKL_WREC_PARK_TSC);      /* ia32 readv */
        CHECK_EQ(w->wait_total, 4 * LKL_WREC_PARK_TSC);
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, 16, 14, 0xc0406449ull, 0, LKL_WREC_PARK_TSC);             /* an ioctl blocked this long is the thing to find */
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, LKL_WREC_NR_IA32 + 54, 14, 0xc0406449ull, 0, LKL_WREC_PARK_TSC);
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, 17, 3, 0, 0, LKL_WREC_PARK_TSC);                          /* pread64 */
        CHECK_EQ(w->wait_total, 4 * LKL_WREC_PARK_TSC);
        lkl_vec_wrec_stats(&c0, &e0, &s0);
        CHECK_EQ(s0, 8);                                          /* all eight entries are stalls of the ring (>= 168 ms), the parked reads included: a read parked 0.67 s is idle time but still an event */
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, 288, 3, 0, 0, LKL_WREC_PARK_TSC);                         /* accept4: a known wait: idle, NOT an event */
        lkl_vec_wrec_stats(&c0, &e0, &s1);
        CHECK_EQ(s1, s0);
        CHECK_EQ(w->wait_total, 5 * LKL_WREC_PARK_TSC);
    }
}

/* the pool: a thread takes any free record; only a full table evicts, and the coldest of the probed ones */
static void t_pool(void)
{
    lkl_u64 owners[3 * LKL_WREC_PROBES], o, c, e, s;
    struct lkl_wrec *w[3 * LKL_WREC_PROBES], *x;
    unsigned n = 0, i, j, h0 = 5, h, live = 0;
    const unsigned mask = LKL_WREC_SLOTS - 1u;

    /* more owners than a probe window, all of one bucket: each gets a record, none is evicted, each finds its own again */
    lkl_vec_wrec_clear();
    for (o = 0x10000; n < 3 * LKL_WREC_PROBES; o += 16)
        if (wrec_hash(o) == h0)
            owners[n++] = o;
    for (i = 0; i < n; i++) {
        w[i] = wrec_claim(&T, owners[i], 1000 + i, 1, "t");
        for (j = 0; j < i; j++)
            CHECK(w[j] != w[i]);
    }
    lkl_vec_wrec_stats(&c, &e, &s);
    CHECK_EQ(c, n);
    CHECK_EQ(e, 0);
    for (i = 0; i < n; i++)
        CHECK(wrec_claim(&T, owners[i], 1000 + i, 1, "t") == w[i]);
    lkl_vec_wrec_stats(&c, &e, &s);
    CHECK_EQ(c, n);

    /* every record taken, by distinct threads, with no eviction */
    lkl_vec_wrec_clear();
    for (i = 0; i < LKL_WREC_SLOTS; i++)
        wrec_claim(&T, 0x100000ull + 16ull * i, 2000 + i, 1, "t");
    for (i = 0; i < LKL_WREC_SLOTS; i++)
        live += T.slot[i].owner != 0;
    CHECK_EQ(live, LKL_WREC_SLOTS);
    lkl_vec_wrec_stats(&c, &e, &s);
    CHECK_EQ(c, LKL_WREC_SLOTS);
    CHECK_EQ(e, 0);
    /* the pool is full: a newcomer takes the coldest of the LKL_WREC_PROBES records from its bucket, and that is counted */
    o = 0x7000000ull;
    h = wrec_hash(o);
    for (i = 0; i < LKL_WREC_SLOTS; i++)
        T.slot[i].total = 1000;
    T.slot[(h + 5u) & mask].total = 1;
    T.slot[(h + LKL_WREC_PROBES) & mask].total = 0;                  /* colder, but not probed */
    T.slot[(h + LKL_WREC_PROBES - 1u) & mask].total = 2;
    x = wrec_claim(&T, o, 3000, 1, "newcomer");
    CHECK(x == &T.slot[(h + 5u) & mask]);
    CHECK_EQ(x->owner, o);
    CHECK_EQ(x->tid, 3000);
    CHECK_EQ(x->total, 0);
    lkl_vec_wrec_stats(&c, &e, &s);
    CHECK_EQ(c, LKL_WREC_SLOTS + 1u);
    CHECK_EQ(e, 1);
    CHECK(wrec_claim(&T, o, 3000, 1, "newcomer") == x);              /* and finds it again */
    CHECK_EQ(T.slot[(h + LKL_WREC_PROBES - 1u) & mask].total, 2);   /* the others are left alone */
    /* a record given back is taken before anything is evicted */
    wrec_release(&T, (h + 9u) & mask, T.slot[(h + 9u) & mask].owner);
    x = wrec_claim(&T, 0x7000010ull, 3001, 1, "second");
    CHECK(x == &T.slot[(h + 9u) & mask]);
    CHECK(x->owner == 0x7000010ull);
    lkl_vec_wrec_stats(&c, &e, &s);
    CHECK_EQ(e, 1);
}

/* every syscall is counted by number whatever its length (the calls too short for a row of `sys`); a fault is not a syscall; the thread's heavy hitters survive a churn of rare numbers */
static void t_count(void)
{
    struct lkl_wrec *w;
    lkl_u64 t = 0;
    lkl_u32 i, nr, has_228 = 0, has_400 = 0, total_n = 0;

    lkl_vec_wrec_clear();
    w = thread(0x5100, 800, "cnt");
    for (i = 0; i < 1000; i++) {                                    /* 1000 calls of 4 us: far below LKL_WREC_ROW_TSC, so no row of `sys` */
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, 228, 0, 0, t, t + 4000);
        t += 5000;
    }
    note(w, LKL_WREC_K_SYSCALL, 3, 0, 0, 10, 1);
    note(w, LKL_WREC_K_SYSCALL, 3, 0, 0, 20, 3);
    CHECK_EQ(w->cnt[0].key, 228);
    CHECK_EQ(w->cnt[0].n, 1000);
    CHECK_EQ(w->cnt[0].total, 4000000);
    CHECK_EQ(w->cnt[0].max, 4000);
    CHECK_EQ(w->cnt[1].key, 3);                                     /* a long call counts too (and has its row of `sys`) */
    CHECK_EQ(w->cnt[1].n, 2);
    CHECK_EQ(w->cnt[1].total, MS(4));
    CHECK_EQ(w->cnt[1].max, MS(3));
    CHECK_EQ(w->cnt[2].n, 0);
    for (i = 0; i < LKL_WREC_SYS; i++)
        CHECK(w->sys[i].n == 0 || w->sys[i].key != 228);
    note(w, LKL_WREC_K_FAULT, 14, 0x7f0012345000ull, 0, 30, 2);     /* a fault and another kind are not syscalls */
    note(w, LKL_WREC_K_OTHER, 2, 0, 0, 40, 2);
    for (i = 0; i < LKL_WREC_CNT; i++)
        total_n += w->cnt[i].n;
    CHECK_EQ(total_n, 1002);
    /* the counters fill with rare numbers; the next number takes the row with the fewest calls and inherits its count and time */
    for (nr = 300; nr < 300 + LKL_WREC_CNT - 2u; nr++)
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, nr, 0, 0, t, t + 1000);
    CHECK_EQ(w->cnt[LKL_WREC_CNT - 1u].key, 300 + LKL_WREC_CNT - 3u);
    wrec_end(&T, w, LKL_WREC_K_SYSCALL, 400, 0, 0, t, t + 7000);
    for (i = 0; i < LKL_WREC_CNT; i++) {
        if (w->cnt[i].key == 400) {
            has_400 = 1;
            CHECK_EQ(w->cnt[i].n, 2);                                /* the 1 call of the row it took over + this one */
            CHECK_EQ(w->cnt[i].total, 1000 + 7000);
            CHECK_EQ(w->cnt[i].max, 7000);
            CHECK_EQ(i, 2);                                          /* the first of the rows with the fewest calls (300) */
        }
    }
    CHECK(has_400);
    for (nr = 500; nr < 600; nr++)                                   /* a churn of 100 rare numbers: the two heavy hitters stay and their counts are exact */
        wrec_end(&T, w, LKL_WREC_K_SYSCALL, nr, 0, 0, t, t + 1000);
    for (i = 0; i < LKL_WREC_CNT; i++)
        has_228 |= w->cnt[i].n != 0 && w->cnt[i].key == 228 && w->cnt[i].n == 1000 && w->cnt[i].total == 4000000;
    CHECK(has_228);
}

/* the printer */
static const char *nth_t(const char *from, int n)
{
    const char *p = from;

    while (n-- > 0 && p)
        p = strstr(p + 1, "ps5: wrec t ");
    return p;
}

static void t_print(void)
{
    struct lkl_wrec *A, *B, *C, *D, *E, *F, *G, *H, *I, *J, *K, *W, *M, *W2;
    const char *p, *q;
    int i;

    lkl_vec_wrec_clear();
    memset(&wr, 0, sizeof(wr));
    clear_out();
    A = solo(0x4000, 100, "hl2_linux");
    B = solo(0x5000, 101, "Worker");
    C = solo(0x6000, 102, "steamwebhelper");
    D = solo(0x7000, 103, "kworker");
    E = solo(0x8000, 104, "tiny");
    F = solo(0x9000, 105, "idle");
    G = solo(0xa000, 106, "g");
    H = solo(0xb000, 107, "h");
    I = solo(0xc000, 108, "i");
    J = solo(0xd000, 109, "j");
    K = solo(0xe000, 110, "k");
    W = wrec_claim(&T, 0xf000, 201, 200, "gameWorker");
    M = wrec_claim(&T, 0x10000, 200, 200, "game");
    W2 = wrec_claim(&T, 0x11000, 202, 200, "gameWorker2");
    (void)F;
    tick(S(1));                                                  /* the first tick only sets the baseline */
    CHECK_EQ(nlines, 0);
    /* The window.  A (the game's main thread): 20 short futex waits of 50 ms and one of 300 ms (idle, however short), ioctls 2 s and 0.1 s, syscalls 0.5 / 0.2 / 0.1 s, faults 0.3 s: busy 3200 ms,
     * idle 1300.  B: 3 + 0.2 s of long futex waits (idle 3200) and 750 ms of work.  C: a 1 s epoll_wait only (idle, busy 0: NOT listed, though 1 s is more than D).  D 400, G 300, H 200, E 60, I 10,
     * J 5, K 1 ms of reads.  W (a worker of the process whose main thread is M): 900 ms of reads; M: 5 s of futex wait and a 2 ms mmap. */
    for (i = 0; i < 20; i++)
        note(A, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 9 | 128, 1000 + i * 60, 50);
    note(A, LKL_WREC_K_SYSCALL, 202, 0x7f1c00b0, 9 | 128, 10000, 300);
    note(A, LKL_WREC_K_SYSCALL, 16, 14, 0xc0406449ull, 10400, 2000);
    note(A, LKL_WREC_K_SYSCALL, 16, 15, 0xc0206440ull, 10400, 100);
    note(A, LKL_WREC_K_SYSCALL, 0, 0, 0, 12500, 500);
    note(A, LKL_WREC_K_SYSCALL, 9, 0, 0, 12500, 200);
    note(A, LKL_WREC_K_SYSCALL, 10, 0, 0, 12500, 100);
    for (i = 0; i < 3; i++)
        note(A, LKL_WREC_K_FAULT, 14, 0x7f0012345000ull + i, 0, 13000 + i, 100);
    for (i = 0; i < 3; i++)
        note(B, LKL_WREC_K_SYSCALL, 202, 0x7f2000a0, 0 | 128, 1000 + i * 1000, 1000);
    note(B, LKL_WREC_K_SYSCALL, 202, 0x7f2000b0, 0 | 128, 4000, 200);
    note(B, LKL_WREC_K_SYSCALL, 16, 20, 0xc0406449ull, 5000, 100);
    note(B, LKL_WREC_K_SYSCALL, 16, 21, 0xc0206440ull, 5000, 50);
    note(B, LKL_WREC_K_SYSCALL, 0, 0, 0, 6000, 300);
    note(B, LKL_WREC_K_SYSCALL, 9, 0, 0, 6000, 200);
    note(B, LKL_WREC_K_SYSCALL, 10, 0, 0, 6000, 100);
    note(C, LKL_WREC_K_SYSCALL, 232, 0, 0, 1000, 1000);
    note(D, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 400);
    note(E, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 60);
    note(G, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 300);
    note(H, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 200);
    note(I, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 10);
    note(J, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 5);
    note(K, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 1);
    note(W, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 900);
    note(M, LKL_WREC_K_SYSCALL, 202, 0x7f3000a0, 9 | 128, 1000, 5000);
    note(M, LKL_WREC_K_SYSCALL, 9, 0, 0, 6500, 2);
    note(W2, LKL_WREC_K_SYSCALL, 0, 0, 0, 1000, 250);
    for (i = 0; i < 5; i++)
        wrec_futex(A, 202, 1 | 128, 1, MS(2));
    wrec_futex(A, 202, 9 | 128, -11, MS(1));
    A->user_ns = 7500ull * 1000000ull;
    /* where A ran: user intervals of 3 ms on the same CPU, 7 ms after a move inside CCX 0, 2 ms after a move to CCX 1, 1 and 7 ms on the same CPU, 1 ms back to CPU 7 and 1 ms from 7 to 8
     * (the CCX boundary); an entry nested in another ends no interval; three returns with the reschedule flag set */
    placed(A, 2, 0, 0, 100);
    placed(A, 2, 0, 1, 103);
    placed(A, 4, 3, 0, 110);
    placed(A, 12, 3, 1, 112);
    placed(A, 12, 1, 0, 113);
    wrec_place_enter(A, 12, MS(120));
    wrec_place_enter(A, 12, MS(500));
    wrec_place_leave(A, 1, 1, MS(500));
    placed(A, 7, 1, 0, 501);
    placed(A, 8, 1, 0, 502);
    {
        struct lkl_wrec u;

        wrec_zero(&u, sizeof(u));
        wrec_user(&u, 5, 7813000u); CHECK_EQ(u.user_ns, 0);              /* the first call takes the baseline */
        u.n = 1; wrec_user(&u, 7, 7813000u); CHECK_EQ(u.user_ns, 2ull * 7813000u);
        wrec_user(&u, 7, 7813000u); CHECK_EQ(u.user_ns, 2ull * 7813000u);
        wrec_user(&u, 3, 7813000u); CHECK_EQ(u.user_ns, 2ull * 7813000u);     /* a reading behind the baseline (another native thread): nothing added, no wrapped difference */
        wrec_user(&u, 4, 7813000u); CHECK_EQ(u.user_ns, 3ull * 7813000u);     /* and the baseline moved to it */
    }
    wrec_begin(A, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 9, MS(14500));    /* A is in a futex wait at the end of the window */
    wr.slow_next = T.slow_n;                                     /* the seconds-long entries above are ring events too: they are the ring test's business, not this window's */
    tick(S(10));
    CHECK_EQ(nlines, 0);                                         /* not due */
    tick(S(16));                                                 /* 15 s after the first tick */
    CHECK(longest <= 199);
    CHECK_EQ(last_tick_lines, (int)WR_PER_TICK);                 /* more than one tick of lines: 16 now, the rest at the next ticks */
    CHECK(wr.qn > 0);
    p = line_with("ps5: wrec win ", NULL);
    CHECK(p != NULL);
    if (p) {
        CHECK(!strcmp(val(p, "live"), "14"));
        CHECK(!strcmp(val(p, "busy"), "12"));                    /* C and F have no busy time */
        CHECK(!strcmp(val(p, "top"), "9"));                      /* eight ranked and the main thread of the workers' process */
        CHECK(!strcmp(val(p, "ms"), "15000"));
        CHECK(!strcmp(val(p, "busy_ms"), "6078"));
        CHECK(!strcmp(val(p, "seq"), "1"));
    }
    for (i = 17; i < 30; i++)
        tick(S(i));
    CHECK(wr.qn == 0);
    CHECK(longest <= 199);
    /* the top eight by BUSY time (not a voluntary wait), longest first, and the main thread of the process of the ranked W (M: 2 ms of work and 5 s of futex wait: not ranked, listed after them);
     * J (5 ms), K (1 ms), the idle F and the epoll waiter C are not there */
    p = line_with("ps5: wrec t ", NULL);
    CHECK(p != NULL);
    if (p) {
        CHECK(!strcmp(val(p, "tid"), "100"));
        CHECK(!strcmp(val(p, "busy_ms"), "3200"));
        CHECK(!strcmp(val(p, "wait_ms"), "2800"));                /* 20 x 50 ms and 300 ms of futex waits (idle, however short) and the 1.5 s of the wait it is in now */
        CHECK(!strcmp(val(p, "usr_ms"), "9000"));                 /* 15000 - (3200 + 2800): the time outside any entry (user code) */
        CHECK(!strcmp(val(p, "n"), "29"));                       /* 20 + 1 futex waits, 2 ioctls, 3 syscalls, 3 faults */
        CHECK(!strcmp(val(p, "cum"), "1"));
        CHECK(strstr(p, "hl2_linux") != NULL && strstr(p, "hl2_linux") < strchr(p, '\n'));
        CHECK(!strcmp(val(p, "flt"), "3/300/100@7f0012345000"));
        CHECK(!strcmp(val(p, "cur"), "1:202/1500/7f1c00a0/9"));  /* in a futex wait since 14.5 s, the tick is at 16 s */
        CHECK(!strcmp(val(p, "max_ms"), "2000"));
        CHECK(!strcmp(val(p, "other"), "0"));
        CHECK(strstr(p, " cur=") > strstr(p, " other="));       /* the long field is the last: a cut line loses only it */
        q = nth_t(p, 1);
        CHECK(q && !strcmp(val(q, "tid"), "201") && !strcmp(val(q, "busy_ms"), "900"));
        q = nth_t(p, 2);
        CHECK(q && !strcmp(val(q, "tid"), "101") && !strcmp(val(q, "busy_ms"), "750") && !strcmp(val(q, "wait_ms"), "3200") && !strcmp(val(q, "n"), "9"));
        q = nth_t(p, 3);
        CHECK(q && !strcmp(val(q, "tid"), "103"));
        q = nth_t(p, 4);
        CHECK(q && !strcmp(val(q, "tid"), "106"));
        q = nth_t(p, 5);
        CHECK(q && !strcmp(val(q, "tid"), "202"));
        q = nth_t(p, 6);
        CHECK(q && !strcmp(val(q, "tid"), "107"));
        q = nth_t(p, 7);
        CHECK(q && !strcmp(val(q, "tid"), "104"));
        q = nth_t(p, 8);
        CHECK(q && !strcmp(val(q, "tid"), "200") && !strcmp(val(q, "tgid"), "200") && !strcmp(val(q, "busy_ms"), "2") && !strcmp(val(q, "wait_ms"), "5000") && !strcmp(val(q, "usr_ms"), "9998"));
        q = nth_t(p, 9);
        CHECK(q == NULL);
    }
    p = line_with("ps5: wrec f seq=1 tid=200 ", NULL);                    /* the main thread's futex row says what it waited for */
    CHECK(p && !strcmp(val(p, "addr"), "7f3000a0") && !strcmp(val(p, "ms"), "5000"));
    CHECK(strstr(out, "tid=102") == NULL && strstr(out, "tid=105") == NULL && strstr(out, "tid=108") == NULL && strstr(out, "tid=109") == NULL && strstr(out, "tid=110") == NULL);
    CHECK(strstr(strstr(out, "ps5: wrec t seq=1 tid=200 ") + 1, "ps5: wrec t seq=1 tid=200 ") == NULL);       /* two ranked workers of its process: the main thread is listed once */
    /* A's rows: the three syscalls, the two futex addresses (longest first, the idle wait among them), the two ioctls; B's the same shape */
    p = line_with("ps5: wrec f seq=1 tid=100 ", NULL);
    CHECK(p && !strcmp(val(p, "addr"), "7f1c00a0") && !strcmp(val(p, "op"), "9") && !strcmp(val(p, "n"), "20") && !strcmp(val(p, "ms"), "1000") && !strcmp(val(p, "max_ms"), "50"));
    q = p ? line_with("ps5: wrec f seq=1 tid=100 ", strchr(p, '\n')) : NULL;
    CHECK(q && !strcmp(val(q, "addr"), "7f1c00b0") && !strcmp(val(q, "ms"), "300"));
    p = line_with("ps5: wrec i seq=1 tid=100 ", NULL);
    CHECK(p && !strcmp(val(p, "fd"), "14") && !strcmp(val(p, "req"), "c0406449") && !strcmp(val(p, "ms"), "2000"));
    q = p ? line_with("ps5: wrec i seq=1 tid=100 ", strchr(p, '\n')) : NULL;
    CHECK(q && !strcmp(val(q, "fd"), "15") && !strcmp(val(q, "req"), "c0206440") && !strcmp(val(q, "ms"), "100"));
    p = line_with("ps5: wrec x tid=100 ", NULL);                          /* the host's run time and the futex entries by outcome: A ran 7500 ms of the window, made five wakes that woke one (2 ms each) and a wait that found the word changed (1 ms) */
    CHECK(p && !strcmp(val(p, "run_ms"), "7500") && !strcmp(val(p, "wk1"), "5/10000") && !strcmp(val(p, "eag"), "1/1000") && !strcmp(val(p, "wk0"), "0/0"));
    p = line_with("ps5: wrec m tid=100 ", NULL);
    CHECK(p && !strcmp(val(p, "mig"), "4/3") && !strcmp(val(p, "vmig"), "2") && !strcmp(val(p, "yld"), "3") && !strcmp(val(p, "same"), "3/11000") && !strcmp(val(p, "ccx"), "1/7000") &&
          !strcmp(val(p, "xccx"), "3/4000"));
    p = line_with("ps5: wrec s seq=1 tid=100 ", NULL);
    CHECK(p && !strcmp(val(p, "nr"), "0") && !strcmp(val(p, "ms"), "500"));
    q = p ? line_with("ps5: wrec s seq=1 tid=100 ", strchr(p, '\n')) : NULL;
    CHECK(q && !strcmp(val(q, "nr"), "9") && !strcmp(val(q, "ms"), "200"));
    p = line_with("ps5: wrec c seq=1 tid=100 ", NULL);                   /* the most frequent calls of any length: the 21 futex waits (not the longest by time), the 2 ioctls, the first single call */
    CHECK(p && !strcmp(val(p, "nr"), "202") && !strcmp(val(p, "n"), "21") && !strcmp(val(p, "us"), "1300000") && !strcmp(val(p, "max_us"), "300000"));
    q = p ? line_with("ps5: wrec c seq=1 tid=100 ", strchr(p, '\n')) : NULL;
    CHECK(q && !strcmp(val(q, "nr"), "16") && !strcmp(val(q, "n"), "2") && !strcmp(val(q, "us"), "2100000"));
    q = q ? line_with("ps5: wrec c seq=1 tid=100 ", strchr(q, '\n')) : NULL;
    CHECK(q && !strcmp(val(q, "nr"), "0") && !strcmp(val(q, "n"), "1") && !strcmp(val(q, "us"), "500000"));
    CHECK(q == NULL || line_with("ps5: wrec c seq=1 tid=100 ", strchr(q, '\n')) == NULL);       /* three rows at most */
    p = line_with("ps5: wrec f seq=1 tid=101 ", NULL);
    CHECK(p && !strcmp(val(p, "addr"), "7f2000a0") && !strcmp(val(p, "op"), "0") && !strcmp(val(p, "ms"), "3000") && !strcmp(val(p, "n"), "3"));

    /* window 2: A waits 4 x 50 ms more on the same futex, the wait it was in ends after 1.5 s and 60 ms on another (all idle), and works 260 ms in an ioctl; K (the tenth in window 1: not listed) works 2 s; the others nothing */
    clear_out();
    for (i = 0; i < 4; i++)
        note(A, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 9 | 128, 17000 + i * 100, 50);
    wrec_end(&T, A, LKL_WREC_K_SYSCALL, 202, 0x7f1c00a0, 9, MS(14500), MS(16000));
    note(A, LKL_WREC_K_SYSCALL, 202, 0x7f1c00c0, 9 | 128, 22000, 60);
    note(A, LKL_WREC_K_SYSCALL, 16, 14, 0xc0406449ull, 17500, 260);
    note(K, LKL_WREC_K_SYSCALL, 17, 0, 0, 17000, 2000);                   /* a pread64 (a 2 s read would be parked: idle time) */
    placed(A, 8, 1, 1, 20000);                                            /* 19498 ms on the same CPU ... */
    placed(A, 10, 2, 0, 20005);                                           /* ... then 5 ms after a move inside CCX 1, on another vCPU */
    wr.slow_next = T.slow_n;
    for (i = 31; i < 45; i++)
        tick(S(i));
    p = line_with("ps5: wrec m tid=100 ", NULL);                          /* the window's, not since the thread started */
    CHECK(p && !strcmp(val(p, "mig"), "1/0") && !strcmp(val(p, "vmig"), "1") && !strcmp(val(p, "yld"), "1") && !strcmp(val(p, "same"), "1/19498000") && !strcmp(val(p, "ccx"), "1/5000") &&
          !strcmp(val(p, "xccx"), "0/0"));
    p = line_with("ps5: wrec win ", NULL);
    CHECK(p && !strcmp(val(p, "seq"), "2") && !strcmp(val(p, "busy"), "2") && !strcmp(val(p, "top"), "2") && !strcmp(val(p, "busy_ms"), "2260"));
    p = line_with("ps5: wrec t seq=2 tid=100 ", NULL);
    CHECK(p && !strcmp(val(p, "cum"), "0"));                    /* listed before: the window's figures */
    if (p) {
        CHECK(!strcmp(val(p, "n"), "7"));                       /* 4 futex waits + the wait that ended + 1 more + the ioctl */
        CHECK(!strcmp(val(p, "cur"), "-"));
        CHECK(!strcmp(val(p, "flt"), "0/0/100@7f0012345000"));
        CHECK(!strcmp(val(p, "busy_ms"), "260"));
        CHECK(!strcmp(val(p, "wait_ms"), "260"));                 /* 4 x 50 + 60: the 1.5 s wait that ended is not counted again (window 1 had its 1.5 s while it was in flight) */
        CHECK(!strcmp(val(p, "usr_ms"), "14480"));                /* 15000 - (260 + 260): the time outside any entry */
    }
    p = line_with("ps5: wrec f seq=2 tid=100 addr=7f1c00a0 ", NULL);
    CHECK(p && !strcmp(val(p, "n"), "5") && !strcmp(val(p, "ms"), "1700"));    /* the window's: 4 x 50 ms + 1.5 s, not the 20 x 50 ms + 300 ms since the start */
    p = line_with("ps5: wrec f seq=2 tid=100 addr=7f1c00c0 ", NULL);
    CHECK(p && !strcmp(val(p, "n"), "1") && !strcmp(val(p, "ms"), "60"));
    p = line_with("ps5: wrec i seq=2 tid=100 ", NULL);
    CHECK(p && !strcmp(val(p, "fd"), "14") && !strcmp(val(p, "req"), "c0406449") && !strcmp(val(p, "ms"), "260") && !strcmp(val(p, "n"), "1"));
    CHECK(line_with("ps5: wrec s seq=2 tid=100", NULL) == NULL);               /* and no plain syscall */
    p = line_with("ps5: wrec c seq=2 tid=100 ", NULL);                   /* the window's calls, not the 21 since the start */
    CHECK(p && !strcmp(val(p, "nr"), "202") && !strcmp(val(p, "n"), "6") && !strcmp(val(p, "us"), "1760000"));
    q = p ? line_with("ps5: wrec c seq=2 tid=100 ", strchr(p, '\n')) : NULL;
    CHECK(q && !strcmp(val(q, "nr"), "16") && !strcmp(val(q, "n"), "1") && !strcmp(val(q, "us"), "260000"));
    p = line_with("ps5: wrec t seq=2 tid=110 ", NULL);
    CHECK(p && !strcmp(val(p, "cum"), "1") && !strcmp(val(p, "busy_ms"), "2000"));      /* first time listed: the rows are since it started; it ranks by the window */
    CHECK(p && p < line_with("ps5: wrec t seq=2 tid=100 ", NULL));                       /* longest first */
    CHECK(longest <= 199);

    /* the ring: a stall is printed at the next tick with its figures, an idle wait of the same length is not; an overrun says how many were lost */
    clear_out();
    wrec_end(&T, B, LKL_WREC_K_SYSCALL, 17, 0x7f2000a0, 0, 0, LKL_WREC_SLOW_TSC);
    wrec_end(&T, B, LKL_WREC_K_SYSCALL, 232, 1, 2, 0, LKL_WREC_SLOW_TSC);
    tick(S(46));
    p = line_with("ps5: wrec slow ", NULL);
    CHECK(p && !strcmp(val(p, "tid"), "101") && !strcmp(val(p, "nr"), "17") && !strcmp(val(p, "a0"), "7f2000a0") && !strcmp(val(p, "k"), "1"));
    CHECK(p && line_with("ps5: wrec slow ", strchr(p, '\n')) == NULL);
    clear_out();
    for (i = 0; i < (int)LKL_WREC_SLOW_RING + 5; i++)
        wrec_end(&T, B, LKL_WREC_K_SYSCALL, 17, 1, 2, 0, LKL_WREC_SLOW_TSC);
    tick(S(47));
    p = line_with("ps5: wrec slow lost=", NULL);
    CHECK(p != NULL);
    for (i = 48; i < 60; i++)
        tick(S(i));
    CHECK(longest <= 199);
    /* not calibrated: nothing */
    clear_out();
    lkl_wrec_tick(S(100), S(100), 0);
    CHECK_EQ(nlines, 0);
}

/* an entry in flight is credited to the windows it spans (a thread blocked a whole window in one call is all busy or all wait, not user time) and taken back when it ends */
static void t_inflight(void)
{
    struct lkl_wrec *M, *W, *D, *P;
    const char *p;
    int i;

    lkl_vec_wrec_clear();
    memset(&wr, 0, sizeof(wr));
    clear_out();
    M = wrec_claim(&T, 0x30000, 400, 400, "main");
    W = wrec_claim(&T, 0x31000, 401, 400, "worker");
    D = solo(0x32000, 410, "disk");
    P = solo(0x33000, 420, "pipe");
    tick(S(1));
    note(W, LKL_WREC_K_SYSCALL, 0, 0, 0, 5000, 100);                                          /* the worker that makes M's process ranked: M is listed as its main thread */
    wrec_begin(M, LKL_WREC_K_SYSCALL, 202, 0x7f4000a0, 9 | 128, MS(2000));                   /* a futex wait from 2 s */
    wrec_begin(D, LKL_WREC_K_SYSCALL, 16, 14, 0xc0406449ull, MS(1000));                      /* an ioctl from the window's start: not a wait */
    wrec_begin(P, LKL_WREC_K_SYSCALL, 0, 3, 0, MS(1000));                                    /* a read of 15 s: parked in it, idle */
    wr.slow_next = T.slow_n;
    tick(S(16));
    for (i = 17; i < 30; i++)
        tick(S(i));
    p = line_with("ps5: wrec win ", NULL);
    CHECK(p && !strcmp(val(p, "live"), "4") && !strcmp(val(p, "busy"), "2") && !strcmp(val(p, "top"), "3") && !strcmp(val(p, "busy_ms"), "15100"));   /* only D and W have busy time */
    p = line_with("ps5: wrec t seq=1 tid=410 ", NULL);
    CHECK(p && !strcmp(val(p, "busy_ms"), "15000") && !strcmp(val(p, "wait_ms"), "0") && !strcmp(val(p, "usr_ms"), "0") && !strcmp(val(p, "cur"), "1:16/15000/e/c0406449"));
    p = line_with("ps5: wrec t seq=1 tid=400 ", NULL);
    CHECK(p && !strcmp(val(p, "busy_ms"), "0") && !strcmp(val(p, "wait_ms"), "14000") && !strcmp(val(p, "usr_ms"), "1000") && !strcmp(val(p, "cum"), "1"));   /* the 14 s of the wait since 2 s */
    /* window 2: M's wait ends after 18 s (14 s of it were credited to window 1) and another begins at 25 s; D is still in its ioctl; P in its read */
    clear_out();
    wrec_end(&T, M, LKL_WREC_K_SYSCALL, 202, 0x7f4000a0, 9 | 128, MS(2000), MS(20000));
    wrec_begin(M, LKL_WREC_K_SYSCALL, 202, 0x7f4000a0, 9 | 128, MS(25000));
    note(W, LKL_WREC_K_SYSCALL, 0, 0, 0, 21000, 100);
    wr.slow_next = T.slow_n;
    tick(S(31));
    for (i = 32; i < 45; i++)
        tick(S(i));
    p = line_with("ps5: wrec t seq=2 tid=410 ", NULL);
    CHECK(p && !strcmp(val(p, "busy_ms"), "15000") && !strcmp(val(p, "wait_ms"), "0") && !strcmp(val(p, "usr_ms"), "0") && !strcmp(val(p, "cur"), "1:16/30000/e/c0406449"));   /* the window's 15 s, not 30 */
    p = line_with("ps5: wrec t seq=2 tid=400 ", NULL);
    CHECK(p && !strcmp(val(p, "busy_ms"), "0") && !strcmp(val(p, "wait_ms"), "10000") && !strcmp(val(p, "usr_ms"), "5000") && !strcmp(val(p, "cum"), "0"));   /* 18 s - 14 s credited + 6 s of the new one */
    /* window 3: D's ioctl ends after 32 s (30 s of it credited to windows 1 and 2): 2 s; M is still in the wait begun at 25 s: 15 s more */
    clear_out();
    wrec_end(&T, D, LKL_WREC_K_SYSCALL, 16, 14, 0xc0406449ull, MS(1000), MS(33000));
    note(W, LKL_WREC_K_SYSCALL, 0, 0, 0, 40000, 100);
    wr.slow_next = T.slow_n;
    tick(S(46));
    for (i = 47; i < 60; i++)
        tick(S(i));
    p = line_with("ps5: wrec t seq=3 tid=410 ", NULL);
    CHECK(p && !strcmp(val(p, "busy_ms"), "2000") && !strcmp(val(p, "wait_ms"), "0") && !strcmp(val(p, "usr_ms"), "13000") && !strcmp(val(p, "cur"), "-"));
    p = line_with("ps5: wrec t seq=3 tid=400 ", NULL);
    CHECK(p && !strcmp(val(p, "busy_ms"), "0") && !strcmp(val(p, "wait_ms"), "15000") && !strcmp(val(p, "usr_ms"), "0"));
    CHECK(longest <= 199);
    (void)P;
}

int main(void)
{
    t_record();
    t_wait();
    t_pool();
    t_count();
    t_print();
    t_inflight();
    printf("core wrec host test: %d checks, %d failures\n", checks, failures);
    printf(" %d failures\n", failures);
    return failures != 0;
}
