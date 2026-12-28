/*
 * core_vec_fast_glue_host.c - core/vec/vec_fast.c (the dispatcher fast table) against mocked kernel/host pieces: every gate, the
 * order of bind -> compute -> recheck -> native gates -> copyout -> commit, refusal without side effects, DEAD, quiesce.
 * The vDSO arithmetic itself is tests/core_vec_fast_host.c; the gates are mutation-checked by tests/core_vec_fast_glue_mutation.py.
 */
#define LKL_FAST_TEST 1
#define LKL_VEC_TEST 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include "ext_user_if.h"
#include "mock_bsd.h"
#include "lkl_host.h"
#include "vec_internal.h"
#include "vec_fast.h"
#include "vec_fast_calc.h"

/* the caller's virtual CPU (vec_dispatch.c in the product): the fast getcpu answers with it, not with the vDSO data page */
static lkl_u32 g_vcpu_stub;
lkl_u32 lkl_vec_host_vcpu(void *td) { (void)td; return g_vcpu_stub; }

struct lkl_kimports lkl_core_imports;
struct lkl_kabi lkl_core_kabi;
struct lkl_host_operations lkl_core_host_ops;
int (*lkl_host_pri_hook)(void *td, int role);
void *(*vec_test_curthread)(void);
lkl_u64 (*fast_test_tsc)(void);

static int g_checks, g_fail;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    if (g_fail < 40) fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

/* ---- the scripted world ---- */
static struct {
    int dead;                       /* lkl_host_is_dead() */
    int bind_rc, recheck_rc;
    int bind_calls, recheck_calls;
    int in_frame;                   /* inside lkl_host_entry_run's fn */
    int frame_result;               /* what lkl_host_entry_run returns (0 normal, 1 DEAD, 2 EXIT) */
    int copyout_fail_at;            /* 1-based copyout call that fails (EFAULT), 0 none */
    int copyouts;
    int copyout_in_frame;           /* any copyout seen while in the frame */
    int copyout_before_recheck;     /* any copyout seen before the recheck call */
    uint64_t co_uaddr[4];
    unsigned co_len[4];
    uint8_t co_buf[4][16];
    int notes;                      /* vec_note_user_time calls */
    int kick_in_compute;            /* a kick lands while the frame runs */
    int signal_in_compute;          /* a BSD signal becomes pending while the frame runs */
    int pauses;
    int quiesce_during;             /* a teardown thread calls lkl_vec_fast_quiesce() while the frame runs */
    pthread_t qt;
    int quiesce_returned;
    int ident_rc;                   /* what lkl_external_task_fast_ident returns (FI_*) */
    uint64_t ident_ret;             /* ... and the answer it hands back with FI_OK */
    int ident_calls;
    unsigned ident_nr;
    int ident_in_frame;
    int ident_knob;                 /* last lkl_external_ident_enable() argument, -1 = never called */
    int ident_knob_alive_at_enable; /* lkl_vec_fastident_enabled() when the knob was switched on (must be 0: Linux side first) */
    int futex_rc;                   /* what lkl_external_task_fast_futex_wake returns (FFX_*) */
    uint64_t futex_ret;
    int futex_calls;
    unsigned long futex_uaddr;
    int futex_in_frame;
    int futex_knob;                 /* last lkl_external_futex_fast_enable() argument, -1 = never called */
    int futex_knob_alive_at_enable; /* lkl_vec_fastfutex_enabled() when the knob was switched on (must be 0: Linux side first) */
    int wait_rc;                    /* what lkl_external_task_fast_futex_wait returns (FFX_*) */
    int wait_calls;
    unsigned long wait_uaddr;
    int wait_in_frame;
    int yield_rc;                   /* what lkl_external_task_fast_yield returns (FFX_*) */
    int yield_calls;
    int yield_in_frame;
    uint32_t word;                  /* what the task's copyin of the futex word returns */
    uint32_t word2;                 /* ... from the `change_at`-th read of it on (0 = it never changes) */
    int change_at, kick_at;         /* the read at which the word changes / a kick arrives */
    uint32_t owner;                 /* the third word of the mutex */
    int running;                    /* vec_tid_running(owner): 1, 0, -1 */
    int queued, queued_calls;       /* what the priority policy says to LKL_PRI_ROLE_QUEUED */
    int stepped;                    /* the host clock advances 1 us with every look */
    lkl_u64 stepped_ns;
    unsigned long ts_uaddr;         /* a timeout's address, and what is there */
    uint8_t ts[16];
    int copyins, copyin_fail, copyin_in_frame;
    unsigned long ci_uaddr;
    unsigned ci_len;
    int time_due;                   /* vec_user_time_due() */
    int time_due_in_frame;
    int due_calls;
    struct lkl_ktask *kt;
    struct proc *proc;
    struct thread *td;
} W;

static struct lkl_vdso_data canon[2];
static struct lkl_fast_bind bind_out;
static lkl_u64 tsc_now;
static lkl_u64 fake_tsc(void) { return tsc_now; }
static lkl_u64 host_time_ns(void)
{
    struct timespec ts;
    if (W.stepped)
        return W.stepped_ns += 1000;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (lkl_u64)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

int lkl_host_is_dead(void) { return W.dead; }
static void *quiesce_thread(void *p)
{
    (void)p;
    int done = lkl_vec_fast_quiesce(10000) == 0;
    __atomic_store_n(&W.quiesce_returned, done, __ATOMIC_SEQ_CST);
    return NULL;
}
int lkl_host_entry_run(struct lkl_host_entry *e, void (*fn)(void *), void *arg)
{
    (void)e;
    W.in_frame = 1;
    if (W.quiesce_during) {
        int i;

        pthread_create(&W.qt, NULL, quiesce_thread, NULL);
        for (i = 0; i < 2000 && __atomic_load_n(&W.pauses, __ATOMIC_SEQ_CST) == 0; i++)
            usleep(1000);
        CHECK(__atomic_load_n(&W.pauses, __ATOMIC_SEQ_CST) > 0);                /* it is waiting, not spinning past us */
        CHECK(!__atomic_load_n(&W.quiesce_returned, __ATOMIC_SEQ_CST));         /* ... and cannot return while we are in flight */
    }
    fn(arg);
    W.in_frame = 0;
    if (W.kick_in_compute)
        __atomic_store_n(&W.kt->kick_pending, 1, __ATOMIC_SEQ_CST);
    if (W.signal_in_compute)
        W.proc->p_siglist[0] |= 1u << (15 - 1);
    return W.frame_result;
}
void vec_note_user_time(void *td, struct lkl_ktask *kt) { (void)td; (void)kt; W.notes++; }
int lkl_external_task_fast_bind(void *task, struct lkl_fast_bind *out)
{
    (void)task;
    W.bind_calls++;
    *out = bind_out;                            /* filled even on a refusal: a caller that ignores the refusal would then SERVE (the mutation harness relies on it) */
    return W.bind_rc;
}
int lkl_external_task_fast_ident(void *task, uint32_t nr, uint64_t *ret)
{
    (void)task;
    W.ident_calls++;
    W.ident_nr = nr;
    W.ident_in_frame = W.in_frame;
    if (W.ident_rc == 0)
        *ret = W.ident_ret;
    return W.ident_rc;
}
void lkl_external_ident_enable(int on)
{
    W.ident_knob = on;
    if (on)
        W.ident_knob_alive_at_enable = lkl_vec_fastident_enabled();
}
int lkl_external_task_fast_futex_wake(void *task, unsigned long uaddr, uint64_t *ret)
{
    (void)task;
    W.futex_calls++;
    W.futex_uaddr = uaddr;
    W.futex_in_frame = W.in_frame;
    if (W.time_due_in_frame)
        W.time_due = 1;
    if (W.futex_rc == 0)
        *ret = W.futex_ret;
    return W.futex_rc;
}
void lkl_external_futex_fast_enable(int on)
{
    W.futex_knob = on;
    if (on)
        W.futex_knob_alive_at_enable = lkl_vec_fastfutex_enabled();
}
int lkl_external_task_fast_futex_wait(void *task, unsigned long uaddr)
{
    (void)task;
    W.wait_calls++;
    W.wait_uaddr = uaddr;
    W.wait_in_frame = W.in_frame;
    if (W.time_due_in_frame)
        W.time_due = 1;
    return W.wait_rc;
}
int lkl_external_task_fast_yield(void *task)
{
    (void)task;
    W.yield_calls++;
    W.yield_in_frame = W.in_frame;
    if (W.time_due_in_frame)
        W.time_due = 1;
    return W.yield_rc;
}
int vec_tid_running(const struct lkl_ktask *kt, uint32_t tid) { (void)kt; return tid == W.owner ? W.running : -1; }
static int pri_hook(void *td, int role) { (void)td; CHECK(role == LKL_PRI_ROLE_QUEUED && !W.in_frame); W.queued_calls++; return W.queued; }
static int mock_copyin(const void *u, void *k, unsigned long len)
{
    uint32_t m[3];

    if (W.ts_uaddr != 0 && (unsigned long)(uintptr_t)u == W.ts_uaddr) {
        memcpy(k, W.ts, len);
        return 0;
    }
    W.copyins++;
    W.ci_uaddr = (unsigned long)(uintptr_t)u;
    W.ci_len = (unsigned)len;
    if (W.in_frame)
        W.copyin_in_frame = 1;
    if (W.copyin_fail)
        return 14;
    if (W.kick_at != 0 && W.copyins == W.kick_at)
        __atomic_store_n(&W.kt->kick_pending, 1, __ATOMIC_SEQ_CST);
    m[0] = W.change_at != 0 && W.copyins >= W.change_at ? W.word2 : W.word;
    m[1] = 1;
    m[2] = W.owner;
    memcpy(k, m, len);
    return 0;
}
int vec_user_time_due(void *td, struct lkl_ktask *kt) { (void)td; (void)kt; W.due_calls++; return W.time_due; }
int lkl_external_task_fast_recheck(void *task)
{
    (void)task;
    W.recheck_calls++;
    return W.recheck_rc;
}
static int mock_copyout(const void *k, void *u, unsigned long len)
{
    int n = W.copyouts++;

    if (W.in_frame)
        W.copyout_in_frame = 1;
    if (W.recheck_calls == 0)
        W.copyout_before_recheck = 1;
    if (n < 4) {
        W.co_uaddr[n] = (uint64_t)(uintptr_t)u;
        W.co_len[n] = (unsigned)len;
        memcpy(W.co_buf[n], k, len < 16 ? len : 16);
    }
    return W.copyout_fail_at == n + 1 ? 14 : 0;
}
static int mock_pause(const char *w, lkl_s64 sbt, lkl_s64 pr, int fl)
{
    (void)w; (void)sbt; (void)pr; (void)fl;
    __atomic_add_fetch(&W.pauses, 1, __ATOMIC_SEQ_CST);
    usleep(1000);
    return 0;
}

static uint64_t rng = 0x1234567887654321ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static void sane_canon(void)
{
    unsigned r, i;

    memset(canon, 0, sizeof(canon));
    for (r = 0; r < 2; r++) {
        struct lkl_vdso_data *d = &canon[r];

        d->seq = 2 * (unsigned)(rnd() % 1000);
        d->clock_mode = LKL_VDSO_CLOCKMODE_LKL_TSC;
        d->shift = 24;
        d->mult = 1u << 24;
        d->mask = ~0ull;
        d->ns_base = 5000000000ull;
        d->cycle_last = d->ns_base - 1000;
        d->tsc_base = 1000000;
        d->tsc_mult = 5592405;                  /* 3 GHz */
        d->tsc_shift = 24;
        for (i = 0; i < LKL_VDSO_BASES; i++) {
            d->basetime[i].sec = 1000 + i;
            d->basetime[i].nsec = (i == 5 || i == 6) ? 123456789ull + i : (500000000ull + i) << 24;
        }
        d->tz_minuteswest = -60;
        d->tz_dsttime = 1;
        d->hrtimer_res = 1;
    }
    tsc_now = canon[0].tsc_base + 6000000;      /* 2 ms later */
    bind_out.vd = canon;
    bind_out.real = canon;
    bind_out.low_res_nsec = 10000000;
}

static void world_reset(void)
{
    CHECK(lkl_vec_fast_quiesce(10000) == 0);    /* both tables off: a test enables what it needs */
    memset(&W, 0, sizeof(W));
    W.ident_knob = -1;
    W.futex_knob = -1;
    W.td = calloc(1, sizeof(struct thread));
    W.proc = calloc(1, sizeof(struct proc));
    W.td->td_proc = W.proc;
    W.kt = calloc(1, sizeof(struct lkl_ktask));
    W.kt->handle = (void *)0x1000;
    lkl_vec_fast_enable();
    sane_canon();
}
static void world_free(void) { free(W.td); free(W.proc); free(W.kt); }

static struct lkl_vec_regs mk(unsigned nr, uint64_t a0, uint64_t a1)
{
    struct lkl_vec_regs r;

    memset(&r, 0, sizeof(r));
    r.orig_rax = nr;
    r.rax = nr;
    r.rdi = a0;
    r.rsi = a1;
    r.rcx = 0x1111; r.r11 = 0x2222; r.rip = 0x4000; r.rsp = 0x7000;
    return r;
}

static uint64_t le64(const uint8_t *b) { uint64_t v = 0; int i; for (i = 7; i >= 0; i--) v = (v << 8) | b[i]; return v; }
static uint32_t le32(const uint8_t *b)
{ return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24); }


