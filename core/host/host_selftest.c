/*
 * host_selftest.c - see lkl_host_selftest.h.  Whole file compiled out unless
 * LKL_CORE_TEST=1; it ships in no production blob.
 *
 * Not reentrant (static state in .bss); the control layer serializes it.
 * Waits in the test driver itself are 1 ms pause_sbt() sleeps with a bounded
 * count (never a spin); everything under test blocks through the host ops.
 */
#include "host_internal.h"
#include "lkl_host_selftest.h"

#if defined(LKL_CORE_TEST) && LKL_CORE_TEST

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
extern struct lkl_kabi lkl_core_kabi __attribute__((visibility("hidden")));

#define HOST_SBT_1MS_T 4294967ll
#define OPS (&lkl_core_host_ops)

static u32 st_checks, st_fail, st_first, st_phase;
static u64 st_kstack_bytes;

#define CHECK(c) do { \
    H_ADD(&st_checks, 1); \
    if (!(c)) { H_ADD(&st_fail, 1); if (st_first == 0) st_first = (u32)__LINE__; } \
} while (0)

static void
ms_sleep(int ms)
{
    int i;

    for (i = 0; i < ms; i++)
        (void)HK(pause_sbt)("lkltest", HOST_SBT_1MS_T, 0, 0);
}

static int
kwait(int (*pred)(void *), void *arg, int ms)
{
    int i;

    for (i = 0; i < ms; i++) {
        if (pred(arg))
            return 1;
        ms_sleep(1);
    }
    return pred(arg);
}

static int
pred_idle(void *unused)
{
    struct lkl_host_stats s;

    (void)unused;
    lkl_host_stats(&s);
    return s.nkthread == 1;
}

static void
wait_idle(void)
{
    CHECK(kwait(pred_idle, NULL, 3000));
}

/* Position of the log ring's head: everything read from there on is new. */
static lkl_u64
log_head(void)
{
    static char scratch[240];
    lkl_u64 cur = 0;
    lkl_u32 lost;

    while (lkl_host_log_read(&cur, scratch, sizeof(scratch), &lost) != 0)
        ;
    return cur;
}

/* ---- sem / mutex ---------------------------------------------------------- */

struct sem_ctx {
    struct lkl_sem *s;
    u32 n;
    u32 total;
};
static struct sem_ctx sc;

static void
t_producer(void *p)
{
    struct sem_ctx *c = p;
    u32 i;

    for (i = 0; i < c->n; i++)
        OPS->sem_up(c->s);
}

static void
t_consumer(void *p)
{
    struct sem_ctx *c = p;
    u32 i;

    for (i = 0; i < c->n; i++) {
        OPS->sem_down(c->s);
        H_ADD(&c->total, 1);
    }
}

static void
test_sem(void)
{
    lkl_thread_t t[8];
    int i;

    sc.s = OPS->sem_alloc(1);
    CHECK(sc.s != NULL);
    OPS->sem_down(sc.s);
    OPS->sem_up(sc.s);
    OPS->sem_down(sc.s);
    OPS->sem_free(sc.s);
    CHECK(OPS->sem_alloc(-1) == NULL);

    sc.s = OPS->sem_alloc(0);
    sc.n = 2000;
    sc.total = 0;
    for (i = 0; i < 4; i++)
        t[i] = OPS->thread_create(t_consumer, &sc);
    for (i = 4; i < 8; i++)
        t[i] = OPS->thread_create(t_producer, &sc);
    for (i = 0; i < 8; i++) {
        CHECK(t[i] != 0);
        if (t[i] != 0)
            CHECK(OPS->thread_join(t[i]) == 0);
    }
    CHECK(sc.total == 4 * 2000);
    OPS->sem_free(sc.s);
    wait_idle();
}

struct mx_ctx {
    struct lkl_mutex *m;
    u32 counter;
};
static struct mx_ctx mc;

static void
t_mutex(void *p)
{
    struct mx_ctx *c = p;
    int i;

    for (i = 0; i < 5000; i++) {
        OPS->mutex_lock(c->m);
        c->counter++;                       /* plain increment: only the mutex protects it */
        OPS->mutex_unlock(c->m);
    }
}

