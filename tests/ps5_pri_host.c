/* Host test of core/target/ps5/ps5_pri.c: the sched_prio policy (signature gate, thread-lock bracket, refusal of 0x5a8 < 0, no boost for a thread already as good, per-role counters,
 * cycles) and the snapshot lines (line lengths with worst-case counters, thread / endpoint tuple caps, owner table).  struct thread memory is a plain buffer. */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "ps5_pri.c"                           /* the file under test, statics included */

int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid,
				    struct lkl_host_priority *priority);
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long x_ = (long long)(a), y_ = (long long)(b); if (x_ != y_) { fails++; printf("FAIL line %d: %s == %lld, want %lld\n", __LINE__, #a, x_, y_); } } while (0)

static char ring[1 << 16];
static int longest, partial;
static int snapshot_locked;
int lkl_printf(const char *fmt, ...)
{
    CHECK(!snapshot_locked);
    va_list ap;
    char rec[1024];
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    if (l == 0 || rec[l - 1] != '\n')
        partial++;
    else if ((int)l - 1 > longest)
        longest = (int)l - 1;
    if (strlen(ring) + l < sizeof(ring))
        strcat(ring, rec);
    return (int)l;
}

/* a struct thread: td_lock at 0, the scheduler fields at the PS5 offsets */
struct td { unsigned char b[0x700]; };
static struct td *mk(unsigned pri, unsigned base, unsigned cls, unsigned user, int flag)
{
    struct td *t = calloc(1, sizeof(*t));

    *(unsigned short *)(t->b + PS5_TD_PRIORITY) = (unsigned short)pri;
    *(unsigned short *)(t->b + PS5_TD_BASE_PRI) = (unsigned short)base;
    *(unsigned short *)(t->b + PS5_TD_PRI_CLASS) = (unsigned short)cls;
    *(unsigned short *)(t->b + PS5_TD_USER_PRI) = (unsigned short)user;
    *(int *)(t->b + PS5_TD_FLAG5A8) = flag;
    return t;
}
static unsigned pri_of(struct td *t) { return *(unsigned short *)(t->b + PS5_TD_PRIORITY); }
static unsigned base_of(struct td *t) { return *(unsigned short *)(t->b + PS5_TD_BASE_PRI); }

static char order[64]; static int norder;
static void *lock_a, *lock_b;                  /* two lock words: the thread lock "moves" while sched_prio runs (blocked lock handoff) */
static void m_lock(void *td, int opts, const char *file, int line) { (void)opts; (void)file; (void)line; order[norder++] = 'L'; if (*(void **)td == NULL) order[norder++] = '!'; }
static void m_unlock(void *word, int opts, const char *file, int line) { (void)opts; (void)file; (void)line; order[norder++] = word == (void *)((char *)lock_b + PS5_MTX_LOCK_OFF) ? 'U' : word == lock_b ? 'M' : 'u'; }
static void m_sched(void *td, unsigned prio)
{
    order[norder++] = 'S';
    *(unsigned short *)((char *)td + PS5_TD_BASE_PRI) = (unsigned short)prio;
    *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = (unsigned short)prio;
    *(void **)td = lock_b;                     /* the lock word now differs: the unlock must use the current one */
}
static unsigned flags_of(struct td *t) { return *(unsigned *)(t->b + PS5_TD_FLAGS); }
static void m_lend(void *td, unsigned prio)    /* sched_lend_prio: the borrowing flag + td_priority; td_base_pri untouched */
{
    order[norder++] = 'N';
    *(unsigned *)((char *)td + PS5_TD_FLAGS) |= 1u;
    *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = (unsigned short)prio;
    *(void **)td = lock_b;
}
static void m_unlend(void *td, unsigned prio)  /* sched_unlend_prio: back to the base priority unless prio is still better */
{
    unsigned short base = *(unsigned short *)((char *)td + PS5_TD_BASE_PRI);

    order[norder++] = 'D';
    if (base > prio) { *(unsigned *)((char *)td + PS5_TD_FLAGS) |= 1u; *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = (unsigned short)prio; }
    else { *(unsigned *)((char *)td + PS5_TD_FLAGS) &= ~1u; *(unsigned short *)((char *)td + PS5_TD_PRIORITY) = base; }
    *(void **)td = lock_b;
}

static struct lkl_kimports imp;
static unsigned char *text;
#define TEXT_SZ ((size_t)4096)

static void reset(void)
{
    memset(&el, 0, sizeof(el));
    lkl_host_pri_hook = NULL; state = "off"; ki = NULL; sched_prio_fn = sched_lend_fn = sched_unlend_fn = NULL; norder = 0; memset(order, 0, sizeof(order));
    memset(own, 0, sizeof(own)); own_other = 0; ring[0] = 0; longest = partial = 0;
}

/* snapshot table for lkl_host_threads_each */
static struct { void *td; const char *name; int kt; } thr[64]; static int nthr;
void lkl_host_threads_each(void (*fn)(void *, const char *, int, void *), void *arg) { for (int i = 0; i < nthr; i++) { snapshot_locked = 1; fn(thr[i].td, thr[i].name, thr[i].kt, arg); snapshot_locked = 0; } }
void *lkl_host_thread_pin(void *td) { return td; }
void lkl_host_thread_unpin(void *proc) { (void)proc; }

int main(void)
{
    struct td *t700, *t300, *tneg, *t;
    CHECK(ps5_fw_bind_golden() == 0);

    lock_a = (void *)0x1000; lock_b = (void *)0x2000;
    text = calloc(1, TEXT_SZ);
    imp.thread_lock_flags_ = m_lock; imp.mtx_unlock_spin_flags_ = m_unlock;

    /* binding reads NO kernel text: the base is an address that faults on any load */
    reset();
    ps5_pri_bind(0x7000000000000000ull, &imp);        /* a noncanonical-adjacent address: any load would fault the test */
    /* The private scheduler addresses are not in filled_state_1060.json: prove each bound
     * function pointer equals the registry's golden raw offset plus the supplied base. */
    CHECK((unsigned long long)(unsigned long)sched_prio_fn == 0x7000000000000000ull + 0x6d0610ull);
    CHECK((unsigned long long)(unsigned long)sched_lend_fn == 0x7000000000000000ull + 0x6d03a0ull);
    CHECK((unsigned long long)(unsigned long)sched_unlend_fn == 0x7000000000000000ull + 0x6d1480ull);
    CHECK((unsigned long long)(unsigned long)sched_user_fn == 0x7000000000000000ull + 0x6d1510ull);
    CHECK((unsigned long long)(unsigned long)cpuset_set_fn == 0x7000000000000000ull + 0x847710ull);
    CHECK(lkl_host_pri_hook != NULL); CHECK(strcmp(state, "armed") == 0);
    ps5_pri_sched_override = m_sched; ps5_pri_lend_override = m_lend; ps5_pri_unlend_override = m_unlend;
    /* missing imports */
    reset(); { struct lkl_kimports none; memset(&none, 0, sizeof(none)); ps5_pri_bind((unsigned long long)(unsigned long)text, &none); }
    CHECK(lkl_host_pri_hook == NULL); CHECK(strcmp(state, "no-imports") == 0);
    reset(); ps5_pri_bind((unsigned long long)(unsigned long)text, NULL);
    CHECK(lkl_host_pri_hook == NULL); CHECK(strcmp(state, "no-imports") == 0);
    /* armed */
    reset(); ps5_pri_bind((unsigned long long)(unsigned long)text, &imp);
    CHECK(lkl_host_pri_hook != NULL); CHECK(strcmp(state, "armed") == 0);
    CHECK(strstr(ring, "ps5: pri bind text=") != NULL);

    /* an endpoint at the default user priority: LENT under the thread lock (flag + td_priority, base untouched), the call returns 1; LEAVE unlends under the lock, unlock on the CURRENT lock word */
    t700 = mk(700, 700, 2, 700, 0); *(void **)t700 = lock_a;
    CHECK_EQ(lkl_host_pri_hook(t700, LKL_PRI_ROLE_ENTRY), 1);
    CHECK_EQ(pri_of(t700), LKL_PRI_ELEVATE); CHECK_EQ(base_of(t700), 700); CHECK_EQ(flags_of(t700) & 1u, 1);
    CHECK(strcmp(order, "LNU") == 0);           /* lock, sched_lend_prio, unlock of lock_b (the word after the call) */
    CHECK_EQ(el.n[1], 1); CHECK_EQ(el.n[0], 0); CHECK(el.cyc[1] > 0 && el.max[1] == el.cyc[1]);
    norder = 0; memset(order, 0, sizeof(order)); *(void **)t700 = lock_a;
    CHECK_EQ(lkl_host_pri_hook(t700, LKL_PRI_ROLE_LEAVE), 0);
    CHECK(strcmp(order, "LDU") == 0); CHECK_EQ(pri_of(t700), 700); CHECK_EQ(flags_of(t700) & 1u, 0);   /* back to the base, flag cleared */
    CHECK_EQ(el.leave_n, 1); CHECK(el.leave_cyc > 0 && el.leave_max == el.leave_cyc);
    /* the same entry boosted twice without a LEAVE: the second sees the borrowing flag and does nothing (not ours to end) */
    norder = 0; memset(order, 0, sizeof(order)); *(void **)t700 = lock_a;
    CHECK_EQ(lkl_host_pri_hook(t700, LKL_PRI_ROLE_ENTRY), 1);
    norder = 0; memset(order, 0, sizeof(order));
    *(unsigned short *)(t700->b + PS5_TD_PRIORITY) = 700;       /* (as if the priority were worse again while the flag stays) */
    CHECK_EQ(lkl_host_pri_hook(t700, LKL_PRI_ROLE_ENTRY), 0);
    CHECK(norder == 0); CHECK_EQ(el.borrowed, 1);
    /* a thread the KERNEL lends to (turnstile owner): its flag is set before our entry: left alone, no LEAVE contract */
    t = mk(700, 700, 2, 700, 0); *(unsigned *)(t->b + PS5_TD_FLAGS) = 1; norder = 0;
    CHECK_EQ(lkl_host_pri_hook(t, LKL_PRI_ROLE_ENTRY), 0); CHECK(norder == 0); CHECK_EQ(pri_of(t), 700); free(t);
    /* a thread already better (300 < 400): no lend, no lock */
    norder = 0; t300 = mk(300, 300, 2, 300, 0);
    CHECK_EQ(lkl_host_pri_hook(t300, LKL_PRI_ROLE_ENTRY), 0);
    CHECK(norder == 0); CHECK_EQ(pri_of(t300), 300); CHECK_EQ(el.better[1], 1);
    /* an LKL kthread: sched_prio (the base moves too), counted in the kthread slot */
    norder = 0; t = mk(700, 700, 2, 700, 0); *(void **)t = lock_a;
    CHECK_EQ(lkl_host_pri_hook(t, LKL_PRI_ROLE_KTHREAD), 0);
    CHECK(strcmp(order, "LSU") == 0); CHECK_EQ(pri_of(t), LKL_PRI_ELEVATE); CHECK_EQ(base_of(t), LKL_PRI_ELEVATE); CHECK_EQ(el.n[0], 1); free(t);
    norder = 0; lkl_host_pri_hook(t300, LKL_PRI_ROLE_KTHREAD); CHECK(norder == 0); CHECK_EQ(el.better[0], 1);
    /* exactly the knob value: not touched; one worse: lent */
    t = mk(LKL_PRI_ELEVATE, LKL_PRI_ELEVATE, 2, 700, 0); CHECK_EQ(lkl_host_pri_hook(t, LKL_PRI_ROLE_ENTRY), 0); CHECK(norder == 0); free(t);
    t = mk(LKL_PRI_ELEVATE + 1, LKL_PRI_ELEVATE + 1, 2, 700, 0); *(void **)t = lock_a; CHECK_EQ(lkl_host_pri_hook(t, LKL_PRI_ROLE_ENTRY), 1); CHECK_EQ(pri_of(t), LKL_PRI_ELEVATE); free(t);
    /* a thread whose 0x5a8 word is negative: refused (the kernel would cap it at 255), nothing called */
    norder = 0; tneg = mk(700, 700, 2, 700, (int)0x80000001u);
    CHECK_EQ(lkl_host_pri_hook(tneg, LKL_PRI_ROLE_ENTRY), 0);
    CHECK(norder == 0); CHECK_EQ(pri_of(tneg), 700); CHECK_EQ(el.refused[1], 1);
    lkl_host_pri_hook(tneg, LKL_PRI_ROLE_KTHREAD); CHECK_EQ(el.refused[0], 1);
    /* a positive 0x5a8 word (a counter) is fine */
    t = mk(700, 700, 2, 700, 5); *(void **)t = lock_a; CHECK_EQ(lkl_host_pri_hook(t, LKL_PRI_ROLE_ENTRY), 1); CHECK_EQ(pri_of(t), LKL_PRI_ELEVATE); free(t);
    /* a timeshare thread (class 3, pri 150): better than the knob, untouched */
    norder = 0; t = mk(150, 150, 3, 150, 0); CHECK_EQ(lkl_host_pri_hook(t, LKL_PRI_ROLE_ENTRY), 0); CHECK(norder == 0); CHECK_EQ(pri_of(t), 150); free(t);

    /* the owner histogram: tuples by class, overflow counted, cleared by the dump */
    reset();
    for (int i = 0; i < 20; i++) { struct td *o = mk(700 + (unsigned)(i % 10), 700, 2, 700, 0); ps5_pri_note_owner(o, i % 4 == 0 ? 'R' : i % 4 == 1 ? 'Q' : i % 4 == 2 ? 'B' : 'O'); free(o); }
    CHECK_EQ(own_other, 4);                    /* tuples 8 and 9 (two each of ... ) did not fit: 10 distinct, 8 slots, 2 + 2 extra samples */
    {
        unsigned r = 0, q = 0, b = 0, o = 0;
        for (int i = 0; i < (int)OWN; i++) { r += own[i].r; q += own[i].q; b += own[i].b; o += own[i].o; }
        CHECK_EQ(r + q + b + o + own_other, 20);
    }
    ps5_pri_dump();                             /* first call: also the thread snapshot (empty here) */
    CHECK(strstr(ring, "ps5: pri cfg elev=") != NULL && strstr(ring, "ps5: pri own 7") != NULL && strstr(ring, "ps5: pri own other=4") != NULL);
    CHECK(strstr(ring, "ps5: pri thr total=0 shown=0 ept total=0") != NULL);
    CHECK_EQ(own[0].r | own[0].q | own[0].b | own[0].o, 0); CHECK_EQ(own_other, 0);

    /* the thread snapshot: kthreads one line each (24 at most), endpoint tuples (16 + other) */
    reset(); nthr = 0;
    for (int i = 0; i < 30; i++) { thr[nthr].td = mk(700, 700, 2, 700, 0); thr[nthr].name = i == 3 ? NULL : "blk-worker-long-name"; thr[nthr].kt = 1; nthr++; }
    for (int i = 0; i < 40; i++) { thr[nthr].td = mk(700 + (unsigned)(i % 20), 700, 2, 700, i == 5 ? (int)0x80000000u : 0); thr[nthr].name = "ept"; thr[nthr].kt = 0; *(int *)((char *)thr[nthr].td + PS5_TD_TID) = 7000 + i; if (i == 1) memcpy((char *)thr[nthr].td + PS5_TD_NAME, "kwin_wayland", 13); nthr++; }
    dump_calls = 0; ps5_pri_dump();
    CHECK(strstr(ring, "ps5: pri thr total=30 shown=24 ept total=40") != NULL);
    { int lines = 0; for (const char *p = ring; (p = strstr(p, "ps5: pri thr blk-worker")) != NULL; p++) lines++; CHECK_EQ(lines, 23); }   /* 24 shown, one of them unnamed ("?") */
    CHECK(strstr(ring, "ps5: pri thr ? pri=700 base=700 cls=2 user=700 f=0") != NULL);
#if LKL_PRI_EPT_NAMES
    { int lines = 0; for (const char *p = ring; (p = strstr(p, "ps5: pri ept1 tid=")) != NULL; p++) lines++; CHECK_EQ(lines, 32); }   /* 38 threads are off the default (i % 20 != 0): the first 32 are named */
    CHECK(strstr(ring, "ps5: pri ept1 tid=7001 name=kwin_wayland pri=701 base=700 cls=2 user=700 f=0") != NULL);
#else
    CHECK(strstr(ring, "ps5: pri ept1") == NULL);                 /* the default build prints no thread names */
#endif
    CHECK(strstr(ring, "ps5: pri ept 700/700/2/700 n=2") != NULL && strstr(ring, " neg5a8 n=1") != NULL && strstr(ring, "ps5: pri ept other=") != NULL);
    ring[0] = 0; ps5_pri_dump(); ps5_pri_dump(); ps5_pri_dump();
    CHECK(strstr(ring, "ps5: pri thr total") == NULL);          /* only every 4th call */
    ps5_pri_dump();
    CHECK(strstr(ring, "ps5: pri thr total=30") != NULL);
    /* line lengths at worst-case counters and field values */
    reset(); nthr = 0;
    memset(&el, 0xff, sizeof(el));
    for (int i = 0; i < 8; i++) { own[i].pri = own[i].base = own[i].cls = 65535; own[i].r = own[i].q = own[i].b = own[i].o = 0xffffffffu; }
    own_other = 0xffffffffu;
    for (int i = 0; i < 40; i++) { thr[nthr].td = mk(65535 - (unsigned)i, 65535, 65535, 65535, (int)0xffffffffu); thr[nthr].name = "0123456789abcdefXXXX"; thr[nthr].kt = i < 30; nthr++; }
    dump_calls = 0; ps5_pri_dump();
    CHECK(partial == 0); CHECK(longest < 199);
    printf("ps5_pri_host: longest line %d, %d failures\n", longest, fails);
    return fails != 0;
}