static int try_(unsigned nr, uint64_t a0, uint64_t a1, struct lkl_vec_regs *out)
{
    *out = mk(nr, a0, a1);
    return vec_fast_try(W.td, W.kt, out);
}
static int try_ia32(unsigned nr, uint64_t a0, uint64_t a1, struct lkl_vec_regs *out)
{
    *out = mk(nr, 0xbad0000, 0xbad0004);
    out->orig_rax = LKL_NR_IA32_TAG | nr;
    out->rax = out->orig_rax;
    out->rbx = 0xfeed000000000000ull | a0;
    out->rcx = 0xfeed000000000000ull | a1;
    return vec_fast_try_ia32(W.td, W.kt, out);
}


/* a refusal must leave registers and user memory untouched */
static void expect_refused(unsigned nr, uint64_t a0, uint64_t a1, int why_copyouts_ok)
{
    struct lkl_vec_regs r, before = mk(nr, a0, a1);
    int rc;

    W.notes = 0;
    W.copyouts = 0;
    rc = try_(nr, a0, a1, &r);

    CHECK(rc == VF_NORMAL);
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);
    if (!why_copyouts_ok)
        CHECK(W.copyouts == 0);
    CHECK(W.notes == 0);
}

static void test_served(void)
{
    struct lkl_vec_regs r;
    struct fast_ts ts;
    lkl_s64 s = 0, u = 0;
    lkl_s32 mw = 0, d = 0;
    lkl_u64 res;

    world_reset();
    /* clock_gettime */
    CHECK(fast_clock_gettime(canon, canon, 1, &ts) == 0);
    CHECK(try_(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, &r) == VF_DONE);
    CHECK(r.rax == 0 && W.copyouts == 1 && W.co_uaddr[0] == 0x7000100 && W.co_len[0] == 16);
    CHECK((lkl_s64)le64(W.co_buf[0]) == ts.sec && (lkl_s64)le64(W.co_buf[0] + 8) == ts.nsec);
    CHECK(W.bind_calls == 1 && W.recheck_calls == 1 && !W.copyout_in_frame && !W.copyout_before_recheck && W.notes == 1);
    CHECK(r.rcx == 0x1111 && r.r11 == 0x2222 && r.rip == 0x4000 && r.orig_rax == LKL_NR_CLOCK_GETTIME);   /* only rax changes */
    /* clock_getres, with and without a result pointer */
    world_free(); world_reset();
    CHECK(fast_clock_getres(canon, canon, 10000000u, 5, &res) == 0);
    CHECK(try_(LKL_NR_CLOCK_GETRES, 5, 0x7000200, &r) == VF_DONE && r.rax == 0);
    CHECK(W.copyouts == 1 && le64(W.co_buf[0]) == 0 && le64(W.co_buf[0] + 8) == res);
    CHECK(try_(LKL_NR_CLOCK_GETRES, 1, 0, &r) == VF_DONE && r.rax == 0 && W.copyouts == 1);   /* NULL res: valid, no write */
    CHECK(try_(LKL_NR_CLOCK_GETRES, 2, 0, &r) == VF_NORMAL);                                   /* unsupported clock: Linux decides */
    /* gettimeofday: tv only, tz only, both, neither */
    world_free(); world_reset();
    CHECK(fast_gettimeofday(canon, canon, 1, 1, &s, &u, &mw, &d) == 0);
    CHECK(try_(LKL_NR_GETTIMEOFDAY, 0x7000300, 0x7000400, &r) == VF_DONE && r.rax == 0 && W.copyouts == 2);
    CHECK(W.co_uaddr[0] == 0x7000300 && W.co_len[0] == 16 && (lkl_s64)le64(W.co_buf[0]) == s && (lkl_s64)le64(W.co_buf[0] + 8) == u);
    CHECK(W.co_uaddr[1] == 0x7000400 && W.co_len[1] == 8 && (int32_t)le64(W.co_buf[1]) == mw && (int32_t)(le64(W.co_buf[1]) >> 32) == d);
    W.copyouts = 0;
    CHECK(try_(LKL_NR_GETTIMEOFDAY, 0x7000300, 0, &r) == VF_DONE && W.copyouts == 1);
    W.copyouts = 0;
    CHECK(try_(LKL_NR_GETTIMEOFDAY, 0, 0x7000400, &r) == VF_DONE && W.copyouts == 1 && W.co_len[0] == 8);
    W.copyouts = 0;
    CHECK(try_(LKL_NR_GETTIMEOFDAY, 0, 0, &r) == VF_DONE && r.rax == 0 && W.copyouts == 0);
    /* time */
    world_free(); world_reset();
    CHECK(try_(LKL_NR_TIME, 0, 0, &r) == VF_DONE && r.rax == (uint64_t)fast_time(canon, canon) && W.copyouts == 0);
    CHECK(try_(LKL_NR_TIME, 0x7000500, 0, &r) == VF_DONE && r.rax == (uint64_t)fast_time(canon, canon) && W.copyouts == 1 && W.co_len[0] == 8);
    CHECK(le64(W.co_buf[0]) == r.rax);
    /* getcpu */
    canon[0].cpu = 0;
    CHECK(try_(LKL_NR_GETCPU, 0x7000600, 0x7000700, &r) == VF_DONE && r.rax == 0 && W.copyouts == 3);
    CHECK(W.co_len[1] == 4 && W.co_len[2] == 4);
    CHECK(W.co_buf[1][0] == 0 && W.co_buf[1][1] == 0);              /* virtual CPU 0 */
    W.copyouts = 0;
    g_vcpu_stub = 5; canon[0].cpu = 3;                                /* the host CPU of the caller wins over the vDSO page's constant */
    CHECK(try_(LKL_NR_GETCPU, 0x7000600, 0x7000700, &r) == VF_DONE && r.rax == 0 && W.copyouts == 2);
    CHECK(W.co_buf[0][0] == 5 && W.co_buf[0][1] == 0 && W.co_buf[0][3] == 0 && W.co_buf[1][0] == 0);
    g_vcpu_stub = 0; canon[0].cpu = 0;
    W.copyouts = 0;
    CHECK(try_(LKL_NR_GETCPU, 0, 0, &r) == VF_DONE && r.rax == 0 && W.copyouts == 0);
    world_free();
}