static void
test_mutex(void)
{
    lkl_thread_t t[4];
    int i;

    mc.m = OPS->mutex_alloc(0);
    mc.counter = 0;
    CHECK(mc.m != NULL);
    for (i = 0; i < 4; i++)
        t[i] = OPS->thread_create(t_mutex, &mc);
    for (i = 0; i < 4; i++)
        if (t[i] != 0)
            CHECK(OPS->thread_join(t[i]) == 0);
    CHECK(mc.counter == 4 * 5000);
    OPS->mutex_free(mc.m);

    mc.m = OPS->mutex_alloc(1);
    OPS->mutex_lock(mc.m);
    OPS->mutex_lock(mc.m);
    OPS->mutex_unlock(mc.m);
    OPS->mutex_unlock(mc.m);
    OPS->mutex_free(mc.m);
    wait_idle();
}

/* ---- threads / tls --------------------------------------------------------- */

struct th_ctx {
    lkl_thread_t self;
    int stack_ok;
    int after_exit;
};
static struct th_ctx tc;
static void *th_td_seen;

static void
t_self(void *p)
{
    struct th_ctx *c = p;
    unsigned long sz = 0;
    char *base;
    char here;

    c->self = OPS->thread_self();
    th_td_seen = host_curthread();
    base = OPS->thread_stack(&sz);
    c->stack_ok = base != NULL && &here >= base && &here < base + sz;
    st_kstack_bytes = sz;
}

static void
t_exit(void *p)
{
    struct th_ctx *c = p;

    OPS->thread_exit();
    c->after_exit = 1;
}

static void
test_threads(void)
{
    lkl_thread_t t;

    t = OPS->thread_create(t_self, &tc);
    CHECK(t != 0);
    CHECK(OPS->thread_join(t) == 0);
    CHECK(tc.self == t);                           /* thread_self() == handle from create */
    CHECK((void *)(unsigned long)t == th_td_seen);
#ifndef LKL_HOST_TEST                              /* the user-space mock has no real kernel stack */
    CHECK(tc.stack_ok);                            /* td_kstack/td_kstack_pages offsets are right */
    CHECK(st_kstack_bytes == (u64)LKL_HOST_KTHREAD_PAGES * LKL_HOST_KSTACK_UNIT);
#endif
    CHECK(OPS->thread_join(t) == -1);              /* gone */

    t = OPS->thread_create(t_exit, &tc);
    CHECK(OPS->thread_join(t) == 0);
    CHECK(tc.after_exit == 0);
    CHECK(OPS->thread_self() == (lkl_thread_t)(unsigned long)host_curthread());
    wait_idle();
}

static void
memset_pattern_top(unsigned char *p, unsigned long size)
{
    unsigned long i;

    for (i = size - 3000; i < size; i++)         /* 'use' the top 3000 bytes of a painted stack */
        p[i] = 0;
}

static u32 dtor_calls;
static void tls_dtor(void *v) { (void)v; H_ADD(&dtor_calls, 1); }
static struct lkl_tls_key *tls_k;
static u32 tls_ok;
static void
t_tls(void *p)
{
    CHECK(OPS->tls_get(tls_k) == NULL);
    CHECK(OPS->tls_set(tls_k, p) == 0);
    ms_sleep(3);
    if (OPS->tls_get(tls_k) == p)
        H_ADD(&tls_ok, 1);
}

static void
test_tls(void)
{
    lkl_thread_t t[3];
    int i;

    tls_k = OPS->tls_alloc(tls_dtor);
    CHECK(tls_k != NULL);
    for (i = 0; i < 3; i++)
        t[i] = OPS->thread_create(t_tls, (void *)(unsigned long)(0x100 + i));
    for (i = 0; i < 3; i++)
        if (t[i] != 0)
            CHECK(OPS->thread_join(t[i]) == 0);
    CHECK(tls_ok == 3);
    CHECK(dtor_calls == 3);
    CHECK(OPS->tls_get(tls_k) == NULL);
    OPS->tls_free(tls_k);
    wait_idle();
}

/* ---- timers --------------------------------------------------------------- */

static struct lkl_sem *tm_sem;
static void *tm_td;
static u32 tm_count;
static void tm_fn(void) { tm_td = host_curthread(); H_ADD(&tm_count, 1); OPS->sem_up(tm_sem); }

static void
test_timers(void)
{
    void *t;
    u64 t0, t1;
    struct lkl_host_stats s;

    tm_sem = OPS->sem_alloc(0);
    t = OPS->timer_alloc(tm_fn);
    CHECK(t != NULL);
    t0 = OPS->time();
    CHECK(OPS->timer_set_oneshot(t, 20 * 1000000ul) == 0);
    lkl_host_stats(&s);
    CHECK(s.ncallout == 1);
    OPS->sem_down(tm_sem);                       /* returns when lkl-irq ran the timer fn */
    t1 = OPS->time();
    CHECK(t1 - t0 >= 20 * 1000000ull && t1 - t0 < 2000ull * 1000000ull);
    CHECK(tm_td == lkl_host_anchor_td());        /* ran on the lkl-irq kthread */
    lkl_host_stats(&s);
    CHECK(s.ncallout == 0);

    CHECK(OPS->timer_set_oneshot(t, 30 * 1000000ul) == 0);
    CHECK(OPS->timer_set_oneshot(t, 0) == 0);    /* cancel */
    ms_sleep(80);
    CHECK(tm_count == 1);
    CHECK(OPS->timer_set_oneshot(t, 3000ull * 1000000ul) == 0);
    CHECK(OPS->timer_set_oneshot(t, 10 * 1000000ul) == 0);   /* re-arm supersedes */
    OPS->sem_down(tm_sem);
    CHECK(tm_count == 2);
    OPS->timer_free(t);

    /* armed timers left behind are cancelled and freed by fini */
    t = OPS->timer_alloc(tm_fn);
    CHECK(OPS->timer_set_oneshot(t, 60000ull * 1000000ul) == 0);   /* 60 s */
    OPS->sem_free(tm_sem);
    tm_sem = NULL;
}

/* ---- memory ----------------------------------------------------------------- */