static void test_ia32_time(void)
{
    struct lkl_vec_regs r, before;
    struct fast_ts ts = {0};
    lkl_s64 sec = 0, usec = 0;
    lkl_s32 minw = 0, dst = 0;
    lkl_u64 res = 0;

    world_reset();
    CHECK(fast_clock_gettime(canon, canon, 1, &ts) == 0);
    CHECK(try_ia32(LKL_IA32_NR_CLOCK_GETTIME, 1, 0x7000100, &r) == VF_DONE);
    CHECK(r.rax == 0 && r.orig_rax == (LKL_NR_IA32_TAG | LKL_IA32_NR_CLOCK_GETTIME));
    CHECK(W.co_uaddr[0] == 0x7000100 && W.co_len[0] == 8 &&
          (int32_t)le32(W.co_buf[0]) == ts.sec && (int32_t)le32(W.co_buf[0] + 4) == ts.nsec);
    W.copyouts = 0;
    CHECK(try_ia32(LKL_IA32_NR_CLOCK_GETTIME64, 1, 0x7000100, &r) == VF_DONE);
    CHECK(W.copyouts == 1 && W.co_len[0] == 16 && (int64_t)le64(W.co_buf[0]) == ts.sec &&
          (int64_t)le64(W.co_buf[0] + 8) == ts.nsec);
    CHECK(fast_clock_getres(canon, canon, 10000000u, 1, &res) == 0);
    W.copyouts = 0;
    CHECK(try_ia32(LKL_IA32_NR_CLOCK_GETRES, 1, 0x7000200, &r) == VF_DONE);
    CHECK(W.copyouts == 1 && W.co_len[0] == 8 && le32(W.co_buf[0]) == 0 && le32(W.co_buf[0] + 4) == res);
    W.copyouts = 0;
    CHECK(try_ia32(LKL_IA32_NR_CLOCK_GETRES64, 1, 0x7000200, &r) == VF_DONE);
    CHECK(W.copyouts == 1 && W.co_len[0] == 16 && le64(W.co_buf[0]) == 0 && le64(W.co_buf[0] + 8) == res);
    CHECK(fast_gettimeofday(canon, canon, 1, 1, &sec, &usec, &minw, &dst) == 0);
    W.copyouts = 0;
    CHECK(try_ia32(LKL_IA32_NR_GETTIMEOFDAY, 0x7000300, 0x7000400, &r) == VF_DONE);
    CHECK(W.copyouts == 2 && W.co_len[0] == 8 && W.co_len[1] == 8 &&
          (int32_t)le32(W.co_buf[0]) == sec && le32(W.co_buf[0] + 4) == usec &&
          (int32_t)le32(W.co_buf[1]) == minw && (int32_t)le32(W.co_buf[1] + 4) == dst);
    W.copyouts = 0;
    CHECK(try_ia32(LKL_IA32_NR_TIME, 0x7000500, 0, &r) == VF_DONE);
    CHECK(r.rax == (uint64_t)fast_time(canon, canon) && W.copyouts == 1 && W.co_len[0] == 4 &&
          le32(W.co_buf[0]) == r.rax);
    W.copyouts = 0;
    CHECK(try_ia32(LKL_IA32_NR_GETCPU, 0x7000600, 0x7000700, &r) == VF_DONE);
    CHECK(W.copyouts == 2 && W.co_len[0] == 4 && W.co_len[1] == 4);
    before = mk(999, 0xbad0000, 0xbad0004);
    before.orig_rax = LKL_NR_IA32_TAG | 999; before.rax = before.orig_rax;
    before.rbx = 0xfeed000000000001ull; before.rcx = 0xfeed000000000002ull;
    r = before;
    CHECK(vec_fast_try_ia32(W.td, W.kt, &r) == VF_NORMAL && memcmp(&r, &before, sizeof(r)) == 0);
    canon[0].basetime[LKL_CLOCK_MONOTONIC].sec = 0x80000010ull;
    before = mk(LKL_IA32_NR_CLOCK_GETTIME, 0xbad0000, 0xbad0004);
    before.orig_rax = LKL_NR_IA32_TAG | LKL_IA32_NR_CLOCK_GETTIME;
    before.rax = before.orig_rax;
    before.rbx = 1; before.rcx = 0x7000100;
    r = before;
    W.copyouts = 0;
    CHECK(vec_fast_try_ia32(W.td, W.kt, &r) == VF_NORMAL &&
          memcmp(&r, &before, sizeof(r)) == 0 && W.copyouts == 0);
    CHECK(try_ia32(LKL_IA32_NR_CLOCK_GETTIME64, 1, 0x7000100, &r) == VF_DONE &&
          W.co_len[0] == 16 && le64(W.co_buf[0]) >= 0x80000010ull);
    world_free();
}

static void test_time_namespace(void)
{
    struct lkl_vdso_data tns[2];
    struct lkl_vec_regs r;
    struct fast_ts ts;
    int i;

    world_reset();
    memset(tns, 0, sizeof(tns));
    for (i = 0; i < 2; i++) {
        tns[i].seq = 1;
        tns[i].clock_mode = LKL_VDSO_CLOCKMODE_TIMENS;
        tns[i].basetime[LKL_CLOCK_MONOTONIC].sec = (uint64_t)(int64_t)-50;
        tns[i].basetime[LKL_CLOCK_MONOTONIC].nsec = 7;
    }
    bind_out.vd = tns;
    bind_out.real = canon;
    CHECK(fast_clock_gettime(tns, canon, LKL_CLOCK_MONOTONIC, &ts) == 0);
    CHECK(try_(LKL_NR_CLOCK_GETTIME, LKL_CLOCK_MONOTONIC, 0x7000100, &r) == VF_DONE);
    CHECK((lkl_s64)le64(W.co_buf[0]) == ts.sec && (lkl_s64)le64(W.co_buf[0] + 8) == ts.nsec);
    CHECK(ts.sec < (lkl_s64)canon[0].basetime[LKL_CLOCK_MONOTONIC].sec);              /* the offset really applied */
    world_free();
}

static void test_gates(void)
{
    struct lkl_vec_regs r;

    /* not enabled / quiesced */
    world_reset(); CHECK(lkl_vec_fast_quiesce(10000) == 0); expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0);
    CHECK(W.bind_calls == 0);
    lkl_vec_fast_enable(); CHECK(try_(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, &r) == VF_DONE);
    world_free();
    /* DEAD core */
    world_reset(); W.dead = 1; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); CHECK(W.bind_calls == 0); world_free();
    /* ktask gates */
    world_reset(); __atomic_store_n(&W.kt->killed, 1, __ATOMIC_SEQ_CST); expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); CHECK(W.bind_calls == 0); world_free();
    world_reset(); __atomic_store_n(&W.kt->kick_pending, 1, __ATOMIC_SEQ_CST); expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); CHECK(W.bind_calls == 0); world_free();
    world_reset(); __atomic_store_n(&W.kt->in_entry, 1, __ATOMIC_SEQ_CST); expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); CHECK(W.bind_calls == 0); world_free();
    /* FreeBSD side: SIGKILL pending (dying), single-exit, any other pending signal (thread list and process list) */
    world_reset(); W.td->td_siglist[0] |= 1u << (VEC_BSD_SIGKILL - 1); expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); CHECK(W.bind_calls == 0); world_free();
    world_reset(); W.proc->p_siglist[0] |= 1u << (VEC_BSD_SIGKILL - 1); expect_refused(LKL_NR_TIME, 0, 0, 0); world_free();
    world_reset(); W.proc->p_flag |= VEC_BSD_P_SINGLE_EXIT; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); world_free();
    world_reset(); W.proc->p_flag |= VEC_BSD_P_STOPPED_SINGLE; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); world_free();
    world_reset(); W.td->td_siglist[0] |= 1u << (15 - 1); expect_refused(LKL_NR_GETCPU, 0, 0, 0); world_free();
    world_reset(); W.proc->p_siglist[1] |= 1u; expect_refused(LKL_NR_GETCPU, 0, 0, 0); world_free();
    /* no ktask / no handle / wrong number */
    world_reset(); { int rc = vec_fast_try(W.td, NULL, &r); CHECK(rc == VF_NORMAL); } world_free();
    world_reset(); W.kt->handle = NULL; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); world_free();
    world_reset(); expect_refused(39, 0, 0, 0); CHECK(W.bind_calls == 0);
    r = mk(LKL_NR_CLOCK_GETTIME, 1, 0x7000100); r.orig_rax |= 1ull << 32; CHECK(vec_fast_try(W.td, W.kt, &r) == VF_NORMAL); world_free();
    /* Linux-side admission refuses at bind */
    world_reset(); W.bind_rc = -11; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); CHECK(W.recheck_calls == 0); world_free();
    /* ... or at the recheck after the clock was read: nothing is written */
    world_reset(); W.recheck_rc = -11; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); CHECK(W.bind_calls == 1 && W.recheck_calls == 1); world_free();
    /* a kick / signal published during the compute is seen before anything is written */
    world_reset(); W.kick_in_compute = 1; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0); CHECK(W.recheck_calls == 1); world_free();
    world_reset(); W.signal_in_compute = 1; expect_refused(LKL_NR_GETTIMEOFDAY, 0x7000300, 0x7000400, 0); world_free();
    /* the frame ends DEAD (a core fault inside the fast frame): the caller must leave the thread */
    world_reset(); W.frame_result = LKL_HOST_ENTRY_DEAD; { int rc = try_(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, &r); CHECK(rc == VF_DEAD && W.copyouts == 0 && W.notes == 0); } world_free();
    world_reset(); W.frame_result = LKL_HOST_ENTRY_EXIT; { int rc = try_(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, &r); CHECK(rc == VF_NORMAL && W.copyouts == 0); } world_free();
}

static void test_compute_refusals(void)
{
    struct lkl_vec_regs r;
    int clk;

    world_reset();
    for (clk = 0; clk < 16; clk++) {
        int served = clk == 0 || clk == 1 || clk == 4 || clk == 5 || clk == 6 || clk == 7 || clk == 11;
        int rc = try_(LKL_NR_CLOCK_GETTIME, (uint64_t)clk, 0x7000100, &r);

        CHECK((rc == VF_DONE) == served);
    }
    CHECK(try_(LKL_NR_CLOCK_GETTIME, (uint64_t)(int64_t)-1, 0x7000100, &r) == VF_NORMAL);
    CHECK(try_(LKL_NR_CLOCK_GETTIME, 0x100000001ull, 0x7000100, &r) == VF_DONE);         /* clockid_t is an int: the syscall wrapper truncates, so this is clock 1 */
    /* NULL timespec: Linux returns EFAULT, so the ordinary path runs */
    expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0, 1);
    /* odd sequence / hres mode NONE */
    canon[0].seq |= 1; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 1);
    expect_refused(LKL_NR_GETTIMEOFDAY, 0x7000300, 0, 1);                                  /* tv needs the sequence */
    expect_refused(LKL_NR_GETTIMEOFDAY, 0x7000300, 0x7000400, 1);
    CHECK(try_(LKL_NR_GETTIMEOFDAY, 0, 0x7000400, &r) == VF_DONE);                         /* tz alone does not */
    canon[0].seq &= ~1u;
    canon[0].clock_mode = LKL_VDSO_CLOCKMODE_NONE; expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 1);
    CHECK(try_(LKL_NR_CLOCK_GETTIME, 5, 0x7000100, &r) == VF_DONE);                      /* coarse still served */
    CHECK(try_(LKL_NR_TIME, 0, 0, &r) == VF_DONE);
    world_free();
}