static void
test_mem(void)
{
    const unsigned long size = 4ul << 20;
    unsigned char *base, *alias;
    unsigned long i;
    struct lkl_host_stats s;

    OPS->shmem_init(size);
    CHECK(lkl_ram_nframes == size / 4096 && lkl_ram_frame != NULL);
    for (i = 0; lkl_ram_frame != NULL && i < lkl_ram_nframes; i += 4) {
        u64 pa0 = lkl_ram_frame[i].pa;

        if (st_fail > 20)
            break;
        if (lkl_host_ram_group_single(i / 4)) {  /* four independent 4 KiB pages (fragmented memory): only per-frame validity */
            CHECK((pa0 & 4095) == 0 && lkl_ram_frame[i + 1].pa != pa0 && lkl_ram_frame[i + 3].page != lkl_ram_frame[i].page);
            continue;
        }
        CHECK((pa0 & 16383) == 0);               /* 16 KiB aligned block */
        CHECK(lkl_ram_frame[i + 1].pa == pa0 + 4096 && lkl_ram_frame[i + 2].pa == pa0 + 8192 &&
              lkl_ram_frame[i + 3].pa == pa0 + 12288);
    }
    base = OPS->shmem_mmap((void *)0x50000000, 0, size, LKL_PROT_READ | LKL_PROT_WRITE);
    CHECK(base != NULL && ((unsigned long)base & 4095) == 0);
    if (base == NULL)
        return;
    CHECK(lkl_host_ram_base() == (unsigned long)base && lkl_host_ram_size() == size);
    for (i = 0; i < size; i += 4096)
        if (base[i] != 0 || base[i + 4095] != 0) {   /* blocks arrive zeroed */
            CHECK(0);
            break;
        }
    /* LKL free_mem() hands the RAM base to mem_free(): it must be ignored (RAM goes at lkl_host_mem_release) */
    OPS->mem_free(base);
    CHECK(lkl_host_ram_base() == (unsigned long)base && base[17] == 0);
    for (i = 0; i < size / 4096; i++)
        base[i * 4096 + 17] = (unsigned char)(i * 7 + 1);
    alias = base + size + (8ul << 20) + 0x20000;     /* inside the vmalloc window */
    CHECK(OPS->shmem_mmap(alias, 5 * 4096, 2 * 4096, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)alias);
    CHECK(alias[17] == (unsigned char)(5 * 7 + 1) && alias[4096 + 17] == (unsigned char)(6 * 7 + 1));
    alias[100] = 0x6b;
    CHECK(base[5 * 4096 + 100] == 0x6b);             /* same physical frame */
    CHECK(OPS->shmem_mmap(base + 0x80000, 0, 4096, LKL_PROT_READ) == NULL);   /* inside RAM */
    CHECK(OPS->munmap(alias, 2 * 4096) == 0);
    lkl_host_stats(&s);
    CHECK(s.ram_wired_bytes == size);
    CHECK(OPS->shmem_mmap(alias, 0, 4096, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)alias);   /* left mapped on purpose */
    lkl_host_mem_release();
    CHECK(lkl_ram_frame == NULL && lkl_ram_nframes == 0);
    lkl_host_stats(&s);
    CHECK(s.ram_wired_bytes == 0);

    OPS->shmem_init(size);                            /* a second boot after RESET works */
    base = OPS->shmem_mmap((void *)0x50000000, 0, size, LKL_PROT_READ | LKL_PROT_WRITE);
    CHECK(base != NULL);
    if (base != NULL)
        CHECK(base[17] == 0 && base[size - 1] == 0);  /* fresh zeroed frames, not the old pattern */
    lkl_host_mem_release();

    /* A BOOT-sized RAM must work too: 512 MiB = 32768 16 KiB blocks plus the 4 GiB vmalloc window (lklctl default is 256 MiB). */
    {
        const unsigned long big = 512ul << 20;
        unsigned char *b;

        OPS->shmem_init(big);
        b = OPS->shmem_mmap((void *)0x50000000, 0, big, LKL_PROT_READ | LKL_PROT_WRITE);
        CHECK(b != NULL);
        if (b != NULL) {
            b[0] = 1;
            b[big - 1] = 2;
            b[big / 2] = 3;
            CHECK(b[0] == 1 && b[big - 1] == 2 && b[big / 2] == 3);
            CHECK(lkl_ram_nframes == big / 4096);
        }
        lkl_host_mem_release();
    }
    {
        void *p = OPS->mem_alloc(256);

        CHECK(p != NULL);
        OPS->mem_free(p);
    }
}

/* ---- misc ------------------------------------------------------------------- */

static struct lkl_jmp_buf st_jb;
static int st_jb_stage;
static void jb_inner(void) { st_jb_stage = 2; OPS->jmp_buf_longjmp(&st_jb, 1); st_jb_stage = 99; }
static void jb_f(void) { st_jb_stage = 1; jb_inner(); }
static char st_buf[256];

static void
test_misc(void)
{
    lkl_u64 cur;
    lkl_u32 n, lost = 0;
    int i;

    OPS->jmp_buf_set(&st_jb, jb_f);
    CHECK(st_jb_stage == 2);

    for (i = 0; i < 64; i++)
        st_buf[i] = (char)i;
    OPS->memmove(st_buf + 4, st_buf, 32);
    CHECK(st_buf[4] == 0 && st_buf[35] == 31 && st_buf[3] == 3);
    OPS->memset(st_buf + 8, 0x5a, 8);
    CHECK(st_buf[8] == 0x5a && st_buf[15] == 0x5a && st_buf[16] != 0x5a);

    {
        u64 a = OPS->time(), b;

        ms_sleep(5);
        b = OPS->time();
        CHECK(b - a >= 4000000ull);
    }

    cur = log_head();
    lkl_printf("hostops selftest %d %s", 7, "ring");
    {
        const char *needle = "hostops selftest 7 ring";
        u32 j, k, found = 0, tries;

        n = 0;
        /* A reader stops at a slot whose producer is between reserve and publish (another thread logging at this moment, descheduled under load): the line is
         * there on the next read, so read again (bounded) instead of failing on one early stop. */
        for (tries = 0; tries < 1000 && !found; tries++) {
            n += lkl_host_log_read(&cur, st_buf + n, sizeof(st_buf) - 1 - n, &lost);
            st_buf[n] = 0;
            for (j = 0; j + 23 <= n && !found; j++) {
                for (k = 0; k < 23 && st_buf[j + k] == needle[k]; k++)
                    ;
                found = k == 23;
            }
            if (!found)
                ms_sleep(2);
        }
        CHECK(found);
    }
}