static void test_copyout_faults(void)
{
    struct lkl_vec_regs r;
    struct lkl_vec_fast_stats st0, st1;

    world_reset();
    lkl_vec_fast_stats_get(&st0);
    W.copyout_fail_at = 1;
    expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 1);
    CHECK(W.copyouts == 1);
    /* second output faults: the first was already written (Linux would also have written tv before failing on tz); the call is
     * refused and redone by Linux, nothing is claimed served */
    W.copyouts = 0; W.copyout_fail_at = 2;
    CHECK(try_(LKL_NR_GETTIMEOFDAY, 0x7000300, 0x7000400, &r) == VF_NORMAL && W.copyouts == 2 && W.notes == 0);
    lkl_vec_fast_stats_get(&st1);
    CHECK(st1.refused_fault - st0.refused_fault == 2);
    CHECK(st1.hits == st0.hits);
    world_free();
}

/* quiesce racing an attempt in flight: it waits (sleeping) until the attempt has left the kernel structures; the attempt itself,
 * which passed its gates before the quiesce, completes; the next attempt is refused */
static void test_quiesce_waits(void)
{
    struct lkl_vec_regs r;

    world_reset();
    W.quiesce_during = 1;
    CHECK(try_(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, &r) == VF_DONE);
    pthread_join(W.qt, NULL);
    CHECK(__atomic_load_n(&W.quiesce_returned, __ATOMIC_SEQ_CST) == 1);
    W.quiesce_during = 0;
    expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0);
    world_free();
}

static void test_stats(void)
{
    struct lkl_vec_fast_stats a, b;
    struct lkl_vec_regs r;

    world_reset();
    lkl_vec_fast_stats_get(&a);
    CHECK(try_(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, &r) == VF_DONE);
    CHECK(try_(LKL_NR_GETCPU, 0, 0, &r) == VF_DONE);
    W.recheck_rc = -11;
    CHECK(try_(LKL_NR_TIME, 0, 0, &r) == VF_NORMAL);
    lkl_vec_fast_stats_get(&b);
    CHECK(b.hits - a.hits == 2 && b.refused - a.refused == 1 && b.refused_policy - a.refused_policy == 1);
    CHECK(b.per_call[2] - a.per_call[2] == 1 && b.per_call[4] - a.per_call[4] == 1 && b.per_call[1] == a.per_call[1]);
    world_free();
}


/* ---- the identity table ---- */
static const unsigned ident_nr[LKL_FAST_IDENT_CALLS] = { LKL_NR_GETPID, LKL_NR_GETTID, LKL_NR_GETPPID, LKL_NR_GETUID, LKL_NR_GETEUID, LKL_NR_GETGID, LKL_NR_GETEGID };

static void ident_world(void)
{
    world_reset();
    lkl_vec_fastident_enable();
}

/* a refused identity attempt leaves registers untouched, notes nothing, writes no user memory */
static void ident_refused(unsigned nr, int kernel_calls)
{
    struct lkl_vec_regs r, before = mk(nr, 0x11, 0x22);
    int rc;

    W.notes = 0; W.copyouts = 0; W.ident_calls = 0;
    r = before;
    rc = vec_fast_try(W.td, W.kt, &r);
    CHECK(rc == VF_NORMAL);
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);
    CHECK(W.notes == 0 && W.copyouts == 0 && W.ident_calls == kernel_calls);
}

static void test_ident_served(void)
{
    struct lkl_vec_regs r, before;
    struct lkl_vec_fast_stats st0;
    int i;

    ident_world();
    CHECK(W.ident_knob == 1 && W.ident_knob_alive_at_enable == 0);       /* the Linux side is switched on before any attempt is admitted */
    lkl_vec_fast_stats_get(&st0);
    for (i = 0; i < LKL_FAST_IDENT_CALLS; i++) {
        W.ident_rc = 0;
        W.ident_ret = 1000 + (uint64_t)i;
        W.ident_calls = 0;
        before = mk(ident_nr[i], 0x11, 0x22);
        r = before;
        CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE);
        CHECK(r.rax == 1000 + (uint64_t)i);
        before.rax = r.rax;
        CHECK(memcmp(&r, &before, sizeof(r)) == 0);                      /* only rax changes (rcx/r11/rip/rsp/orig_rax untouched) */
        CHECK(W.ident_calls == 1 && W.ident_nr == ident_nr[i] && W.ident_in_frame == 1);
        CHECK(W.copyouts == 0 && W.notes == 0 && W.bind_calls == 0 && W.recheck_calls == 0);   /* no user memory, no time-table calls, no note (nothing was due) */
    }
    W.ident_ret = 0;                                                      /* getppid 0 (parent outside the namespace) and uid 0 are real answers */
    r = mk(LKL_NR_GETPPID, 0, 0); r.rax = 77;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 0);
    W.ident_ret = 0xfffffffeull;                                          /* a 32-bit overflow id is returned zero-extended, as Linux does */
    r = mk(LKL_NR_GETUID, 0, 0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 0xfffffffeull);
    {
        struct lkl_vec_fast_stats st;

        lkl_vec_fast_stats_get(&st);
        CHECK(st.ident_per_call[0] - st0.ident_per_call[0] == 1 && st.ident_per_call[1] - st0.ident_per_call[1] == 1 &&
              st.ident_per_call[2] - st0.ident_per_call[2] == 2 && st.ident_per_call[3] - st0.ident_per_call[3] == 2 &&
              st.ident_per_call[4] - st0.ident_per_call[4] == 1 && st.ident_per_call[5] - st0.ident_per_call[5] == 1 &&
              st.ident_per_call[6] - st0.ident_per_call[6] == 1);
        CHECK(st.hits == st0.hits && st.refused == st0.refused);          /* the time table's counters are not the identity table's */
    }
    world_free();
}
static void test_ia32_ident(void)
{
    static const unsigned ia32_nr[] = {20, 224, 64, 199, 201, 200, 202};
    struct lkl_vec_regs r;
    int i;

    ident_world();
    for (i = 0; i < LKL_FAST_IDENT_CALLS; i++) {
        W.ident_ret = 200 + i;
        CHECK(try_ia32(ia32_nr[i], 0, 0, &r) == VF_DONE);
        CHECK(r.rax == 200 + (unsigned)i && W.ident_nr == ident_nr[i] &&
              r.orig_rax == (LKL_NR_IA32_TAG | ia32_nr[i]));
    }
    CHECK(try_ia32(24, 0, 0, &r) == VF_NORMAL); /* getuid16 has different overflow semantics */
    world_free();
}


static void test_ident_tables_independent(void)
{
    struct lkl_vec_regs r;

    world_reset();                                                        /* time table only */
    CHECK(lkl_vec_fast_enabled() && !lkl_vec_fastident_enabled());
    ident_refused(LKL_NR_GETPID, 0);
    CHECK(W.ident_knob == -1 || W.ident_knob == 0);
    world_free();
    world_reset(); CHECK(lkl_vec_fast_quiesce(10000) == 0); lkl_vec_fastident_enable();    /* identity table only */
    CHECK(!lkl_vec_fast_enabled() && lkl_vec_fastident_enabled());
    expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0);
    CHECK(W.bind_calls == 0);
    r = mk(LKL_NR_GETPID, 0, 0); W.ident_ret = 5;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 5);
    lkl_vec_fast_enable();                                                /* both */
    CHECK(try_(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, &r) == VF_DONE);
    r = mk(LKL_NR_GETPID, 0, 0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 5);
    world_free();
}

static void test_ident_gates(void)
{
    struct lkl_vec_regs r;
    int i;

    /* every native gate refuses before the kernel is asked */
    ident_world(); W.dead = 1; ident_refused(LKL_NR_GETPID, 0); world_free();
    ident_world(); __atomic_store_n(&W.kt->killed, 1, __ATOMIC_SEQ_CST); ident_refused(LKL_NR_GETPID, 0); world_free();
    ident_world(); __atomic_store_n(&W.kt->kick_pending, 1, __ATOMIC_SEQ_CST); ident_refused(LKL_NR_GETTID, 0); world_free();
    ident_world(); __atomic_store_n(&W.kt->in_entry, 1, __ATOMIC_SEQ_CST); ident_refused(LKL_NR_GETPPID, 0); world_free();
    ident_world(); W.td->td_siglist[0] |= 1u << (VEC_BSD_SIGKILL - 1); ident_refused(LKL_NR_GETUID, 0); world_free();
    ident_world(); W.proc->p_flag |= VEC_BSD_P_SINGLE_EXIT; ident_refused(LKL_NR_GETEUID, 0); world_free();
    ident_world(); W.td->td_siglist[0] |= 1u << (15 - 1); ident_refused(LKL_NR_GETGID, 0); world_free();
    ident_world(); W.proc->p_siglist[1] |= 1u; ident_refused(LKL_NR_GETEGID, 0); world_free();
    /* a due user-time tick refuses without asking the kernel (the ordinary entry charges it) */
    ident_world(); W.time_due = 1;
    { struct lkl_vec_fast_stats a, b; lkl_vec_fast_stats_get(&a); ident_refused(LKL_NR_GETPID, 0); lkl_vec_fast_stats_get(&b);
      CHECK(b.ident_acct - a.ident_acct == 1 && b.ident_refused - a.ident_refused == 1); }
    W.time_due = 0; W.ident_ret = 9; r = mk(LKL_NR_GETPID, 0, 0); CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 9);
    world_free();
    /* no ktask / no handle / a number that only truncates to ours / numbers next to ours */
    ident_world(); r = mk(LKL_NR_GETPID, 0, 0); CHECK(vec_fast_try(W.td, NULL, &r) == VF_NORMAL); world_free();
    ident_world(); W.kt->handle = NULL; ident_refused(LKL_NR_GETPID, 0); world_free();
    ident_world(); r = mk(LKL_NR_GETPID, 0, 0); r.orig_rax |= 1ull << 32; CHECK(vec_fast_try(W.td, W.kt, &r) == VF_NORMAL && W.ident_calls == 0); world_free();
    ident_world();
    for (i = 0; i < 400; i++) {
        int served = 0, j;

        for (j = 0; j < LKL_FAST_IDENT_CALLS; j++)
            served |= (unsigned)i == ident_nr[j];
        served |= i == LKL_NR_GETTIMEOFDAY || i == LKL_NR_TIME || i == LKL_NR_CLOCK_GETTIME || i == LKL_NR_CLOCK_GETRES || i == LKL_NR_GETCPU;   /* the time table's (enabled too) */
        if (served)
            continue;
        ident_refused((unsigned)i, 0);                                   /* getpgid 121, getsid 124, getresuid 118, getgroups 115 ... stay normal Linux calls */
    }
    world_free();
}

static void test_ident_kernel_refusals(void)
{
    struct lkl_vec_fast_stats st, st0;
    struct lkl_vec_regs r;
    int rc;

    ident_world();
    lkl_vec_fast_stats_get(&st0);
    for (rc = 1; rc <= 4; rc++) {
        W.ident_rc = rc;
        ident_refused(LKL_NR_GETPID, 1);
        ident_refused(LKL_NR_GETEGID, 1);
    }
    lkl_vec_fast_stats_get(&st);
    CHECK(st.ident_refused - st0.ident_refused == 8 && st.ident_policy - st0.ident_policy == 2 && st.ident_busy - st0.ident_busy == 2 &&
          st.ident_stale - st0.ident_stale == 2 && st.ident_acct - st0.ident_acct == 2);
    CHECK(st.ident_per_call[0] == st0.ident_per_call[0]);
    /* an unknown refusal class is a policy refusal (fail closed), never a served answer */
    W.ident_rc = 99; ident_refused(LKL_NR_GETUID, 1);
    lkl_vec_fast_stats_get(&st);
    CHECK(st.ident_policy - st0.ident_policy == 3);
    /* a kick / signal published during the attempt is seen before the answer is committed */
    W.ident_rc = 0; W.ident_ret = 3; W.kick_in_compute = 1; ident_refused(LKL_NR_GETPID, 1);
    W.kick_in_compute = 0; __atomic_store_n(&W.kt->kick_pending, 0, __ATOMIC_SEQ_CST);
    W.signal_in_compute = 1; ident_refused(LKL_NR_GETTID, 1);
    W.signal_in_compute = 0; W.proc->p_siglist[0] = 0;
    /* the frame ends DEAD (a core fault inside the frame): the caller leaves the thread; EXIT: ordinary path */
    W.frame_result = LKL_HOST_ENTRY_DEAD; r = mk(LKL_NR_GETPID, 0, 0); CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DEAD && r.rax == LKL_NR_GETPID);
    W.frame_result = LKL_HOST_ENTRY_EXIT; ident_refused(LKL_NR_GETPID, 1);
    W.frame_result = 0;
    r = mk(LKL_NR_GETPID, 0, 0); CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 3);
    world_free();
}

static void test_ident_quiesce(void)
{
    struct lkl_vec_regs r;

    ident_world();
    W.ident_ret = 4;
    W.quiesce_during = 1;
    r = mk(LKL_NR_GETPID, 0, 0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 4);        /* in flight when the quiesce started: completes */
    pthread_join(W.qt, NULL);
    CHECK(__atomic_load_n(&W.quiesce_returned, __ATOMIC_SEQ_CST) == 1 && W.ident_knob == 0 && !lkl_vec_fastident_enabled());
    W.quiesce_during = 0;
    ident_refused(LKL_NR_GETPID, 0);                                      /* the next one is refused before the kernel is asked */
    lkl_vec_fastident_enable();
    r = mk(LKL_NR_GETPID, 0, 0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE);
    world_free();
}

/* ---- the private futex-wake table ---- */
#define OP_WAKE_PRIVATE        0x81u
#define OP_WAKE_BITSET_PRIVATE 0x8au

static void futex_world(void)
{
    world_reset();
    lkl_vec_fastfutex_enable();
    W.word = 1;                                 /* the futex word equals the expected value (futex_regs: val = 1) unless a test changes it */
    W.owner = 4711;                             /* a mutex whose holder is off its CPU: the wait does not spin, unless a test changes it */
}

static struct lkl_vec_regs futex_regs(uint64_t uaddr, uint64_t op, uint64_t val3)
{
    struct lkl_vec_regs r = mk(LKL_NR_FUTEX, uaddr, op);

    r.rdx = 1; r.r9 = val3;
    return r;
}

/* a refused futex attempt leaves registers untouched, notes nothing, writes no user memory */
static void futex_refused(struct lkl_vec_regs before, int kernel_calls)
{
    struct lkl_vec_regs r = before;
    int rc;

    W.notes = 0; W.copyouts = 0; W.futex_calls = 0;
    rc = vec_fast_try(W.td, W.kt, &r);
    CHECK(rc == VF_NORMAL);
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);
    CHECK(W.notes == 0 && W.copyouts == 0 && W.futex_calls == kernel_calls);
}

static void test_futex_served(void)
{
    struct lkl_vec_regs r, before;
    struct lkl_vec_fastfutex_stats st0, st;

    futex_world();
    CHECK(W.futex_knob == 1 && W.futex_knob_alive_at_enable == 0);       /* the Linux side is switched on before any attempt is admitted */
    lkl_vec_fastfutex_stats_get(&st0);
    W.futex_ret = 0;
    before = futex_regs(0x7f0012345670ull, OP_WAKE_PRIVATE, 0);
    r = before; r.rax = 77;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 0);
    before.rax = 0;
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);                          /* only rax changes */
    CHECK(W.futex_calls == 1 && W.futex_uaddr == 0x7f0012345670ul && W.futex_in_frame == 1);
    CHECK(W.copyouts == 0 && W.notes == 0 && W.bind_calls == 0 && W.recheck_calls == 0 && W.ident_calls == 0);
    r = futex_regs(0x7f0012345674ull, OP_WAKE_BITSET_PRIVATE, 0x80000000ull);
    r.rdx = 0; r.r10 = (uint64_t)-1; r.r8 = (uint64_t)-1;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 0 && W.futex_uaddr == 0x7f0012345674ul);
    r = futex_regs(0x7f0012345678ull, OP_WAKE_BITSET_PRIVATE, 0xdeadbeef00000001ull);   /* the bitset is the low 32 bits of the argument */
    r.rdx = (uint64_t)-1;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 0);
    r = futex_regs(0x7f001234567cull, OP_WAKE_BITSET_PRIVATE, 0xffffffffull);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 0);
    lkl_vec_fastfutex_stats_get(&st);
    CHECK(st.hits - st0.hits == 4 && st.bitset_hits - st0.bitset_hits == 3 && st.attempts - st0.attempts == 4 && st.refused == st0.refused);
    world_free();
}

static void test_ia32_futex(void)
{
    struct lkl_vec_regs r, before;

    futex_world();
    W.futex_ret = 0;
    CHECK(try_ia32(LKL_IA32_NR_FUTEX, 0x712340, OP_WAKE_PRIVATE, &r) == VF_DONE);
    CHECK(r.rax == 0 && W.futex_uaddr == 0x712340);
    r = mk(LKL_IA32_NR_FUTEX, 0xbad0000, 0xbad0004);
    r.rbx = 0xfeed000000712344ull; r.rcx = 0xfeed00000000008aull; r.rbp = 0xabcd000080000000ull;
    r.orig_rax = LKL_NR_IA32_TAG | LKL_IA32_NR_FUTEX;
    before = r;
    CHECK(vec_fast_try_ia32(W.td, W.kt, &r) == VF_DONE && r.rax == 0 && W.futex_uaddr == 0x712344);
    r = before; r.rbp = 0;
    before = r;
    CHECK(vec_fast_try_ia32(W.td, W.kt, &r) == VF_NORMAL && memcmp(&r, &before, sizeof(r)) == 0);
    world_free();
}

/* Classify the full legacy opcode/flag space in both ABIs, preserving every fallback register. */
static void test_futex_ops(void)
{
    static const uint64_t other_ops[] = {
        0x100000081ull, 0x80000008aull, 0xffffffff00000081ull, /* upper bits: native int argument, ordinary entry decides */
        0x481, 0x48a, 0xffffffff,                             /* unknown bits/opcodes */
    };
    struct lkl_vec_regs r;
    unsigned i;
    int n;

    futex_world();
    for (unsigned cmd = 0; cmd < 0x80; ++cmd) {
        for (unsigned flags = 0; flags < 4; ++flags) {
            unsigned op = cmd | (flags << 7);  /* no flags, PRIVATE, CLOCK_REALTIME, both */
            for (unsigned bits = 0; bits <= 1; ++bits) {
                const int hit = op == OP_WAKE_PRIVATE || (op == OP_WAKE_BITSET_PRIVATE && bits != 0);
                for (unsigned abi = 0; abi < 3; ++abi) {
                    struct lkl_vec_regs before = futex_regs(0x712340, op, bits);
                    if (abi) {
                        before.rax = before.orig_rax = LKL_NR_IA32_TAG | (abi == 1 ? LKL_IA32_NR_FUTEX : 422u);
                        before.rbx = 0xdead000000712340ull;
                        before.rcx = 0xfeed000000000000ull | op;
                        before.rdx = 0xdead000000000001ull;
                        before.rbp = 0xbeef000000000000ull | bits;
                        before.rsi = 0x100100; before.rdi = 0x200200;
                    }
                    r = before;
                    W.futex_calls = 0;
                    int rc = abi ? vec_fast_try_ia32(W.td, W.kt, &r) : vec_fast_try(W.td, W.kt, &r);
                    int served = hit && abi < 2;
                    CHECK(rc == (served ? VF_DONE : VF_NORMAL) && W.futex_calls == served);
                    if (served) {
                        CHECK(W.futex_uaddr == 0x712340);
                        before.rax = 0;
                    }
                    CHECK(memcmp(&r, &before, sizeof(r)) == 0);
                }
            }
        }
    }
    for (i = 0; i < sizeof(other_ops) / sizeof(other_ops[0]); i++)
        futex_refused(futex_regs(0x7f0000001000ull, other_ops[i], 0xffffffffull), 0);
    futex_refused(futex_regs(0x7f0000001000ull, OP_WAKE_BITSET_PRIVATE, 0), 0);                  /* bitset 0: -EINVAL in Linux */
    futex_refused(futex_regs(0x7f0000001000ull, OP_WAKE_BITSET_PRIVATE, 0x100000000ull), 0);     /* the low 32 bits are 0 */
    for (n = 0; n < 700; n++) {                                                                  /* every other syscall number */
        if (n == LKL_NR_FUTEX || n == LKL_NR_SCHED_YIELD)
            continue;
        r = futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 1);
        r.orig_rax = r.rax = (uint64_t)n;
        W.futex_calls = 0;
        if (n == LKL_NR_GETPID || n == LKL_NR_GETTID || n == LKL_NR_GETPPID || n == LKL_NR_GETUID || n == LKL_NR_GETEUID || n == LKL_NR_GETGID || n == LKL_NR_GETEGID)
            continue;                                                                            /* identity numbers belong to the (off) identity table */
        if (n == LKL_NR_GETTIMEOFDAY || n == LKL_NR_TIME || n == LKL_NR_CLOCK_GETTIME || n == LKL_NR_CLOCK_GETRES || n == LKL_NR_GETCPU)
            continue;                                                                            /* the time table's (enabled by world_reset) */
        CHECK(vec_fast_try(W.td, W.kt, &r) == VF_NORMAL && W.futex_calls == 0);
    }
    r = futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0); r.orig_rax |= 1ull << 32;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_NORMAL && W.futex_calls == 0);                      /* a number that only truncates to ours */
    W.kt->ia32_process = 1;
    futex_refused(futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0), 0);                         /* i386 process: its own numbering and ABI */
    W.kt->ia32_process = 0;
    r = futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE);
    world_free();
}