/* ---- task stacks -------------------------------------------------------------- */

static u32 st_given;
static void st_stack_put(struct lkl_task_stack *s) { (void)s; H_ADD(&st_given, 1); }

static void
test_task_stack(void)
{
    struct lkl_task_stack a = { 0, LKL_TASK_STACK_SIZE, st_stack_put, NULL };
    unsigned long total = 0, hw;
    lkl_thread_t t;

    a.base = (unsigned long)OPS->mem_alloc(a.size);  /* Linux is not up: what it would allocate */
    CHECK(a.base != 0);
    if (a.base == 0)
        return;
    H_STORE(&st_given, 0);
    lkl_host_stack_take(&a);
    CHECK(host_stack_busy());
    lkl_host_stack_paint((void *)a.base, a.size);
    memset_pattern_top((unsigned char *)a.base, a.size);
    lkl_host_stack_note(&a);
    hw = lkl_host_task_stack_high_water(&total);
#ifndef LKL_HOST_TEST
    CHECK(hw >= 3000 && hw <= 3000 + 4096 && total == a.size);
#else
    (void)hw;
#endif
    lkl_host_stack_free(&a);
    CHECK(H_LOAD(&st_given) == 1 && !host_stack_busy());

    t = OPS->thread_create_on(t_self, &tc, &a);
    CHECK(t != 0);
    CHECK(OPS->thread_join(t) == 0);
#ifndef LKL_HOST_TEST
    CHECK(tc.stack_ok && st_kstack_bytes == a.size);
#endif
    CHECK(H_LOAD(&st_given) == 2 && !host_stack_busy());
    wait_idle();
    OPS->mem_free((void *)a.base);
}

/* ---- DEAD -------------------------------------------------------------------- */

static struct lkl_sem *dd_sem, *dd_go;
static struct lkl_mutex *dd_mtx;
static u32 dd_after, dd_started, dd_abandoned;

static void t_dead_sem(void *p) { (void)p; H_ADD(&dd_started, 1); OPS->sem_down(dd_sem); H_ADD(&dd_after, 1); }
static void t_dead_mtx(void *p) { (void)p; H_ADD(&dd_started, 1); OPS->mutex_lock(dd_mtx); H_ADD(&dd_after, 1); }
static void t_dead_trigger(void *p)
{
    (void)p;
    OPS->sem_down(dd_go);
    lkl_host_dead(LKL_HOST_DEAD_FAULT);
    H_ADD(&dd_after, 1);
}
static void entry_wait(void *p)
{
    (void)p;
    OPS->sem_up(dd_go);                       /* releases the trigger thread */
    OPS->sem_down(dd_sem);                    /* blocks until DEAD wakes and unwinds us */
    H_ADD(&dd_after, 1);
}
static void entry_bug(void *p) { (void)p; lkl_bug("selftest %d", 7); H_ADD(&dd_after, 1); }
static int pred_started(void *p) { (void)p; return H_LOAD(&dd_started) >= 2; }