static void test_futex_tables_independent(void)
{
    struct lkl_vec_regs r;

    world_reset();                                                       /* time table only */
    CHECK(lkl_vec_fast_enabled() && !lkl_vec_fastfutex_enabled() && !lkl_vec_fastident_enabled());
    futex_refused(futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0), 0);
    CHECK(W.futex_knob == -1 || W.futex_knob == 0);
    world_free();
    world_reset(); CHECK(lkl_vec_fast_quiesce(10000) == 0); lkl_vec_fastfutex_enable();   /* futex table only */
    CHECK(!lkl_vec_fast_enabled() && !lkl_vec_fastident_enabled() && lkl_vec_fastfutex_enabled());
    expect_refused(LKL_NR_CLOCK_GETTIME, 1, 0x7000100, 0);
    r = mk(LKL_NR_GETPID, 0, 0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_NORMAL && W.ident_calls == 0);
    r = futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE);
    lkl_vec_fastident_enable();                                          /* both */
    r = mk(LKL_NR_GETPID, 0, 0); W.ident_ret = 5;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 5);
    r = futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE);
    world_free();
}

static void test_futex_gates(void)
{
    struct lkl_vec_regs r;
    const struct lkl_vec_regs q = futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0);

    futex_world(); W.dead = 1; futex_refused(q, 0); world_free();
    futex_world(); __atomic_store_n(&W.kt->killed, 1, __ATOMIC_SEQ_CST); futex_refused(q, 0); world_free();
    futex_world(); __atomic_store_n(&W.kt->kick_pending, 1, __ATOMIC_SEQ_CST); futex_refused(q, 0); world_free();
    futex_world(); __atomic_store_n(&W.kt->in_entry, 1, __ATOMIC_SEQ_CST); futex_refused(q, 0); world_free();
    futex_world(); W.td->td_siglist[0] |= 1u << (VEC_BSD_SIGKILL - 1); futex_refused(q, 0); world_free();
    futex_world(); W.proc->p_flag |= VEC_BSD_P_SINGLE_EXIT; futex_refused(q, 0); world_free();
    futex_world(); W.td->td_siglist[0] |= 1u << (15 - 1); futex_refused(q, 0); world_free();
    futex_world(); W.proc->p_siglist[1] |= 1u; futex_refused(q, 0); world_free();
    /* a due user-time tick refuses without asking the kernel */
    futex_world(); W.time_due = 1;
    { struct lkl_vec_fastfutex_stats a, b; lkl_vec_fastfutex_stats_get(&a); futex_refused(q, 0); lkl_vec_fastfutex_stats_get(&b);
      CHECK(b.acct - a.acct == 1 && b.refused - a.refused == 1 && b.attempts - a.attempts == 1); }
    W.time_due = 0; r = q; CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE);
    world_free();
    futex_world(); r = q; CHECK(vec_fast_try(W.td, NULL, &r) == VF_NORMAL); world_free();
    futex_world(); W.kt->handle = NULL; futex_refused(q, 0); world_free();
}

static void test_futex_kernel_refusals(void)
{
    struct lkl_vec_fastfutex_stats st, st0;
    struct lkl_vec_regs r;
    const struct lkl_vec_regs q = futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0);
    int rc;

    futex_world();
    lkl_vec_fastfutex_stats_get(&st0);
    for (rc = 1; rc <= 6; rc++) {
        if (rc == 2 || rc == 3)
            continue;
        W.futex_rc = rc;
        futex_refused(q, 1);
    }
    lkl_vec_fastfutex_stats_get(&st);
    CHECK(st.refused - st0.refused == 4 && st.policy - st0.policy == 1 && st.acct - st0.acct == 1 && st.nonempty - st0.nonempty == 1 && st.args - st0.args == 1);
    W.futex_rc = 99; futex_refused(q, 1);                                /* an unknown class (a retired gate code) fails closed */
    W.futex_rc = 2; futex_refused(q, 1);
    lkl_vec_fastfutex_stats_get(&st);
    CHECK(st.policy - st0.policy == 3 && st.hits == st0.hits);
    /* a kick / signal published during the attempt is seen before the answer is committed */
    W.futex_rc = 0; W.kick_in_compute = 1; futex_refused(q, 1);
    W.kick_in_compute = 0; __atomic_store_n(&W.kt->kick_pending, 0, __ATOMIC_SEQ_CST);
    W.signal_in_compute = 1; futex_refused(q, 1);
    W.signal_in_compute = 0; W.proc->p_siglist[0] = 0;
    W.time_due_in_frame = 1; futex_refused(q, 1);
    W.time_due_in_frame = W.time_due = 0;
    /* the frame ends DEAD: the caller leaves the thread; EXIT: ordinary path */
    W.frame_result = LKL_HOST_ENTRY_DEAD; r = q; CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DEAD && r.rax == LKL_NR_FUTEX);
    W.frame_result = LKL_HOST_ENTRY_EXIT; futex_refused(q, 1);
    W.frame_result = 0;
    r = q; CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 0);
    world_free();
}

static void test_futex_quiesce(void)
{
    struct lkl_vec_regs r;
    const struct lkl_vec_regs q = futex_regs(0x7f0000001000ull, OP_WAKE_PRIVATE, 0);

    futex_world();
    W.quiesce_during = 1;
    r = q;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == 0);        /* in flight when the quiesce started: completes */
    pthread_join(W.qt, NULL);
    CHECK(__atomic_load_n(&W.quiesce_returned, __ATOMIC_SEQ_CST) == 1 && W.futex_knob == 0 && !lkl_vec_fastfutex_enabled());
    W.quiesce_during = 0;
    futex_refused(q, 0);                                                 /* the next one is refused before the kernel is asked */
    lkl_vec_fastfutex_enable();
    r = q;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE);
    world_free();
}

/* ---- the lease-free -EAGAIN of a private futex wait (no timeout, the word differs) ---- */
#define OP_WAIT_PRIVATE        0x80u
#define OP_WAIT_BITSET_PRIVATE 0x89u

/* a refused wait attempt leaves registers untouched, notes nothing, writes no user memory, never touches the wake gate */
static void wait_refused(struct lkl_vec_regs before, int gate_calls, int copyins)
{
    struct lkl_vec_regs r = before;
    int rc;

    W.notes = 0; W.copyouts = 0; W.futex_calls = 0; W.wait_calls = 0; W.copyins = 0;
    rc = vec_fast_try(W.td, W.kt, &r);
    CHECK(rc == VF_NORMAL);
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);
    CHECK(W.notes == 0 && W.copyouts == 0 && W.futex_calls == 0 && W.wait_calls == gate_calls && W.copyins == copyins);
}

static void test_futex_wait(void)
{
    struct lkl_vec_regs r, before;
    struct lkl_vec_fastfutex_stats st0, st;
    int rc;

    futex_world();
    lkl_vec_fastfutex_stats_get(&st0);
    W.word = 2;                                                           /* the expected value is 1: the word changed */
    before = futex_regs(0x7f0012345670ull, OP_WAIT_PRIVATE, 0);
    r = before; r.rax = 77;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == (uint64_t)-11);
    before.rax = (uint64_t)-11;
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);                           /* only rax changes */
    CHECK(W.wait_calls == 1 && W.wait_uaddr == 0x7f0012345670ul && W.wait_in_frame == 1 && W.futex_calls == 0);
    CHECK(W.copyins == 1 && W.ci_uaddr == 0x7f0012345670ul && W.ci_len == 4 && !W.copyin_in_frame);   /* the word is read after the gate, outside the frame */
    CHECK(W.copyouts == 0 && W.notes == 0 && W.bind_calls == 0 && W.recheck_calls == 0 && W.ident_calls == 0);
    r = futex_regs(0x7f0012345674ull, OP_WAIT_BITSET_PRIVATE, 0xffffffffull);       /* WAIT_BITSET with a nonzero bitset */
    r.rdx = 0xdead000000000001ull;                                        /* only the low 32 bits are the expected value */
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == (uint64_t)-11 && W.wait_uaddr == 0x7f0012345674ul);
    r = futex_regs(0x7f0012345678ull, OP_WAIT_BITSET_PRIVATE, 0xdeadbeef00000001ull);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE && r.rax == (uint64_t)-11);
    lkl_vec_fastfutex_stats_get(&st);
    CHECK(st.wait_hits - st0.wait_hits == 3 && st.wait_attempts - st0.wait_attempts == 3 && st.wait_equal == st0.wait_equal && st.wait_fault == st0.wait_fault && st.wait_refused == st0.wait_refused);
    CHECK(st.attempts == st0.attempts && st.hits == st0.hits && st.refused == st0.refused);         /* the wake counters are the wake table's */

    /* the word still equals the expected value: the caller sleeps, the ordinary entry queues it; the upper 32 bits of val are not part of it */
    W.word = 1;
    wait_refused(futex_regs(0x7f0012345670ull, OP_WAIT_PRIVATE, 0), 1, 2);
    before = futex_regs(0x7f0012345670ull, OP_WAIT_PRIVATE, 0);
    before.rdx = 0xdead000000000001ull;
    wait_refused(before, 1, 2);
    lkl_vec_fastfutex_stats_get(&st);
    CHECK(st.wait_equal - st0.wait_equal == 2);
    /* the word cannot be read: the ordinary entry answers -EFAULT or maps the page */
    W.word = 2; W.copyin_fail = 1;
    wait_refused(futex_regs(0x7f0012345670ull, OP_WAIT_PRIVATE, 0), 1, 1);
    W.copyin_fail = 0;
    lkl_vec_fastfutex_stats_get(&st);
    CHECK(st.wait_fault - st0.wait_fault == 1);
    /* a gate refusal (policy, uncharged time, unaligned / out-of-range address) never reads the word */
    { static const int rcs[] = { 1 /* POLICY */, 4 /* ACCT */, 6 /* ARGS */, 5 /* NONEMPTY */, 77 };
      for (unsigned i = 0; i < sizeof(rcs) / sizeof(rcs[0]); i++) {
          W.wait_rc = rcs[i];
          wait_refused(futex_regs(0x7f0012345670ull, OP_WAIT_PRIVATE, 0), 1, 0);
      }
      W.wait_rc = 0; }
    lkl_vec_fastfutex_stats_get(&st);
    CHECK(st.wait_refused - st0.wait_refused == 5);
    /* ops: WAIT_BITSET with bitset 0 is -EINVAL in Linux; a timeout that cannot be read is the ordinary entry's; CLOCK_REALTIME waits are not ours */
    wait_refused(futex_regs(0x7f0012345670ull, OP_WAIT_BITSET_PRIVATE, 0), 0, 0);
    wait_refused(futex_regs(0x7f0012345670ull, OP_WAIT_BITSET_PRIVATE, 0x100000000ull), 0, 0);
    before = futex_regs(0x7f0012345670ull, OP_WAIT_PRIVATE, 0);
    before.r10 = 0x7f00aaaa0000ull;
    W.copyin_fail = 1;
    wait_refused(before, 1, 1);
    W.copyin_fail = 0;
    wait_refused(futex_regs(0x7f0012345670ull, 0x189, 0xffffffffull), 0, 0);       /* WAIT_BITSET|PRIVATE|CLOCK_REALTIME */
    wait_refused(futex_regs(0x7f0012345670ull, 0x82, 0), 0, 0);                    /* FUTEX_REQUEUE_PRIVATE */
    wait_refused(futex_regs(0x7f0012345670ull, 0x8b, 0), 0, 0);                    /* FUTEX_CMP_REQUEUE_PI|PRIVATE */
    W.kt->ia32_process = 1;
    wait_refused(futex_regs(0x7f0012345670ull, OP_WAIT_PRIVATE, 0), 0, 0);        /* an i386 process uses its own numbers */
    W.kt->ia32_process = 0;
    before = futex_regs(0x7f0012345670ull, OP_WAIT_PRIVATE, 0);
    before.orig_rax |= 1ull << 32;
    wait_refused(before, 0, 0);
    world_free();

    /* the native gates: nothing is attempted, nothing is read */
    { const struct lkl_vec_regs q = futex_regs(0x7f0000001000ull, OP_WAIT_PRIVATE, 0);
      futex_world(); W.word = 2; W.dead = 1; wait_refused(q, 0, 0); world_free();
      futex_world(); W.word = 2; __atomic_store_n(&W.kt->killed, 1, __ATOMIC_SEQ_CST); wait_refused(q, 0, 0); world_free();
      futex_world(); W.word = 2; __atomic_store_n(&W.kt->kick_pending, 1, __ATOMIC_SEQ_CST); wait_refused(q, 0, 0); world_free();
      futex_world(); W.word = 2; __atomic_store_n(&W.kt->in_entry, 1, __ATOMIC_SEQ_CST); wait_refused(q, 0, 0); world_free();
      futex_world(); W.word = 2; W.td->td_siglist[0] |= 1u << (VEC_BSD_SIGKILL - 1); wait_refused(q, 0, 0); world_free();
      futex_world(); W.word = 2; W.proc->p_flag |= VEC_BSD_P_SINGLE_EXIT; wait_refused(q, 0, 0); world_free();
      futex_world(); W.word = 2; W.td->td_siglist[0] |= 1u << (15 - 1); wait_refused(q, 0, 0); world_free();
      futex_world(); W.word = 2; W.proc->p_siglist[1] |= 1u; wait_refused(q, 0, 0); world_free();
      futex_world(); W.word = 2; W.time_due = 1; wait_refused(q, 0, 0); world_free();
      /* a kick / signal / due time that lands while the word is being read: the ordinary entry sees it first */
      futex_world(); W.word = 2; W.kick_in_compute = 1; wait_refused(q, 1, 1); world_free();
      futex_world(); W.word = 2; W.signal_in_compute = 1; wait_refused(q, 1, 1); world_free();
      futex_world(); W.word = 2; W.time_due_in_frame = 1; wait_refused(q, 1, 1); world_free(); }

    /* a core fault inside the gate: DEAD is DEAD, EXIT is the ordinary entry's; nothing is read */
    futex_world(); W.word = 2; W.frame_result = LKL_HOST_ENTRY_DEAD;
    r = futex_regs(0x7f0000001000ull, OP_WAIT_PRIVATE, 0);
    W.copyins = 0;
    rc = vec_fast_try(W.td, W.kt, &r);
    CHECK(rc == VF_DEAD && W.copyins == 0);
    world_free();
    futex_world(); W.word = 2; W.frame_result = LKL_HOST_ENTRY_EXIT;
    r = futex_regs(0x7f0000001000ull, OP_WAIT_PRIVATE, 0);
    W.copyins = 0;
    rc = vec_fast_try(W.td, W.kt, &r);
    CHECK(rc == VF_NORMAL && W.copyins == 0);
    world_free();

    /* the table off: nothing is attempted */
    world_reset(); W.word = 2;
    wait_refused(futex_regs(0x7f0000001000ull, OP_WAIT_PRIVATE, 0), 0, 0);
    world_free();

    /* i386 (int 0x80, futex number 240): ebx = uaddr, ecx = op, edx = val, esi = timeout, ebp = val3; the result is eax */
    futex_world(); W.word = 2;
    r = mk(LKL_IA32_NR_FUTEX, 0xbad0000, 0xbad0004);
    r.rbx = 0xfeed000000712340ull; r.rcx = 0xfeed000000000080ull; r.rdx = 0xdead000000000001ull; r.rsi = 0; r.rbp = 0;
    r.orig_rax = LKL_NR_IA32_TAG | LKL_IA32_NR_FUTEX;
    before = r;
    CHECK(vec_fast_try_ia32(W.td, W.kt, &r) == VF_DONE && r.rax == 0xfffffff5ull && W.wait_uaddr == 0x712340);
    before.rax = 0xfffffff5ull;
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);
    r = before; r.rax = r.orig_rax; r.rsi = W.ts_uaddr = 0x100100;         /* a timeout: two 32-bit words */
    { static const struct { int32_t t[4]; int ok; } ts32[] = { { { 5, 999999999, -1, -1 }, 1 }, { { 5, 1000000000, 0, 0 }, 0 }, { { -1, 5, 0, 0 }, 0 }, { { 5, -5, 0, 0 }, 0 } };
      before = r;
      for (unsigned i = 0; i < 4; i++) {
          r = before;
          memcpy(W.ts, ts32[i].t, 16);
          CHECK(vec_fast_try_ia32(W.td, W.kt, &r) == (ts32[i].ok ? VF_DONE : VF_NORMAL));
          if (!ts32[i].ok)
              CHECK(memcmp(&r, &before, sizeof(r)) == 0);
      } }
    world_free();
}

/* The bounded spin before the ordinary entry puts the caller to sleep: 1 us per look at the clock, so its length is a number of reads. */
#define SPIN_READS 21                   /* 20 us: the clock is looked at once before the first read and once after each */
static uint64_t next_word = 0x7f0100000000ull;
static uint64_t fresh(void) { return next_word += 64; }         /* a lock no earlier wait has a history on (two of these never share an entry of the table: checked below) */

static int waits(uint64_t uaddr, uint64_t op, uint64_t timeout)      /* the reads of the word that one wait makes, negative: it was answered -EAGAIN */
{
    struct lkl_vec_regs r = futex_regs(uaddr, op, 0xffffffffull), before;
    int rc;

    r.r10 = timeout;
    before = r;
    W.copyins = 0; W.queued_calls = 0;
    rc = vec_fast_try(W.td, W.kt, &r);
    if (rc == VF_DONE) {
        before.rax = (uint64_t)-11;
        CHECK(memcmp(&r, &before, sizeof(r)) == 0);
        return -W.copyins;
    }
    CHECK(rc == VF_NORMAL && memcmp(&r, &before, sizeof(r)) == 0);
    return W.copyins;
}

static void spin_world(void)
{
    futex_world();
    W.stepped = 1;
    W.running = 1;
    W.word2 = 0;
    lkl_host_pri_hook = pri_hook;
}