static void
test_dead(void)
{
    struct lkl_host_entry e;
    struct lkl_host_stats s;
    lkl_u64 cur;
    lkl_u32 n, lost;
    lkl_thread_t k1, k2, k3;

    cur = log_head();
    dd_sem = OPS->sem_alloc(0);
    dd_go = OPS->sem_alloc(0);
    dd_mtx = OPS->mutex_alloc(0);
    OPS->mutex_lock(dd_mtx);
    k1 = OPS->thread_create(t_dead_sem, NULL);
    k2 = OPS->thread_create(t_dead_mtx, NULL);
    k3 = OPS->thread_create(t_dead_trigger, NULL);
    CHECK(k1 && k2 && k3);
    CHECK(kwait(pred_started, NULL, 2000));
    ms_sleep(20);
    CHECK(lkl_host_entry_run(&e, entry_wait, NULL) == LKL_HOST_ENTRY_DEAD);
    CHECK(lkl_host_is_dead() && lkl_host_dead_reason() == LKL_HOST_DEAD_FAULT);
    CHECK(dd_after == 0);                     /* nothing returned into LKL code */
    wait_idle();                              /* all three kthreads unwound and exited */
    lkl_host_stats(&s);
    CHECK(s.nparked == 0);
    lkl_host_dead_clear();
    CHECK(!lkl_host_is_dead());

    CHECK(lkl_host_entry_run(&e, entry_bug, NULL) == LKL_HOST_ENTRY_DEAD);
    CHECK(lkl_host_dead_reason() == LKL_HOST_DEAD_BUG);
    CHECK(dd_after == 0);
    {
        static char big[2048];
        static const char needle[] = "lkl_bug: selftest 7";
        u32 j, k, got, found = 0;

        n = 0;
        while ((got = lkl_host_log_read(&cur, big + n, sizeof(big) - 1 - n, &lost)) != 0)
            n += got;
        big[n] = 0;
        for (j = 0; j + sizeof(needle) - 1 <= n && !found; j++) {
            for (k = 0; k < sizeof(needle) - 1 && big[j + k] == needle[k]; k++)
                ;
            found = k == sizeof(needle) - 1;
        }
        CHECK(found);
    }
    lkl_host_dead_clear();
    /* dd_sem, dd_go and dd_mtx are deliberately NOT freed: after DEAD, Linux abandons its sems/mutexes
     * (longjmp, no cleanup); fini must reclaim them (checked at the end of lkl_host_selftest). */
    dd_abandoned = 3;
}

/* ---- driver -------------------------------------------------------------------- */

int
lkl_host_selftest(struct lkl_ctl_test_hostops_args *a)
{
    struct lkl_host_cfg cfg = { .kthread_pages = 0 };
    u64 t0;
    int err;

    if (a->size < sizeof(*a))
        return LKL_EINVAL;
    st_checks = st_fail = st_first = st_phase = 0;
    dd_abandoned = 0;
    st_kstack_bytes = 0;
    st_phase = 1;
#ifndef LKL_HOST_TEST
    cfg.flags = LKL_HOST_CFG_STACK_PAINT;             /* the mock's fake kernel stack must not be painted */
#endif
    err = lkl_host_init(&lkl_core_imports, &lkl_core_kabi, &cfg);
    a->init_err = (lkl_u32)err;
    if (err != 0)
        goto out;
    t0 = OPS->time();
    /* phase mask (bit n = phase n): bisecting aid, default all */
#ifndef LKL_HOSTTEST_PHASE_MASK
#define LKL_HOSTTEST_PHASE_MASK 0xffffu
#endif
#define PH(n, call) do { st_phase = (n); if (LKL_HOSTTEST_PHASE_MASK & (1u << (n))) call; } while (0)
    PH(2, test_sem());
    PH(3, test_mutex());
    PH(4, test_threads());
    PH(5, test_tls());
    PH(6, test_timers());
    PH(7, test_mem());
    PH(8, test_misc());
    PH(11, test_task_stack());
    if (!(a->flags & LKL_HOSTTEST_F_NO_DEAD) && (LKL_HOSTTEST_PHASE_MASK & (1u << 9))) {
        st_phase = 9;
        test_dead();
    }
    st_phase = 10;
    a->elapsed_ns = OPS->time() - t0;
    {
        unsigned long total = 0;

        a->stack_high_water = lkl_host_stack_high_water(&total);
#ifndef LKL_HOST_TEST
        CHECK(a->stack_high_water > 0 && a->stack_high_water < total);
#endif
    }
    lkl_host_thread_forget();
    if (!(a->flags & LKL_HOSTTEST_F_KEEP)) {
        err = lkl_host_fini();
        a->fini_err = (lkl_u32)err;
        CHECK(err == 0);
        {
            struct lkl_host_stats rs;

            lkl_host_stats(&rs);
            CHECK(rs.reclaimed == dd_abandoned && rs.nobject == 0);   /* exactly the abandoned objects came back */
        }
    }
out:
    a->checks = st_checks;
    a->failures = st_fail;
    a->first_fail_line = st_first;
    a->phase = st_phase;
    a->kthread_stack_bytes = st_kstack_bytes;
    return 0;
}

#endif /* LKL_CORE_TEST */