static void test_futex_spin(void)
{
    static const uint64_t ops[] = { OP_WAIT_PRIVATE, OP_WAIT_BITSET_PRIVATE, 0, 9 };
    static const int64_t good[2] = { 5, 999999999 }, brief[2] = { 0, 19999 }, bad[][2] = { { 0, 1000000000 }, { 0, -1 }, { -1, 0 } };
    uint64_t a;
    unsigned i, k;

    /* the lock is released while the caller spins: -EAGAIN at that read, private or shared */
    spin_world();
    for (i = 0; i < 4; i++) {
        W.change_at = 6;
        CHECK(waits(fresh(), ops[i], 0) == -6);
        CHECK(W.queued_calls == 0);                             /* the holder is known to run: nobody else matters */
    }
    /* ... whatever else waits for the CPU */
    W.queued = 1;
    CHECK(waits(fresh(), OP_WAIT_PRIVATE, 0) == -6);
    world_free();

    /* it stays taken: the spin ends after 20 us, and the next waits on this word sleep at once, 1, 3, 7 ... 63 of them */
    spin_world();
    a = fresh();
    for (k = 1; k <= 8; k++) {
        const unsigned quiet = (1u << (k < 6 ? k : 6)) - 1u;

        CHECK(waits(a, OP_WAIT_PRIVATE, 0) == 1 + SPIN_READS - 1);
        for (i = 0; i < quiet; i++)
            CHECK(waits(a, OP_WAIT_PRIVATE, 0) == 1);
    }
    /* one spin that succeeds and the word is an ordinary lock again */
    W.change_at = 3;
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == -3);
    W.change_at = 0;
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == SPIN_READS);
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == 1);
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == SPIN_READS);
    world_free();

    /* the holder is not on a CPU: no spin, and that says nothing about the lock */
    spin_world();
    a = fresh();
    W.running = 0;
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == 2 && waits(a, OP_WAIT_PRIVATE, 0) == 2);
    W.running = 1; W.change_at = 6;
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == -6);
    /* the holder is not known (another kind of lock): it may be the one that waits for this CPU ... */
    a = fresh();
    W.running = -1; W.change_at = 0; W.queued = 1;
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == 5 && W.queued_calls == 1);
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == 1);                   /* the next waits do not look again, as after a long wait */
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == 5);
    /* ... or nobody waits, then every holder that can run does */
    a = fresh();
    W.queued = 0; W.change_at = 10;
    CHECK(waits(a, OP_WAIT_PRIVATE, 0) == -10);
    W.owner = 0;                                                /* a word at the end of a page is read alone: nothing beyond it */
    CHECK(waits(0x7f0200000ffcull, OP_WAIT_PRIVATE, 0) == -10 && W.ci_len == 4);
    CHECK(waits(0x7f0200000ff4ull, OP_WAIT_PRIVATE, 0) == -10 && W.ci_len == 12);
    /* no policy (FreeBSD): the same */
    lkl_host_pri_hook = NULL;
    CHECK(waits(fresh(), OP_WAIT_PRIVATE, 0) == -10);
    W.change_at = 0;
    CHECK(waits(fresh(), OP_WAIT_PRIVATE, 0) == SPIN_READS);
    world_free();

    /* a kick ends the spin, also when the word changes at the same read */
    spin_world(); W.kick_at = 4;
    CHECK(waits(fresh(), OP_WAIT_PRIVATE, 0) == 4);
    world_free();
    spin_world(); W.kick_at = W.change_at = 4;
    CHECK(waits(fresh(), OP_WAIT_PRIVATE, 0) == 4);
    world_free();

    /* timeouts: a valid one spins too, except one shorter than the spin; an invalid one is Linux's to refuse, before anybody reads the word */
    spin_world();
    W.ts_uaddr = 0x7f0300000000ull;
    W.change_at = 6;
    memcpy(W.ts, good, 16);
    CHECK(waits(fresh(), OP_WAIT_PRIVATE, W.ts_uaddr) == -6);
    CHECK(waits(fresh(), OP_WAIT_BITSET_PRIVATE, W.ts_uaddr) == -6);
    memcpy(W.ts, brief, 16);
    CHECK(waits(fresh(), OP_WAIT_PRIVATE, W.ts_uaddr) == 1);
    CHECK(waits(fresh(), OP_WAIT_BITSET_PRIVATE, W.ts_uaddr) == -6);        /* an absolute time */
    W.change_at = 1;
    for (i = 0; i < 3; i++) {
        memcpy(W.ts, bad[i], 16);
        CHECK(waits(fresh(), OP_WAIT_PRIVATE, W.ts_uaddr) == 0);
    }
    world_free();

    /* FUTEX_LOCK_PI, FUTEX_LOCK_PI2: always the ordinary entry, after a spin while the holder that the word names runs and nobody sleeps on the lock */
    for (i = 0; i < 4; i++) {
        static const uint64_t pi[] = { 6, 0x86, 13, 0x8d };

        spin_world();
        W.owner = W.word = 4711; W.change_at = 6;
        CHECK(waits(fresh(), pi[i], 0) == 6 && W.wait_calls == 0 && W.ci_len == 4);
        W.running = 0;
        CHECK(waits(fresh(), pi[i], 0) == 1);
        W.running = 1; W.word |= 0x80000000u;
        CHECK(waits(fresh(), pi[i], 0) == 1);
        W.word = 4711; __atomic_store_n(&W.kt->kick_pending, 1, __ATOMIC_SEQ_CST);
        CHECK(waits(fresh(), pi[i], 0) == 0);
        world_free();
    }
    lkl_host_pri_hook = NULL;
}

#define FFX_OK   0
#define FFX_BUSY 7                  /* mirror of LKL_FAST_FUTEX_BUSY */

static struct lkl_vec_regs
yield_regs(void)
{
    struct lkl_vec_regs r;

    memset(&r, 0, sizeof(r));
    r.orig_rax = r.rax = LKL_NR_SCHED_YIELD;
    r.rdi = 0x1111; r.rsi = 0x2222;
    return r;
}

/* refused: the registers are untouched, the ordinary entry runs, the gate was asked `gate` times, nothing else of the fast tables ran */
static void
yield_refused(struct lkl_vec_regs r, int gate)
{
    struct lkl_vec_regs before = r;

    W.yield_calls = 0; W.futex_calls = 0; W.wait_calls = 0; W.copyins = 0; W.copyouts = 0;
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_NORMAL);
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);
    CHECK(W.yield_calls == gate);
    CHECK(W.futex_calls == 0 && W.wait_calls == 0 && W.copyins == 0 && W.copyouts == 0);
}

static void
test_sched_yield(void)
{
    struct lkl_vec_regs r, before;
    struct lkl_vec_fastfutex_stats s0, s1;
    int rc;

    futex_world();
    W.yield_rc = FFX_OK;
    r = yield_regs(); r.rax = 77;
    before = r;
    W.yield_calls = 0;
    lkl_vec_fastfutex_stats_get(&s0);
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DONE);
    CHECK(r.rax == 0);                                                      /* sched_yield() returns 0 */
    before.rax = 0;
    CHECK(memcmp(&r, &before, sizeof(r)) == 0);                             /* nothing else moved */
    CHECK(W.yield_calls == 1 && W.yield_in_frame == 1);                     /* the kernel gate ran inside the host-entry frame */
    CHECK(W.futex_calls == 0 && W.wait_calls == 0 && W.copyins == 0 && W.copyouts == 0);
    lkl_vec_fastfutex_stats_get(&s1);
    CHECK(s1.yield_attempts == s0.yield_attempts + 1 && s1.yield_hits == s0.yield_hits + 1);
    CHECK(s1.yield_busy == s0.yield_busy && s1.yield_refused == s0.yield_refused);
    CHECK(s1.attempts == s0.attempts && s1.wait_attempts == s0.wait_attempts);    /* the wake / wait tables were not touched */
    /* i386 number 158 and the int80 ABI */
    r = yield_regs(); r.orig_rax = r.rax = LKL_IA32_NR_SCHED_YIELD; r.rax = 5;
    CHECK(vec_fast_try_ia32(W.td, W.kt, &r) == VF_DONE && r.rax == 0);
    /* BUSY: another task is runnable, counted apart */
    W.yield_rc = FFX_BUSY;
    lkl_vec_fastfutex_stats_get(&s0);
    yield_refused(yield_regs(), 1);
    lkl_vec_fastfutex_stats_get(&s1);
    CHECK(s1.yield_busy == s0.yield_busy + 1 && s1.yield_refused == s0.yield_refused && s1.yield_hits == s0.yield_hits);
    /* every other kernel verdict is a plain refusal */
    lkl_vec_fastfutex_stats_get(&s0);
    for (rc = 1; rc < 7; rc++) {
        W.yield_rc = rc;
        yield_refused(yield_regs(), 1);
    }
    W.yield_rc = 99;
    yield_refused(yield_regs(), 1);
    lkl_vec_fastfutex_stats_get(&s1);
    CHECK(s1.yield_refused == s0.yield_refused + 7 && s1.yield_busy == s0.yield_busy);
    world_free();
    /* native-side gates: the kernel is never asked */
    { const struct lkl_vec_regs q = yield_regs();
      struct lkl_vec_regs hi = q;

      hi.orig_rax |= 1ull << 32;
      futex_world(); yield_refused(hi, 0); world_free();
      futex_world(); W.kt->handle = NULL; yield_refused(q, 0); world_free();
      futex_world(); W.kt->ia32_process = 1; yield_refused(q, 0); world_free();
      futex_world(); W.dead = 1; yield_refused(q, 0); world_free();
      futex_world(); __atomic_store_n(&W.kt->killed, 1, __ATOMIC_SEQ_CST); yield_refused(q, 0); world_free();
      futex_world(); __atomic_store_n(&W.kt->kick_pending, 1, __ATOMIC_SEQ_CST); yield_refused(q, 0); world_free();
      futex_world(); __atomic_store_n(&W.kt->in_entry, 1, __ATOMIC_SEQ_CST); yield_refused(q, 0); world_free();
      futex_world(); W.td->td_siglist[0] |= 1u << (VEC_BSD_SIGKILL - 1); yield_refused(q, 0); world_free();
      futex_world(); W.proc->p_flag |= VEC_BSD_P_SINGLE_EXIT; yield_refused(q, 0); world_free();
      futex_world(); W.td->td_siglist[0] |= 1u << (15 - 1); yield_refused(q, 0); world_free();
      futex_world(); W.proc->p_siglist[1] |= 1u; yield_refused(q, 0); world_free();
      futex_world(); W.time_due = 1; yield_refused(q, 0); world_free();
      /* a kick / signal / due time that lands while the gate runs: the ordinary entry sees it first */
      futex_world(); W.kick_in_compute = 1; yield_refused(q, 1); world_free();
      futex_world(); W.signal_in_compute = 1; yield_refused(q, 1); world_free();
      futex_world(); W.time_due_in_frame = 1; yield_refused(q, 1); world_free(); }
    /* a core fault inside the gate: DEAD is DEAD, EXIT is the ordinary entry's */
    futex_world(); W.frame_result = LKL_HOST_ENTRY_DEAD;
    r = yield_regs();
    CHECK(vec_fast_try(W.td, W.kt, &r) == VF_DEAD);
    world_free();
    futex_world(); W.frame_result = LKL_HOST_ENTRY_EXIT;
    yield_refused(yield_regs(), 1);
    world_free();
    /* the futex table off: the ordinary entry, the kernel is never asked */
    world_reset();
    lkl_vec_fastfutex_stats_get(&s0);
    yield_refused(yield_regs(), 0);
    lkl_vec_fastfutex_stats_get(&s1);
    CHECK(s1.yield_attempts == s0.yield_attempts && s1.yield_refused == s0.yield_refused);     /* the table never saw it */
    world_free();
}


int main(void)
{
    mock_fill_kabi(&lkl_core_kabi);
    lkl_core_host_ops.time = host_time_ns;
    lkl_core_imports.copyout = mock_copyout;
    lkl_core_imports.copyin = mock_copyin;
    lkl_core_imports.pause_sbt = (int (*)(const char *, lki_sbt, lki_sbt, int))mock_pause;
    fast_test_tsc = fake_tsc;
    test_served();
    test_ia32_time();
    test_time_namespace();
    test_gates();
    test_compute_refusals();
    test_copyout_faults();
    test_stats();
    test_quiesce_waits();
    test_ident_served();
    test_ia32_ident();
    test_ident_tables_independent();
    test_ident_gates();
    test_ident_kernel_refusals();
    test_ident_quiesce();
    test_futex_served();
    test_ia32_futex();
    test_futex_ops();
    test_futex_tables_independent();
    test_futex_gates();
    test_futex_kernel_refusals();
    test_futex_quiesce();
    test_futex_wait();
    test_futex_spin();
    test_sched_yield();
    /* quiesce with nothing in flight returns at once, no sleep */
    world_reset(); W.pauses = 0; CHECK(lkl_vec_fast_quiesce(10000) == 0); CHECK(W.pauses == 0); world_free();
    printf("{\"test\":\"core_vec_fast_glue_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", g_checks, g_fail, g_fail ? 1 : 0);
    return g_fail ? 1 : 0;
}
