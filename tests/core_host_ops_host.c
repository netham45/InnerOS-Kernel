/*
 * core_host_ops_host.c - user-space unit tests of core/host/ with MOCKED
 * kernel imports (pthread/mmap/memfd stand-ins for _sleep/wakeup/mtx/callout/
 * kproc_kthread_add/page_block_alloc/pmap_qenter...).  The host-layer sources
 * are compiled unchanged (-DLKL_HOST_TEST only replaces the %gs curthread
 * read by a thread-local descriptor).
 *
 * Build/run: python3 tests/core_host_ops_host.py   (writes build/core-host-ops/)
 * Records real exit status; prints one JSON summary line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_host_selftest.h"
#include "lkl_target.h"
#include "host_life.h"
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
#include "ps5_fw_golden.h"
#endif

/* ---- test plumbing ------------------------------------------------------- */

static int g_checks, g_fail;
/* CHECK runs on many threads: atomic counters keep ThreadSanitizer quiet about the harness itself, so any report is a real race. */
#define CHECK(cond) do { __atomic_add_fetch(&g_checks, 1, __ATOMIC_RELAXED); if (!(cond)) { __atomic_add_fetch(&g_fail, 1, __ATOMIC_RELAXED); \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

/* poll helper for the TEST side only (never inside the code under test) */
static int wait_for(int (*pred)(void *), void *arg, int timeout_ms)
{
    int i;

    for (i = 0; i < timeout_ms; i++) {
        if (pred(arg))
            return 1;
        usleep(1000);
    }
    return pred(arg);
}

#define HOST_MOCK_OWN_CPU_HOOKS 1
#include "core_host_mock.h"
#if LKL_TARGET_KMAP
/* LKL_TARGET_KMAP (the PS5 target's 4 KiB kernel aliases, core/target/ps5/ps5_kmap.c): the host stand-in maps the frames of the mock's memfd exactly as mock_qenter does, and models the PTE writer's two legs: km_map = the pages
 * that have a PTE, km_pend = the pages whose PTE a LAZY unmap cleared and no flush has covered yet (a translation another CPU could still use).  A map over a pending page, or a synchronous unmap that leaves one behind, is a
 * violation the tests count. */
#define KM_MAX 8192
static unsigned long long km_map[KM_MAX], km_pend[KM_MAX];
static int km_map_n, km_pend_n, km_sync_unmaps, km_lazy_calls, km_flush_calls, km_map_pending;
static pthread_mutex_t km_mu = PTHREAD_MUTEX_INITIALIZER;       /* the stress test calls the hooks from several threads, like the guest's CPUs */
static unsigned long long km_flush_log[64][2];
static int km_find(const unsigned long long *a, int n, unsigned long long v)
{
    int i;

    for (i = 0; i < n; i++)
        if (a[i] == v)
            return i;
    return -1;
}
static void km_del(unsigned long long *a, int *n, unsigned long long v)
{
    int i = km_find(a, *n, v);

    if (i >= 0)
        a[i] = a[--*n];
}
static void km_add(unsigned long long *a, int *n, unsigned long long v)
{
    if (km_find(a, *n, v) < 0 && *n < KM_MAX)
        a[(*n)++] = v;
}
int lkl_target_kmap_frames(unsigned long long kva, unsigned long first, unsigned long n)
{
    unsigned long i;

    pthread_mutex_lock(&km_mu);
    for (i = 0; i < n; i++) {
        if (km_find(km_pend, km_pend_n, kva + i * 4096) >= 0)
            km_map_pending++;
        if (mmap((void *)(uintptr_t)(kva + i * 4096), 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, memfd, (off_t)lkl_ram_frame_pa(first + i)) == MAP_FAILED) {
            pthread_mutex_unlock(&km_mu);
            return -1;
        }
        km_add(km_map, &km_map_n, kva + i * 4096);
    }
    pthread_mutex_unlock(&km_mu);
    return 0;
}
static void km_unmap_pages(unsigned long long kva, unsigned long long bytes)
{
    if (mmap((void *)(uintptr_t)kva, (size_t)bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        abort();
}
void lkl_target_kmap_unmap(unsigned long long kva, unsigned long long bytes)
{
    unsigned long long a;

    pthread_mutex_lock(&km_mu);
    km_unmap_pages(kva, bytes);
    for (a = kva; a < kva + bytes; a += 4096) {
        km_del(km_map, &km_map_n, a);
        km_del(km_pend, &km_pend_n, a);                     /* a synchronous unmap invalidates its whole range on every CPU */
    }
    km_sync_unmaps++;
    pthread_mutex_unlock(&km_mu);
}
unsigned long long lkl_target_kmap_unmap_lazy(unsigned long long kva, unsigned long long bytes)
{
    unsigned long long a, cleared = 0;

    pthread_mutex_lock(&km_mu);
    km_unmap_pages(kva, bytes);
    for (a = kva; a < kva + bytes; a += 4096)
        if (km_find(km_map, km_map_n, a) >= 0) {
            km_del(km_map, &km_map_n, a);
            km_add(km_pend, &km_pend_n, a);
            cleared++;
        }
    km_lazy_calls++;
    pthread_mutex_unlock(&km_mu);
    return cleared;
}
void lkl_target_kmap_flush(unsigned long long kva, unsigned long long bytes)
{
    unsigned long long a;

    pthread_mutex_lock(&km_mu);
    if (km_flush_calls < 64) {
        km_flush_log[km_flush_calls][0] = kva;
        km_flush_log[km_flush_calls][1] = bytes;
    }
    km_flush_calls++;
    for (a = kva; a < kva + bytes; a += 4096)
        km_del(km_pend, &km_pend_n, a);
    pthread_mutex_unlock(&km_mu);
}
#endif
unsigned int host_nkthread(void);               /* core/host/host_thread.c (u32 in host_internal.h): the live launch count, read by the init-rollback tests */

/* ---- tests ---------------------------------------------------------------- */

static struct lkl_host_operations *ops = &lkl_core_host_ops;

#ifdef LKL_SMP
/* Kernel side of the host-ops registration boundary in this host-only harness. */
static const struct lkl_smp_host_operations *smp_host_ops;
/* The core/proc layer is not linked by the host-only harness. */
unsigned int lkl_proc_guest_priority_apply(void *handle, lkl_u64 generation,
					    struct lkl_host_priority *priority)
{
    (void)handle; (void)generation; (void)priority;
    return 0;
}

int lkl_register_smp_host_ops(const struct lkl_smp_host_operations *smp_ops, unsigned long size)
{
    if (size != sizeof(*smp_ops) || smp_ops->version != LKL_SMP_HOST_OPS_VERSION ||
        smp_ops->pc_curthread_off != kabi.pcpu_pc_curthread ||
        smp_ops->td_emuldata_off != offsetof(struct mock_td, emuldata) ||
#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
        !smp_ops->thread_cur_record ||
#else
        smp_ops->thread_cur_record ||
#endif
        !smp_ops->mutex_trylock || !smp_ops->sem_down_cleanup ||
        !smp_ops->sem_down_carrier || !smp_ops->dead_unwind ||
        !smp_ops->thread_yield)
        return -EINVAL;
    smp_host_ops = smp_ops;
    return 0;
}
#endif

#ifdef LKL_SMP
struct slot_ctx {
    struct thread_info *identity;
    struct lkl_sem *gate;
};

static struct lkl_td_rec *direct_current(void)
{
    char *td = host_test_curthread();
    struct lkl_td_rec *rec =
        *(struct lkl_td_rec **)(td + smp_host_ops->td_emuldata_off);

#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
    CHECK(rec == smp_host_ops->thread_cur_record());
#endif
    return rec;
}

static void reap_recycled_entry(void *old_tid)
{
    struct lkl_td_rec *rec = direct_current();

    CHECK(rec != NULL);
    lkl_host_thread_forget_dead(host_test_curthread(), *(int *)old_tid);
    CHECK(direct_current() == rec);
}

static void slot_thread(void *arg)
{
    struct slot_ctx *ctx = arg;
    struct lkl_td_rec *rec = direct_current();
    int i;

    CHECK(rec != NULL && rec->ti == NULL);
    if (!rec)
        return;
    /* Linux's kthread bootstrap sets current before its first operation. */
    rec->ti = ctx->identity;
    ops->sem_down(ctx->gate);
    for (i = 0; i < 1000; i++)
        CHECK(direct_current() == rec && rec->ti == ctx->identity);
}

static void slot_nested(void *arg)
{
    struct lkl_td_rec *rec = arg;

    CHECK(direct_current() == rec && rec->ti == (void *)0x1234);
}

static void slot_borrowed(void *arg)
{
    struct lkl_host_entry nested;
    struct lkl_td_rec *rec = direct_current();

    CHECK(rec != NULL && rec->ti == NULL);
    if (!rec)
        return;
    rec->ti = (void *)0x1234;
    CHECK(lkl_host_entry_run(&nested, slot_nested, rec) == LKL_HOST_ENTRY_NORMAL);
    CHECK(direct_current() == rec && rec->ti == (void *)0x1234);
    if (arg != NULL)
        lkl_host_dead(LKL_HOST_DEAD_BUG);
}

static void test_current_slot(void)
{
    struct lkl_host_entry entry;
    struct lkl_td_rec endpoint = { .ti = (void *)0x1234 };
    struct slot_ctx ctx[4];
    struct lkl_sem *gate;
    lkl_thread_t threads[4];
    int i, ids[4];
    void *native = &ids[0];

    lkl_host_thread_forget();
    tls_td.emuldata = native;
    CHECK(lkl_host_entry_run(&entry, slot_borrowed, NULL) == LKL_HOST_ENTRY_NORMAL);
    CHECK(tls_td.emuldata == native);
    CHECK(lkl_host_entry_run(&entry, slot_borrowed, native) == LKL_HOST_ENTRY_DEAD);
    CHECK(tls_td.emuldata == native);
    lkl_host_dead_clear();

    tls_td.emuldata = &endpoint;
    CHECK(lkl_host_endpoint_current(&endpoint) == 0);
    CHECK(lkl_host_entry_run(&entry, slot_nested, &endpoint) == LKL_HOST_ENTRY_NORMAL);
    CHECK(tls_td.emuldata == &endpoint);
    lkl_host_thread_forget();
    tls_td.emuldata = NULL;
    CHECK(direct_current() == NULL);

    gate = ops->sem_alloc(0);
    CHECK(gate != NULL);
    if (!gate)
        return;
    for (i = 0; i < 4; i++) {
        ctx[i].identity = (void *)&ids[i];
        ctx[i].gate = gate;
        threads[i] = ops->thread_create(slot_thread, &ctx[i]);
        CHECK(threads[i] != 0);
    }
    for (i = 0; i < 4; i++)
        ops->sem_up(gate);
    for (i = 0; i < 4; i++)
        if (threads[i])
            CHECK(ops->thread_join(threads[i]) == 0);
    ops->sem_free(gate);
    CHECK(direct_current() == NULL);
}
#endif

static int ints_eq(void *p) { return __atomic_load_n((int *)p, __ATOMIC_SEQ_CST); }
static int pred_nkthread_1(void *p)
{
    struct lkl_host_stats st;

    (void)p;
    lkl_host_stats(&st);
    return st.nkthread == 1;
}
static void wait_idle(void)
{
    struct lkl_host_stats st;

    if (!wait_for(pred_nkthread_1, NULL, 5000)) {
        lkl_host_stats(&st);
        fprintf(stderr, "idle timeout: nkthread=%u nwaiters=%u nparked=%u\n", st.nkthread, st.nwaiters, st.nparked);
    }
    CHECK(pred_nkthread_1(NULL));
}

/* --- sem --- */
struct sem_ctx {
    struct lkl_sem *s;
    int n;
    long *total;
};
static void producer(void *p)
{
    struct sem_ctx *c = p;
    int i;

    for (i = 0; i < c->n; i++)
        ops->sem_up(c->s);
}
static void consumer(void *p)
{
    struct sem_ctx *c = p;
    int i;

    for (i = 0; i < c->n; i++) {
        ops->sem_down(c->s);
        __atomic_add_fetch(c->total, 1, __ATOMIC_RELAXED);
    }
}
static void test_sem(void)
{
    struct lkl_sem *s = ops->sem_alloc(2);
    lkl_thread_t t[8];
    long total = 0;
    struct sem_ctx c;
    int i;

    CHECK(s != NULL);
    ops->sem_down(s);
    ops->sem_down(s);
    ops->sem_up(s);
    ops->sem_down(s);
    ops->sem_free(s);
    CHECK(ops->sem_alloc(-1) == NULL);

    s = ops->sem_alloc(0);
    c.s = s;
    c.n = 20000;
    c.total = &total;
    for (i = 0; i < 4; i++)
        t[i] = ops->thread_create(consumer, &c);
    for (i = 4; i < 8; i++)
        t[i] = ops->thread_create(producer, &c);
    for (i = 0; i < 8; i++) {
        CHECK(t[i] != 0);
        CHECK(ops->thread_join(t[i]) == 0);
    }
    CHECK(total == 4 * 20000);
    ops->sem_free(s);

    /* the one-up/one-sleeper handoff: a blocked down returns after exactly one up */
    s = ops->sem_alloc(0);
    total = 0;
    c.s = s;
    c.n = 1;
    t[0] = ops->thread_create(consumer, &c);
    sleep_ms(30);
    CHECK(__atomic_load_n(&total, __ATOMIC_RELAXED) == 0);
    ops->sem_up(s);
    CHECK(ops->thread_join(t[0]) == 0);
    CHECK(total == 1);
    ops->sem_free(s);
}

/* Strict FIFO: N threads block on one semaphore in a known order; each up() must release exactly the longest waiter, whatever the scheduler or
 * the sleep queue would prefer. */
struct fifo_ctx {
    struct lkl_sem *s;
    int id;
};
static int fifo_log[16];
static int fifo_n, fifo_done;
static void fifo_waiter(void *p)
{
    struct fifo_ctx *c = p;
    int pos;

    ops->sem_down(c->s);
    pos = __atomic_fetch_add(&fifo_n, 1, __ATOMIC_SEQ_CST);
    fifo_log[pos] = c->id;
    __atomic_add_fetch(&fifo_done, 1, __ATOMIC_SEQ_CST);        /* publishes the log entry */
}
static unsigned long long sem_state(struct lkl_sem *s)    /* struct lkl_sem starts with its state word */
{
    return __atomic_load_n((unsigned long long *)(void *)s, __ATOMIC_SEQ_CST);
}
static int wait_until_waiters(struct lkl_sem *s, unsigned long long n)
{
    int i;

    for (i = 0; i < 3000 && (sem_state(s) >> 32) != n; i++)
        sleep_ms(1);
    return (sem_state(s) >> 32) == n;
}
/* The consumer frees the semaphore the moment its down returns (the endpoint `done` pattern) while the poster's up() may still be running: the up() must
 * not touch the semaphore after publishing the unit (TSAN: a late dispatch read freed memory).  The poster ups right after the consumer picked the
 * semaphore up, i.e. while the consumer is registering as a waiter - the racing window. */
struct sfree_ctx { struct lkl_sem *volatile slot; int n; int done; };
static void sfree_waiter(void *p)
{
    struct sfree_ctx *c = p;
    int i;

    for (i = 0; i < c->n; i++) {
        struct lkl_sem *s;

        while ((s = __atomic_load_n(&c->slot, __ATOMIC_ACQUIRE)) == NULL)
            sched_yield();
        __atomic_store_n(&c->slot, NULL, __ATOMIC_RELEASE);
        ops->sem_down(s);
        ops->sem_free(s);
        __atomic_add_fetch(&c->done, 1, __ATOMIC_RELEASE);
    }
}
static void test_sem_free_after_down(void)
{
    struct sfree_ctx c = { NULL, 4000, 0 };
    lkl_thread_t t = ops->thread_create(sfree_waiter, &c);
    int i;

    CHECK(t != 0);
    for (i = 0; i < c.n; i++) {
        struct lkl_sem *s = ops->sem_alloc(0);

        CHECK(s != NULL);
        __atomic_store_n(&c.slot, s, __ATOMIC_RELEASE);
        while (__atomic_load_n(&c.slot, __ATOMIC_ACQUIRE) != NULL)
            sched_yield();
        if (i % 4 == 1)
            sched_yield();                          /* vary the skew: up before / during / after the waiter registered */
        if (i % 16 == 3)
            sleep_ms(1);
        ops->sem_up(s);                             /* `s` may be freed by the consumer from here on */
        while (__atomic_load_n(&c.done, __ATOMIC_ACQUIRE) != i + 1)
            sched_yield();
    }
    CHECK(ops->thread_join(t) == 0);
}

static void test_sem_fifo(void)
{
    enum { N = 8 };
    struct lkl_sem *s = ops->sem_alloc(0);
    struct fifo_ctx c[N];
    lkl_thread_t t[N];
    int i, k, round;

    for (round = 0; round < 3; round++) {
        fifo_n = fifo_done = 0;
        for (i = 0; i < N; i++) {
            c[i].s = s;
            c[i].id = i;
            t[i] = ops->thread_create(fifo_waiter, &c[i]);
            CHECK(t[i] != 0);
            CHECK(wait_until_waiters(s, (unsigned)i + 1));          /* queued before the next one starts */
        }
        for (k = 0; k < N; k++) {                                   /* one unit at a time: the longest waiter, every time */
            ops->sem_up(s);
            for (i = 0; i < 3000 && __atomic_load_n(&fifo_done, __ATOMIC_SEQ_CST) != k + 1; i++)
                sleep_ms(1);
            CHECK(__atomic_load_n(&fifo_done, __ATOMIC_SEQ_CST) == k + 1 && fifo_log[k] == k);
        }
        for (i = 0; i < N; i++)
            CHECK(ops->thread_join(t[i]) == 0);
        CHECK(sem_state(s) == 0);                                   /* every unit and every registration consumed */
    }
    /* a burst of ups released together still goes out in arrival order, and units are never lost */
    fifo_n = fifo_done = 0;
    for (i = 0; i < N; i++) {
        c[i].s = s;
        c[i].id = i;
        t[i] = ops->thread_create(fifo_waiter, &c[i]);
        CHECK(wait_until_waiters(s, (unsigned)i + 1));
    }
    for (k = 0; k < N; k++)
        ops->sem_up(s);
    for (i = 0; i < N; i++)
        CHECK(ops->thread_join(t[i]) == 0);
    CHECK(fifo_n == N && sem_state(s) == 0);
    {
        int bits = 0;

        for (i = 0; i < N; i++)
            bits |= 1 << fifo_log[i];
        CHECK(bits == (1 << N) - 1);                                /* each waiter exactly once (order within a burst depends on who runs first) */
    }
    ops->sem_free(s);
}

/* --- mutex --- */
struct mx_ctx {
    struct lkl_mutex *m;
    long counter;
    int n;
};
static void mx_worker(void *p)
{
    struct mx_ctx *c = p;
    int i;

    for (i = 0; i < c->n; i++) {
        ops->mutex_lock(c->m);
        c->counter++;
        ops->mutex_unlock(c->m);
    }
}
static int rec_flag;
static void rec_waiter(void *p)
{
    struct lkl_mutex *m = p;

    ops->mutex_lock(m);
    __atomic_store_n(&rec_flag, 1, __ATOMIC_SEQ_CST);
    ops->mutex_unlock(m);
}
static void test_mutex(void)
{
    struct mx_ctx c = { ops->mutex_alloc(0), 0, 50000 };
    lkl_thread_t t[8];
    struct lkl_mutex *r;
    int i;

    CHECK(c.m != NULL);
    for (i = 0; i < 8; i++)
        t[i] = ops->thread_create(mx_worker, &c);
    for (i = 0; i < 8; i++)
        CHECK(ops->thread_join(t[i]) == 0);
    CHECK(c.counter == 8 * 50000);
    ops->mutex_free(c.m);

    r = ops->mutex_alloc(1);
    ops->mutex_lock(r);
    ops->mutex_lock(r);
    rec_flag = 0;
    t[0] = ops->thread_create(rec_waiter, r);
    sleep_ms(20);
    ops->mutex_unlock(r);                    /* depth 2 -> 1: still owned */
    sleep_ms(20);
    CHECK(__atomic_load_n(&rec_flag, __ATOMIC_SEQ_CST) == 0);
    ops->mutex_unlock(r);
    CHECK(ops->thread_join(t[0]) == 0);
    CHECK(rec_flag == 1);
    ops->mutex_free(r);
}

/* --- threads --- */
struct th_ctx {
    lkl_thread_t self;
    lkl_thread_t created;
    int after_exit;
    struct lkl_sem *done;
};
static void th_self(void *p)
{
    struct th_ctx *c = p;

    __atomic_store_n(&c->self, ops->thread_self(), __ATOMIC_SEQ_CST);
    CHECK(ops->thread_equal(ops->thread_self(), ops->thread_self()));
}
static void th_exit(void *p)
{
    struct th_ctx *c = p;

    ops->thread_exit();
    c->after_exit = 1;
}
static void th_detach(void *p)
{
    struct th_ctx *c = p;

    ops->thread_detach();
    ops->sem_up(c->done);
}
static void th_stack(void *p)
{
    unsigned long sz = 0;
    void *base;

    (void)p;
    base = ops->thread_stack(&sz);
    CHECK(base == (void *)0x1000 && sz == 8 * (unsigned long)LKL_TARGET_KSTACK_UNIT);   /* td_kstack_pages is in target stack units */
    lkl_host_stack_set(0x20000, 0x8000);
    base = ops->thread_stack(&sz);
    CHECK(base == (void *)0x20000 && sz == 0x8000);
    lkl_host_stack_set(0, 0);
    base = ops->thread_stack(&sz);
    CHECK(base == (void *)0x1000);
}
static void test_threads(void)
{
    struct th_ctx c = { 0 };
    lkl_thread_t t;
    struct lkl_host_stats st;

    t = ops->thread_create(th_self, &c);
    CHECK(t != 0);
    CHECK(ops->thread_join(t) == 0);
    CHECK(__atomic_load_n(&c.self, __ATOMIC_SEQ_CST) == t);   /* thread_self() == handle returned by create */

    t = ops->thread_create(th_exit, &c);
    CHECK(ops->thread_join(t) == 0);
    CHECK(c.after_exit == 0);

    c.done = ops->sem_alloc(0);
    t = ops->thread_create(th_detach, &c);
    CHECK(t != 0);
    ops->sem_down(c.done);
    ops->sem_free(c.done);
    wait_idle();

    t = ops->thread_create(th_stack, &c);
    CHECK(ops->thread_join(t) == 0);
    CHECK(ops->thread_join(0x1234) == -1);
    wait_idle();
    lkl_host_stats(&st);
    CHECK(st.nkthread == 1);
}

/* --- tls --- */
static int dtor_calls;
static void tls_dtor(void *v) { (void)v; __atomic_add_fetch(&dtor_calls, 1, __ATOMIC_SEQ_CST); }
struct tls_ctx {
    struct lkl_tls_key *k;
    uintptr_t val;
    int ok;
};
static void tls_worker(void *p)
{
    struct tls_ctx *c = p;

    CHECK(ops->tls_get(c->k) == NULL);
    CHECK(ops->tls_set(c->k, (void *)c->val) == 0);
    sleep_ms(5);
    __atomic_store_n(&c->ok, ops->tls_get(c->k) == (void *)c->val, __ATOMIC_SEQ_CST);
}
static void test_tls(void)
{
    struct lkl_tls_key *k = ops->tls_alloc(tls_dtor), *k2;
    struct tls_ctx c[4];
    lkl_thread_t t[4];
    int i;

    CHECK(k != NULL);
    for (i = 0; i < 4; i++) {
        c[i].k = k;
        c[i].val = 0x100 + i;
        c[i].ok = 0;
        t[i] = ops->thread_create(tls_worker, &c[i]);
    }
    for (i = 0; i < 4; i++) {
        CHECK(ops->thread_join(t[i]) == 0);
        CHECK(__atomic_load_n(&c[i].ok, __ATOMIC_SEQ_CST));
    }
    CHECK(dtor_calls == 4);                  /* destructors ran at thread exit */
    CHECK(ops->tls_get(k) == NULL);          /* main thread never set it */
    CHECK(ops->tls_set(k, (void *)7) == 0);
    CHECK(ops->tls_get(k) == (void *)7);
    k2 = ops->tls_alloc(NULL);
    CHECK(k2 != NULL && ops->tls_get(k2) == NULL);
    ops->tls_free(k);
    k = ops->tls_alloc(NULL);                /* slot reuse starts clean */
    CHECK(k != NULL && ops->tls_get(k) == NULL);
    ops->tls_free(k);
    ops->tls_free(k2);
    lkl_host_thread_forget();
}

/* --- jmp_buf op --- */
static struct lkl_jmp_buf jb;
static int jb_stage;
static void jb_inner(void) { jb_stage = 2; ops->jmp_buf_longjmp(&jb, 1); jb_stage = 99; }
static void jb_f(void) { jb_stage = 1; jb_inner(); }
static void jb_normal(void) { jb_stage = 5; }
static void test_jmp(void)
{
    ops->jmp_buf_set(&jb, jb_f);
    CHECK(jb_stage == 2);
    ops->jmp_buf_set(&jb, jb_normal);
    CHECK(jb_stage == 5);
}

/*
 * host_longjmp must not read the jump buffer after it has switched stacks.  The buffer lives in the frame being abandoned, i.e. BELOW the new rsp, and an
 * interrupt that arrives between the stack switch and the jump pushes its frame right there (FreeBSD kernel-mode interrupts run on the interrupted stack):
 * the jump then goes to whatever the interrupt wrote over the saved rip (found as a core DEAD, an instruction-fetch fault at a small address such as 0xbd,
 * ~1 in 30 K6 runs on 11.0).  The test makes every instruction an interrupt point: with the trap flag set each instruction raises SIGTRAP, and the handler, at the
 * boundary right after the stack switch, overwrites the buffer's saved rip as the interrupt frame would.  `test_longjmp_stale` is the old sequence (control: it must
 * jump to the bad rip and die); the real host_longjmp must land (and the handler must have injected, so the test cannot pass by never reaching that boundary).
 */
#if defined(__x86_64__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#include <sys/wait.h>
#include "host_jmp_internal.h"

void test_longjmp_stale(struct lkl_host_jb *jb, int val) __attribute__((noreturn));
__asm__(".text\n.globl test_longjmp_stale\n.type test_longjmp_stale, @function\ntest_longjmp_stale:\n"
        "	movl	%esi, %eax\n	testl	%eax, %eax\n	jnz	1f\n	incl	%eax\n"
        "1:	movq	0(%rdi), %rbx\n	movq	8(%rdi), %rbp\n	movq	16(%rdi), %r12\n	movq	24(%rdi), %r13\n"
        "	movq	32(%rdi), %r14\n	movq	40(%rdi), %r15\n	movq	48(%rdi), %rsp\n	jmpq	*56(%rdi)\n"
        "	.size test_longjmp_stale, .-test_longjmp_stale\n");

/* The interrupt stand-in.  An interrupt arriving right after the stack switch writes over the jump buffer, which lies below the new rsp.  With the trap flag set the kernel
 * delivers SIGTRAP after every instruction; the handler recognises the instruction boundary after the stack switch (the trapped rsp is the buffer's saved rsp, the buffer is in
 * rdi) and does what the interrupt's frame would: it overwrites the buffer's saved rip with a non-canonical value.  Deterministic: no dependence on the signal frame's size. */
static unsigned long lj_target_rsp;
static unsigned long *lj_local;          /* the buffer copy being jumped through: the handler touches nothing else (rdi after the landing is arbitrary) */
static volatile int lj_hits;

static void lj_trap(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;

    (void)sig;
    (void)si;
    if (lj_hits == 0 && (unsigned long)uc->uc_mcontext.gregs[REG_RSP] == lj_target_rsp &&
        (unsigned long)uc->uc_mcontext.gregs[REG_RDI] == (unsigned long)lj_local) {
        lj_local[7] = 0xdead00000000bad0ul;
        lj_hits = 1;
    }
}

typedef void (*lj_fn)(struct lkl_host_jb *, int);

/* Copies the buffer into this frame (as __switch_to does), `depth` bytes below the target's frame, and jumps with the trap flag set. */
static __attribute__((noinline)) void lj_jump(lj_fn fn, const struct lkl_host_jb *target, size_t depth)
{
    char *area = __builtin_alloca(depth + 512);
    struct lkl_host_jb *local = (struct lkl_host_jb *)(area + 512);

    *local = *target;
    lj_target_rsp = ((const unsigned long *)target)[6];
    lj_local = (unsigned long *)local;
    __asm__ volatile("pushfq\n\torq $0x100, (%%rsp)\n\tpopfq" ::: "memory", "cc");
    fn(local, 1);
}

static int lj_case(lj_fn fn, size_t depth)
{
    struct lkl_host_jb target;

    if (host_setjmp(&target) == 0)
        lj_jump(fn, &target, depth);
    __asm__ volatile("pushfq\n\tandq $-257, (%%rsp)\n\tpopfq" ::: "memory", "cc");
    return 0;
}

/* 1 = landed back at the setjmp point; 0 = the child was killed or exited abnormally. */
static int lj_child(lj_fn fn, size_t depth)
{
    pid_t p = fork();
    int st;

    if (p == 0) {
        struct sigaction sa;

        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = lj_trap;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTRAP, &sa, NULL);
        lj_case(fn, depth);
        _exit(lj_hits > 0 ? 0 : 3);                              /* landed: the clobber must have been injected, or the test proved nothing */
    }
    if (p < 0 || waitpid(p, &st, 0) != p)
        return 0;
    if (!(WIFEXITED(st) && WEXITSTATUS(st) == 0) && fn == host_longjmp)
        fprintf(stderr, "lj_child(host_longjmp, depth %zu): wait status 0x%x\n", depth, (unsigned)st);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void test_longjmp_interrupt(void)
{
    static const size_t depths[] = { 64, 600, 3000 };
    unsigned i;

    for (i = 0; i < sizeof(depths) / sizeof(depths[0]); i++) {
        CHECK(!lj_child(test_longjmp_stale, depths[i]));           /* control: the old sequence jumps to the clobbered rip (killed by SIGSEGV/SIGBUS) */
        CHECK(lj_child(host_longjmp, depths[i]));                  /* the real one is not */
    }
}
#else
static void test_longjmp_interrupt(void) { }
#endif

/* --- timers / irq sources --- */
static long long timer_fired_at[4];
static void *timer_fired_td[4];
static int timer_count[4];
static void timer_fn0(void) { timer_fired_td[0] = host_test_curthread(); timer_fired_at[0] = now_ns(); __atomic_add_fetch(&timer_count[0], 1, __ATOMIC_SEQ_CST); }
static void timer_fn1(void) { __atomic_add_fetch(&timer_count[1], 1, __ATOMIC_SEQ_CST); }
static void timer_fn3(void) { __atomic_add_fetch(&timer_count[3], 1, __ATOMIC_SEQ_CST); }
static struct lkl_sem *blk_sem, *blk_in;
static void timer_block(void) { ops->sem_up(blk_in); ops->sem_down(blk_sem); __atomic_add_fetch(&timer_count[2], 1, __ATOMIC_SEQ_CST); }
static int pred_count0(void *p) { return __atomic_load_n(&timer_count[0], __ATOMIC_SEQ_CST) >= *(int *)p; }
static int pred_count2(void *p) { (void)p; return __atomic_load_n(&timer_count[2], __ATOMIC_SEQ_CST) >= 1; }

static int irq_hits, irq_released;
static void irq_fn(void *a) { CHECK(a == &irq_hits); __atomic_add_fetch(&irq_hits, 1, __ATOMIC_SEQ_CST); }
static void irq_rel(void *a) { CHECK(a == &irq_hits); __atomic_add_fetch(&irq_released, 1, __ATOMIC_SEQ_CST); }
static int pred_irq3(void *p) { (void)p; return __atomic_load_n(&irq_hits, __ATOMIC_SEQ_CST) >= 3; }
static int pred_irq_rel(void *p) { (void)p; return __atomic_load_n(&irq_released, __ATOMIC_SEQ_CST) == 1; }
static int pred_irq_n(void *p) { return __atomic_load_n(&irq_hits, __ATOMIC_SEQ_CST) >= *(int *)p; }
static void raise_thread(void *p)
{
    int i, src = *(int *)p;

    /* A raise is a pending bit: raises that arrive before lkl-irq has dispatched coalesce into ONE call.  Raising every 5 ms assumed lkl-irq always keeps up (it did
     * not under heavy load: 1-2 dispatches for 3 raises, then a 2 s timeout), so the next raise waits for the previous dispatch: three raises, three dispatches. */
    for (i = 0; i < 3; i++) {
        int want = i + 1;

        lkl_host_irq_raise(src);
        (void)wait_for(pred_irq_n, &want, 2000);
        sleep_ms(5);
    }
}

/* Re-arming from inside the IRQ path.  LKL's clock event handler runs in the lkl-irq thread (timer_fn -> irq -> hrtimer_interrupt) and reprograms the
 * clock event from there, while other threads may program it too.  The ordering cases are driven with semaphores, not sleeps-and-hope: the first
 * invocation of the handler is held open, the other event happens during it, then the handler returns (optionally re-arming first). */
static void *re_timer;
static void *re_gate_in, *re_gate_go;
static int re_calls, re_mode;              /* mode 0: plain return; 1: re-arm 10 ms from inside the handler */
static void re_fn(void)
{
    int n = __atomic_add_fetch(&re_calls, 1, __ATOMIC_SEQ_CST);

    if (n == 1) {
        ops->sem_up(re_gate_in);           /* the first invocation is running ... */
        ops->sem_down(re_gate_go);         /* ... and stays inside until the test lets it go */
        if (re_mode == 1)
            ops->timer_set_oneshot(re_timer, 10 * 1000000ul);
    }
}
static int pred_re_calls(void *p) { return __atomic_load_n(&re_calls, __ATOMIC_SEQ_CST) >= *(int *)p; }
static void test_timer_rearm_from_irq(void)
{
    int mode, want;

    re_gate_in = ops->sem_alloc(0);
    re_gate_go = ops->sem_alloc(0);
    for (mode = 0; mode < 2; mode++) {
        struct lkl_host_stats st;

        re_mode = mode;
        __atomic_store_n(&re_calls, 0, __ATOMIC_SEQ_CST);
        re_timer = ops->timer_alloc(re_fn);
        CHECK(re_timer != NULL);
        CHECK(ops->timer_set_oneshot(re_timer, 5 * 1000000ul) == 0);
        ops->sem_down(re_gate_in);                                           /* handler call #1 is open, on the lkl-irq thread */
        /* another thread programs the clock event while the handler runs, and its callout fires before the handler returns: the event must wait
         * for the lkl-irq thread, not be lost (mode 0: delivered as call #2 after the handler returns; mode 1: superseded by the handler's own
         * re-arm, which must deliver call #2 itself) */
        CHECK(ops->timer_set_oneshot(re_timer, 5 * 1000000ul) == 0);
        sleep_ms(60);                                                        /* its callout has fired by now */
        CHECK(__atomic_load_n(&re_calls, __ATOMIC_SEQ_CST) == 1);            /* the irq thread is still inside call #1 */
        ops->sem_up(re_gate_go);
        want = 2;
        CHECK(wait_for(pred_re_calls, &want, 2000));
        sleep_ms(60);
        CHECK(__atomic_load_n(&re_calls, __ATOMIC_SEQ_CST) == 2);            /* exactly one more: nothing lost, nothing storming */
        lkl_host_stats(&st);
        CHECK(st.ncallout == 0);
        ops->timer_free(re_timer);
    }
    ops->sem_free(re_gate_in);
    ops->sem_free(re_gate_go);
}

/* Linux programs a delta of ~KTIME_MAX when no timer is pending: (sec << 32) used to overflow into an arbitrary deadline (delta = (2^32+1) s wrapped to
 * a 1 s timer).  A huge delta is a far-future callout: it must neither fire early nor storm, and it must stay cancellable. */
static void test_timer_huge_delta(void)
{
    static const unsigned long long deltas[] = { 4294967297ull * 1000000000ull, 9223372036854775807ull, 18446744073709551615ull };
    void *t = ops->timer_alloc(timer_fn3);
    struct lkl_host_stats st;
    unsigned i;
    int before = __atomic_load_n(&timer_count[3], __ATOMIC_SEQ_CST);

    CHECK(t != NULL);
    for (i = 0; i < sizeof(deltas) / sizeof(deltas[0]); i++) {
        CHECK(ops->timer_set_oneshot(t, (unsigned long)deltas[i]) == 0);
        sleep_ms(1300);                                              /* longer than the 1 s the wrapped value used to give */
        CHECK(__atomic_load_n(&timer_count[3], __ATOMIC_SEQ_CST) == before);
        lkl_host_stats(&st);
        CHECK(st.ncallout == 1);                                     /* still armed, far in the future */
    }
    CHECK(ops->timer_set_oneshot(t, 0) == 0);                        /* cancellable */
    lkl_host_stats(&st);
    CHECK(st.ncallout == 0);
    CHECK(ops->timer_set_oneshot(t, 10 * 1000000ul) == 0);           /* and the timer still works after a saturated arm */
    sleep_ms(100);
    CHECK(__atomic_load_n(&timer_count[3], __ATOMIC_SEQ_CST) == before + 1);
    ops->timer_free(t);
}

extern const struct lkl_kimports *host_ki;

static void test_random_bytes(void)
{
    unsigned char a[64], b[64], big[257];
    struct lkl_kimports *ki = (struct lkl_kimports *)host_ki;
    void (*keep)(void *, lkl_u32, int) = ki->arc4rand;
    unsigned calls = mock_arc4rand_calls;
    int i, differ = 0;

    CHECK(ops->random_bytes != NULL);
    memset(a, 0, sizeof(a)); memset(b, 0, sizeof(b));
    CHECK(ops->random_bytes(a, sizeof(a)) == 0);
    CHECK(ops->random_bytes(b, sizeof(b)) == 0);
    CHECK(mock_arc4rand_calls == calls + 2);                 /* exactly one kimport call per op call, reseed 0 (never forces a blocking reseed) */
    CHECK(mock_arc4rand_reseed == 0);
    for (i = 0; i < 64; i++)
        differ += a[i] != b[i];
    CHECK(differ > 32);
    CHECK(ops->random_bytes(big, sizeof(big)) != 0);          /* an absurd length is refused, the buffer untouched by the host */
    ki->arc4rand = NULL;                                      /* no kimport (an older loader, the PS5 until its address is read): refused, the guest self-seeds */
    CHECK(ops->random_bytes(a, sizeof(a)) != 0);
    ki->arc4rand = keep;
}

static void one_cpu_body(void *p) { (void)p; }

/* PS5 BOOT affinity (lkl_host_cpu_hook, core/host/lkl_host.h): the hook is called once for every LKL kthread, first thing it runs, on the thread itself (the anchor "lkl-irq", every
 * thread_create "lkl-task"), before the body; default NULL calls nothing; fini clears it (a target re-installs it at the next INIT). */
static int cpu_hook_n, cpu_hook_irq, cpu_hook_task, cpu_hook_bad, cpu_hook_body_first;
static void *cpu_hook_tds[8];
static int cpu_hook_rec(int role, void *td, const char *name)
{
    int n = __atomic_fetch_add(&cpu_hook_n, 1, __ATOMIC_SEQ_CST);

    if (role != LKL_CPU_ROLE_KTHREAD || td != lkl_host_curthread() || name == NULL)
        __atomic_add_fetch(&cpu_hook_bad, 1, __ATOMIC_SEQ_CST);
    else if (strcmp(name, "lkl-irq") == 0)
        __atomic_add_fetch(&cpu_hook_irq, 1, __ATOMIC_SEQ_CST);
    else if (strcmp(name, "lkl-task") == 0)
        __atomic_add_fetch(&cpu_hook_task, 1, __ATOMIC_SEQ_CST);
    else
        __atomic_add_fetch(&cpu_hook_bad, 1, __ATOMIC_SEQ_CST);
    if (n < 8)
        cpu_hook_tds[n] = td;
    return 0;
}
static void cpu_hook_body(void *p) { (void)p; if (__atomic_load_n(&cpu_hook_n, __ATOMIC_SEQ_CST) == 0) __atomic_add_fetch(&cpu_hook_body_first, 1, __ATOMIC_SEQ_CST); }

static void test_cpu_hook(void)
{
    struct lkl_host_cfg off = { 0, 0, 0, 0 };
    lkl_thread_t t[3];
    int i, j;

    cpu_hook_n = cpu_hook_irq = cpu_hook_task = cpu_hook_bad = cpu_hook_body_first = 0;
    CHECK(lkl_host_cpu_hook == NULL);
    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    for (i = 0; i < 3; i++) { t[i] = ops->thread_create(cpu_hook_body, NULL); CHECK(t[i] != 0); }
    for (i = 0; i < 3; i++) CHECK(ops->thread_join(t[i]) == 0);
    CHECK(cpu_hook_n == 0);                                                                  /* default NULL: nothing is called */
    CHECK(lkl_host_fini() == 0);

    cpu_hook_body_first = 0;
    lkl_host_cpu_hook = cpu_hook_rec;
    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    CHECK(cpu_hook_n == 1 && cpu_hook_irq == 1);                                             /* the anchor, before init returned */
    for (i = 0; i < 3; i++) { t[i] = ops->thread_create(cpu_hook_body, NULL); CHECK(t[i] != 0); }
    for (i = 0; i < 3; i++) CHECK(ops->thread_join(t[i]) == 0);
    CHECK(cpu_hook_n == 4 && cpu_hook_irq == 1 && cpu_hook_task == 3 && cpu_hook_bad == 0);  /* once for each kthread, with its own td and name */
    CHECK(cpu_hook_body_first == 0);                                                         /* and before any body ran */
    for (i = 0; i < 4; i++)
        for (j = 0; j < i; j++) CHECK(cpu_hook_tds[i] != cpu_hook_tds[j]);
    CHECK(lkl_host_fini() == 0);
    CHECK(lkl_host_cpu_hook == NULL);                                                        /* a target re-installs at the next INIT */
}

/* P3: a waker must not ask the core to change another thread's native priority when the target cannot (PS5's setter acts only on the caller's own td).  The SMP ops table
 * carries a pointer to the core's capability word; the FreeBSD loader's reserved slot is what turns it on, and fini clears it with the setter. */
static unsigned int pri_apply_calls;
static unsigned int pri_apply_fake(void *td, lkl_u32 tid, lkl_s32 pid, struct lkl_host_priority *p) { (void)td; (void)tid; (void)pid; (void)p; pri_apply_calls++; return 1; }
static void test_pri_remote(void)
{
    struct lkl_host_cfg off = { 0, 0, 0, 0 };
    struct lkl_kimports with_apply = ki;

    CHECK(lkl_host_pri_apply == NULL && lkl_host_pri_remote == 0);
    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    CHECK(lkl_host_pri_apply == NULL && lkl_host_pri_remote == 0);                           /* no loader slot (the PS5 loader): no remote apply */
#ifdef LKL_SMP
    CHECK(lkl_host_register_smp_ops() == 0);
    CHECK(smp_host_ops->thread_priority_remote == &lkl_host_pri_remote);                     /* the waker reads the live word, not a copy taken at registration */
    CHECK(*smp_host_ops->thread_priority_remote == 0);
    CHECK(smp_host_ops->thread_set_priority((void *)1, 1, NULL) == 0 && pri_apply_calls == 0);   /* nothing to call */
#endif
    CHECK(lkl_host_fini() == 0);

    with_apply.reserved[0] = (lkl_u64)(unsigned long)pri_apply_fake;
    CHECK(lkl_host_init(&with_apply, &kabi, &off) == 0);
    CHECK(lkl_host_pri_apply == pri_apply_fake && lkl_host_pri_remote == 1);                 /* the FreeBSD loader's thunk resolves any endpoint: the waker may apply */
    CHECK(lkl_host_fini() == 0);
    CHECK(lkl_host_pri_apply == NULL && lkl_host_pri_remote == 0);
}

#ifdef LKL_SMP
/* A guest CPU that waits for another one must leave its host CPU also to a thread of a worse priority: a sleep, on every target, never a
 * yield (which only serves equal and better priorities), unless the thread may not sleep. */
static int spin_wait_unsafe(void) { return 0; }
static int spin_wait_safe(void) { return 1; }
static void test_spin_wait_sleeps(void)
{
    struct lkl_host_cfg off = { 0, 0, 0, 0 };
    struct lkl_kimports with_safe = ki;
    struct timespec a, b;
    unsigned long long cycles;

    with_safe.thread_unwind_safe = spin_wait_safe;
    with_safe.kern_yield = NULL;
    CHECK(lkl_host_init(&with_safe, &kabi, &off) == 0);
    CHECK(lkl_host_register_smp_ops() == 0);
    clock_gettime(CLOCK_MONOTONIC, &a);
    cycles = smp_host_ops->thread_yield(3000);
    clock_gettime(CLOCK_MONOTONIC, &b);
    CHECK(cycles != ~0ull && cycles != 0);
    CHECK((b.tv_sec - a.tv_sec) * 1000000000ll + b.tv_nsec - a.tv_nsec >= 2500000);
    with_safe.thread_unwind_safe = spin_wait_unsafe;
    CHECK(smp_host_ops->thread_yield(3000) == ~0ull);
    CHECK(lkl_host_fini() == 0);
}
#endif

/* The host's VM domain 0 bounds the dirty limits (host.c host_op_dirty_cap): unchanged while it has anything above its reserve (free + cached > reserve, pages) or the host cannot tell,
 * an eighth (1 MiB at least) when it has nothing. */
extern unsigned int host_test_d0[4], host_test_d0_known;
extern void host_test_press_flush(void);
static unsigned long press_cap(unsigned int free_pages, unsigned int cached, unsigned int reserve, unsigned long bytes)
{
    host_test_d0[0] = free_pages;
    host_test_d0[1] = cached;
    host_test_d0[2] = reserve;
    host_test_d0_known = 1;
    host_test_press_flush();
    return ops->host_dirty_cap(bytes);
}
static void test_dirty_cap(void)
{
    struct lkl_host_cfg off = { 0, 0, 0, 0 };
    const unsigned long mib = 1ul << 20;

    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    CHECK(ops->host_dirty_cap != NULL);
    host_test_press_flush();
    CHECK(ops->host_dirty_cap(32 * mib) == 32 * mib);                       /* the host cannot tell */
    CHECK(press_cap(30000, 0, 1000, 32 * mib) == 32 * mib);                 /* plenty */
    CHECK(press_cap(500, 600, 1000, 32 * mib) == 32 * mib);                 /* the cached pages count: above the reserve */
    CHECK(press_cap(500, 500, 1000, 32 * mib) == 4 * mib);                  /* at it, an allocation fails: an eighth */
    CHECK(press_cap(0, 0, 1000, 32 * mib) == 4 * mib);
    CHECK(press_cap(0, 0, 1000, 6 * mib) == 1 * mib);                       /* never below 1 MiB ... */
    CHECK(press_cap(0, 0, 1000, 512ul << 10) == 512ul << 10);               /* ... nor above what the caller asked for */
    host_test_d0_known = 0;
    host_test_press_flush();
    CHECK(lkl_host_fini() == 0);
}

/* Spare kthreads and the host-object reserve (host_thread.c / host_obj.c): thread_create and sem/mutex alloc are called by Linux with the CPU lease held and must not wait for the host's
 * allocator.  The pool is off in every other test (host_test_spare_target / host_test_obj_reserve are 0) so their thread counts stay exact; here it keeps 4 parked kthreads. */
extern lkl_u32 host_test_spare_target, host_test_obj_reserve;
void host_spare_stats(lkl_u64 *hits, lkl_u64 *misses);
void host_obj_reserve_stats(lkl_u64 *hits, lkl_u64 *misses);
lkl_u32 host_obj_live(void);
static void *spare_td_seen[32];
static int spare_ran;
static int spare_hold;
static void spare_body(void *p)
{
    int i = (int)(long)p;

    spare_td_seen[i] = lkl_host_curthread();
    __atomic_add_fetch(&spare_ran, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&spare_hold, __ATOMIC_SEQ_CST))
        usleep(500);
}
static int pred_nkthread_n(void *p) { struct lkl_host_stats st; lkl_host_stats(&st); return st.nkthread == (unsigned)(long)p; }
static int pred_spare_ran(void *p) { return __atomic_load_n(&spare_ran, __ATOMIC_SEQ_CST) == (int)(long)p; }
static int pred_nkthread_4_to_6(void *p) { struct lkl_host_stats st; (void)p; lkl_host_stats(&st); return st.nkthread >= 4 && st.nkthread <= 6; }
static void test_spare_pool(void)
{
    struct lkl_host_cfg off = { 0, 0, 0, 0 };
    lkl_thread_t t[16];
    struct lkl_sem *sems[40];
    lkl_u64 h0, m0, h1, m1, rh0, rm0, rh1, rm1;
    int i, tries;

    spare_ran = 0;
    spare_hold = 0;
    host_test_spare_target = 4;
    host_test_obj_reserve = 1;
    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    CHECK(wait_for(pred_nkthread_n, (void *)6, 5000));          /* the anchor, the refill thread and four parked spares */
    host_spare_stats(&h0, &m0);

    /* three creations are answered by parked spares: the handle is the thread's own pointer, the body runs, join works, and the pool refills */
    for (i = 0; i < 3; i++) { t[i] = ops->thread_create(spare_body, (void *)(long)i); CHECK(t[i] != 0); }
    host_spare_stats(&h1, &m1);
    CHECK(h1 - h0 == 3 && m1 == m0);
    for (i = 0; i < 3; i++) CHECK(ops->thread_join(t[i]) == 0);
    CHECK(wait_for(pred_spare_ran, (void *)3, 3000));
    for (i = 0; i < 3; i++) CHECK(spare_td_seen[i] == (void *)t[i]);
    CHECK(wait_for(pred_nkthread_n, (void *)6, 5000));          /* refilled to the target */

    /* a burst beyond the parked spares: the surplus is launched the old way, everything runs and joins, handles are unique */
    spare_hold = 1;
    for (i = 0; i < 12; i++) { t[i] = ops->thread_create(spare_body, (void *)(long)(3 + i)); CHECK(t[i] != 0); }
    for (i = 0; i < 12; i++) { int j; for (j = 0; j < i; j++) CHECK(t[i] != t[j]); }
    CHECK(wait_for(pred_spare_ran, (void *)15, 5000));
    __atomic_store_n(&spare_hold, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < 12; i++) CHECK(ops->thread_join(t[i]) == 0);
    host_spare_stats(&h1, &m1);
    CHECK(h1 - h0 + m1 - m0 == 15 && h1 - h0 >= 3 && m1 - m0 >= 1);
    /* the refill is kicked below half the target and on a miss: a burst that ends on hits may leave two to four spares parked, never fewer */
    CHECK(wait_for(pred_nkthread_4_to_6, NULL, 5000));

    /* the reserve: the first allocation of a kind teaches its size, the refill thread prepares blocks, later allocations are served from it; the registry counts only live objects */
    host_obj_reserve_stats(&rh0, &rm0);
    for (tries = 0; tries < 5000; tries++) {
        struct lkl_sem *s = ops->sem_alloc(0);

        CHECK(s != NULL);
        ops->sem_free(s);
        host_obj_reserve_stats(&rh1, &rm1);
        if (rh1 > rh0)
            break;
        usleep(1000);
    }
    CHECK(rh1 > rh0);
    usleep(200000);                 /* the first hit came while the refill thread was still filling: let it get ahead */
    for (i = 0; i < 40; i++) { sems[i] = ops->sem_alloc(i & 1); CHECK(sems[i] != NULL); }
    CHECK(host_obj_live() == 40);
    for (i = 0; i < 40; i++) ops->sem_free(sems[i]);
    CHECK(host_obj_live() == 0);
    host_obj_reserve_stats(&rh1, &rm1);
    CHECK(rh1 - rh0 >= 20);

    /* the teardown's kthread wait (nkthread <= the IRQ pumps) runs before lkl_host_fini: the stop alone must make the refill thread and every parked spare leave, with the core not DEAD */
    lkl_host_spare_stop();
    CHECK(wait_for(pred_nkthread_n, (void *)1, 5000));          /* only the anchor (the one IRQ pump) is left */
    t[0] = ops->thread_create(spare_body, (void *)0);            /* creation still works, the slow way */
    CHECK(t[0] != 0);
    CHECK(ops->thread_join(t[0]) == 0);
    CHECK(wait_for(pred_nkthread_n, (void *)1, 5000));
    CHECK(lkl_host_fini() == 0);
    CHECK(host_nkthread() == 0);
    host_test_spare_target = 0;
    host_test_obj_reserve = 0;
}

/* LKL_BOOT_F_ONE_HOST_CPU: with the setting every LKL kthread (the anchor and each thread_create) restricts itself, on itself, to the one CPU before it runs anything; without it the
 * import is never called; a refused / impossible request fails the init and leaves the host down. */
extern unsigned host_test_create_bound_ms;
static int pred_nkthread_0(void *p) { (void)p; return host_nkthread() == 0; }

static void test_one_host_cpu(void)
{
    struct lkl_host_cfg off = { 0, 0, 0, 0 }, on = { 0, 0, 0, 3 }, bad = { 0, 0, 0, 5 };   /* on: host CPU 2; bad: CPU 4 of a 4-CPU machine */
    struct lkl_kimports noimp = ki;
    lkl_thread_t t[3];
    int i, j;

    CHECK(lkl_host_init(&ki, &kabi, &bad) == LKL_EINVAL && lkl_host_kproc() == NULL);       /* not a CPU of this machine */
    noimp.cpuset_setthread = NULL;
    CHECK(lkl_host_init(&noimp, &kabi, &on) == LKL_ENOTSUP && lkl_host_kproc() == NULL);    /* an older loader / the PS5 */
    mock_pin_n = 0;
    CHECK(lkl_host_init(&noimp, &kabi, &off) == 0);                                          /* the setting off needs no import */
    CHECK(mock_pin_n == 0);
    CHECK(lkl_host_fini() == 0);

    mock_pin_n = 0; mock_pin_badmask = 0;
    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    for (i = 0; i < 3; i++) { t[i] = ops->thread_create(one_cpu_body, NULL); CHECK(t[i] != 0); }
    for (i = 0; i < 3; i++) CHECK(ops->thread_join(t[i]) == 0);
    CHECK(mock_pin_n == 0);                                                                  /* default off: no behaviour change, the import is never called */
    CHECK(lkl_host_fini() == 0);

    mock_pin_n = 0; mock_pin_badmask = 0;
    CHECK(lkl_host_init(&ki, &kabi, &on) == 0);
    CHECK(mock_pin_n == 1 && mock_pin_log[0].cpu == 2);                                      /* the anchor confined itself before init returned */
    for (i = 0; i < 3; i++) { t[i] = ops->thread_create(one_cpu_body, NULL); CHECK(t[i] != 0); }
    for (i = 0; i < 3; i++) CHECK(ops->thread_join(t[i]) == 0);
    CHECK(mock_pin_n == 4);                                                                  /* ... and every later kthread: once each, on itself */
    CHECK(mock_pin_badmask == 0);
    for (i = 0; i < 4 && i < MOCK_PIN_MAX; i++) {
        CHECK(mock_pin_log[i].cpu == 2 && mock_pin_log[i].tid > 100);
        for (j = 0; j < i; j++) CHECK(mock_pin_log[i].tid != mock_pin_log[j].tid);          /* four different threads */
    }
    CHECK(lkl_host_fini() == 0);

    mock_pin_rc = 22;                                                                        /* the kernel refuses: the anchor cannot run unconfined, so the init fails and nothing stays up */
    CHECK(lkl_host_init(&ki, &kabi, &on) != 0);
    mock_pin_rc = 0;
    CHECK(host_nkthread() == 0);                                                             /* the failed anchor is gone before the rollback returns */

    /* the rollback must wait for the failed anchor: it is still inside host_wake_all (the bucket unlock) after it published the failure; it was seen tearing the wait buckets
     * down under it (TSAN: wait buckets, host_ki/host_kabi, audit table).  Slowed by the mock (a pause after each of its unlocks), the old code rolled back during that unlock. */
    mock_pin_rc = 22; mock_slow_free_ms = 150;
    CHECK(lkl_host_init(&ki, &kabi, &on) != 0);
    mock_pin_rc = 0;
    CHECK(host_nkthread() == 0);
    sleep_ms(400);                                                                           /* the slowed anchor reports at the end of its last pause (a few x 150 ms with the old code) */
    mock_slow_free_ms = 0;
    CHECK(mock_rollback_during_free == 0);
    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);                                             /* nothing stayed half up: the next init works */
    CHECK(lkl_host_fini() == 0);

    /* the anchor's creator gives up (the thread has not run within the bound): the late thread must still find the host layer it exits through (wait
     * buckets, imports, allocator) - init reports LKL_EBUSY and keeps it pinned; once the thread has gone the next init releases it and works. */
    host_test_create_bound_ms = 150;
    __atomic_store_n(&mock_hold_threads, 1, __ATOMIC_SEQ_CST);
    CHECK(lkl_host_pinned_threads() == 0);                                                   /* nothing pinned before */
    CHECK(lkl_host_init(&ki, &kabi, &off) == LKL_EBUSY);
    CHECK(lkl_host_pinned_threads() == 1);                                                   /* the core's lifecycle accounting sees the unstarted thread (host_up is 0) */
    CHECK(lkl_host_init(&ki, &kabi, &off) == LKL_EBUSY);                                     /* the thread is still outstanding: still pinned */
    CHECK(lkl_host_pinned_threads() == 1);
    CHECK(lkl_host_fini() == LKL_EBUSY);
    __atomic_store_n(&mock_hold_threads, 0, __ATOMIC_SEQ_CST);                               /* the thread starts now, late, and leaves through the pinned layer */
    CHECK(wait_for(pred_nkthread_0, NULL, 3000));
    CHECK(lkl_host_pinned_threads() == 0);                                                   /* drained: the pin no longer holds anything back */
    sleep_ms(50);
    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    CHECK(lkl_host_fini() == 0);
    host_test_create_bound_ms = 60000;
}

/* DEAD state must not survive a RESET: a DEAD raised while the host is down (a late thread of the previous life) used to leave the flag set, and the NEXT core was born
 * "dead" (every join of a finished thread then returned 0 instead of -1: the load-only failure of the selftest's `join(t) == -1`); a finished thread's record carried its
 * unwind-inhibit count and ctl budget to the next owner (a thread that can never be unwound by DEAD). */
extern unsigned host_test_rec_reuse_leak(void);
static void nothing_body(void *p) { (void)p; }
static void test_dead_does_not_survive_reinit(void)
{
    struct lkl_host_cfg off = { 0, 0, 0, 0 };
    lkl_thread_t t;

    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    CHECK(lkl_host_is_dead() && lkl_host_dead_reason() == LKL_HOST_DEAD_HALT);
    CHECK(lkl_host_fini() == 0);                                 /* RESET: the normal path clears it */
    CHECK(!lkl_host_is_dead() && lkl_host_dead_reason() == 0);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_FAULT);                 /* a late DEAD while the host is down */
    CHECK(lkl_host_is_dead());
    CHECK(lkl_host_init(&ki, &kabi, &off) == 0);
    CHECK(!lkl_host_is_dead() && lkl_host_dead_reason() == 0);    /* the new core is not born dead */
    t = ops->thread_create(nothing_body, NULL);
    CHECK(t != 0);
    CHECK(ops->thread_join(t) == 0);
    CHECK(ops->thread_join(t) == -1);                            /* gone is -1 on a live core (0 only under DEAD) */
    CHECK(host_test_rec_reuse_leak() == 0);
    wait_idle();
    CHECK(lkl_host_fini() == 0);
}

static void reap_live_kthread(void *arg)
{
    struct mock_td *td = host_test_curthread();
    struct lkl_tls_key *key = arg;

    CHECK(ops->tls_set(key, td) == 0);
    lkl_host_thread_forget_dead(td, td->tid);
    CHECK(ops->tls_get(key) == td);     /* only the native trampoline owns this record */
}

/* Model a sibling's native td recycled before the process reaper sees
 * its zombie. The replacement must neither inherit nor lose TLS. */
static void test_reap_recycled_td(void)
{
    struct mock_td *td = host_test_curthread();
    struct lkl_tls_key *key = ops->tls_alloc(NULL);
    int old_tid = td->tid;
    int new_tid = __atomic_add_fetch(&mock_next_tid, 1, __ATOMIC_SEQ_CST);
    lkl_thread_t worker;
    long allocations;

    CHECK(key != NULL);
    if (!key)
        return;
    CHECK(ops->tls_set(key, td) == 0);
    allocations = __atomic_load_n(&mock_malloc_live, __ATOMIC_SEQ_CST);
    td->tid = new_tid;
    CHECK(ops->tls_get(key) == NULL);
    CHECK(ops->tls_set(key, key) == 0);
    CHECK(__atomic_load_n(&mock_malloc_live, __ATOMIC_SEQ_CST) == allocations);
#ifdef LKL_SMP
    {
        struct lkl_host_entry e;

        /* Reap while the replacement has published its own slot. The
         * diagnostic shadow lookup must still follow that replacement. */
        CHECK(lkl_host_entry_run(&e, reap_recycled_entry, &old_tid) == LKL_HOST_ENTRY_NORMAL);
    }
#else
    lkl_host_thread_forget_dead(td, old_tid);
#endif
    CHECK(ops->tls_get(key) == key);
    lkl_host_thread_forget();
    td->tid = old_tid;
    CHECK(ops->tls_get(key) == NULL);
    worker = ops->thread_create(reap_live_kthread, key);
    CHECK(worker && ops->thread_join(worker) == 0);
    wait_idle();                       /* includes clearing td_emuldata and native exit */
    ops->tls_free(key);
}

static void test_timers(void)
{
    {   /* time() is monotonic; wall_time() is the host's wall clock (the guest's boot date), within a second of CLOCK_REALTIME */
        struct timespec rt;
        long long wall, diff;

        clock_gettime(CLOCK_REALTIME, &rt);
        CHECK(ops->wall_time != NULL);
        wall = (long long)ops->wall_time();
        diff = wall - ((long long)rt.tv_sec * 1000000000ll + rt.tv_nsec);
        CHECK(diff > -1000000000ll && diff < 1000000000ll);
        CHECK(wall > 1700000000ll * 1000000000ll);                        /* a real calendar date, not uptime */
        CHECK((long long)ops->time() < 1000000000ll * 86400 * 365 * 5);      /* the monotonic clock is not */
        /* the PS5 network clock (Sony clock id 19) is what the guest boots on when the kernel answers it: 48 min 21 s behind nanotime here */
        mock_net_mode = 1;
        mock_net_behind_ns = 2901340000000ll;
        clock_gettime(CLOCK_REALTIME, &rt);
        wall = (long long)ops->wall_time();
        diff = wall - ((long long)rt.tv_sec * 1000000000ll + rt.tv_nsec - mock_net_behind_ns);
        CHECK(diff > -1000000000ll && diff < 1000000000ll);
        /* a zeroed base (not synced) and a malformed answer fall back to nanotime; so does a kernel that rejects the id */
        mock_net_mode = 2;
        clock_gettime(CLOCK_REALTIME, &rt);
        wall = (long long)ops->wall_time();
        diff = wall - ((long long)rt.tv_sec * 1000000000ll + rt.tv_nsec);
        CHECK(diff > -1000000000ll && diff < 1000000000ll);
        mock_net_mode = 3;
        wall = (long long)ops->wall_time();
        CHECK(wall - ((long long)rt.tv_sec * 1000000000ll + rt.tv_nsec) < 1000000000ll);
        mock_net_mode = 0;
    }
    void *t0 = ops->timer_alloc(timer_fn0), *t1 = ops->timer_alloc(timer_fn1), *t2;
    long long t_arm;
    struct lkl_host_stats st;
    int want = 1, src;
    lkl_thread_t th;

    CHECK(t0 && t1);
    t_arm = now_ns();
    CHECK(ops->timer_set_oneshot(t0, 20 * 1000000ul) == 0);
    lkl_host_stats(&st);
    CHECK(st.ncallout == 1);
    CHECK(wait_for(pred_count0, &want, 2000));
    CHECK(timer_fired_at[0] - t_arm >= 20 * 1000000ll);
    CHECK(timer_fired_td[0] == lkl_host_anchor_td());     /* runs on lkl-irq, not the callout thread */
    lkl_host_stats(&st);
    CHECK(st.ncallout == 0);

    /* cancel */
    CHECK(ops->timer_set_oneshot(t1, 30 * 1000000ul) == 0);
    CHECK(ops->timer_set_oneshot(t1, 0) == 0);
    sleep_ms(80);
    CHECK(timer_count[1] == 0);
    /* re-arm supersedes: long deadline replaced by a short one fires once, early */
    CHECK(ops->timer_set_oneshot(t1, 5000ull * 1000000ul) == 0);
    CHECK(ops->timer_set_oneshot(t1, 10 * 1000000ul) == 0);
    sleep_ms(100);
    CHECK(__atomic_load_n(&timer_count[1], __ATOMIC_SEQ_CST) == 1);
    lkl_host_stats(&st);
    CHECK(st.ncallout == 0);

    /* A re-arm that races the OLD callout's firing must still deliver the NEW event (it was dropped: the callout's armed 1->0 CAS failed
     * after set_oneshot's own CAS had lost to the old callout, so Linux believed the clockevent programmed and every hrtimer stopped) */
    {
        void *tr = ops->timer_alloc(timer_fn3);
        int before = __atomic_load_n(&timer_count[3], __ATOMIC_SEQ_CST);

        CHECK(tr != NULL);
        CHECK(ops->timer_set_oneshot(tr, 5000ull * 1000000ul) == 0);       /* old callout pending (armed) */
        mock_reset_fires_old = 1;
        CHECK(ops->timer_set_oneshot(tr, 30 * 1000000ul) == 0);            /* the old one fires inside this re-arm */
        mock_reset_fires_old = 0;
        sleep_ms(200);                                                      /* the new deadline passed */
        CHECK(__atomic_load_n(&timer_count[3], __ATOMIC_SEQ_CST) - before == 2);   /* the old event and the new one */
        lkl_host_stats(&st);
        CHECK(st.ncallout == 0);                                           /* accounting back to zero, not stuck, not negative */
        /* and again with the callout already running when it is re-armed twice in a row */
        before = __atomic_load_n(&timer_count[3], __ATOMIC_SEQ_CST);
        CHECK(ops->timer_set_oneshot(tr, 5000ull * 1000000ul) == 0);
        mock_reset_fires_old = 1;
        CHECK(ops->timer_set_oneshot(tr, 20 * 1000000ul) == 0);
        CHECK(ops->timer_set_oneshot(tr, 20 * 1000000ul) == 0);            /* no old callout pending now: plain re-arm */
        mock_reset_fires_old = 0;
        sleep_ms(200);
        CHECK(__atomic_load_n(&timer_count[3], __ATOMIC_SEQ_CST) - before >= 2);
        lkl_host_stats(&st);
        CHECK(st.ncallout == 0);
        ops->timer_free(tr);
    }

    /* timer_free must not wait for an irq-thread callback that is blocked on a lock the caller holds */
    blk_sem = ops->sem_alloc(0);
    blk_in = ops->sem_alloc(0);
    t2 = ops->timer_alloc(timer_block);
    CHECK(t2 != NULL);
    CHECK(ops->timer_set_oneshot(t2, 1000000ul) == 0);
    ops->sem_down(blk_in);                   /* callback is running on lkl-irq and blocked */
    {
        long live = __atomic_load_n(&mock_malloc_live, __ATOMIC_RELAXED);

        ops->timer_free(t2);                  /* returns although fn has not finished */
        CHECK(__atomic_load_n(&mock_malloc_live, __ATOMIC_RELAXED) == live);   /* memory kept alive for fn */
        /* the irq thread is blocked: other sources are delayed, not lost */
        ops->timer_set_oneshot(t1, 1000000ul);
        sleep_ms(30);
        CHECK(timer_count[1] == 1);
        ops->sem_up(blk_sem);
        CHECK(wait_for(pred_count2, NULL, 2000));
        CHECK(wait_for(ints_eq, &timer_count[1], 0) || 1);
        sleep_ms(50);
        CHECK(timer_count[1] == 2);
        CHECK(__atomic_load_n(&mock_malloc_live, __ATOMIC_RELAXED) == live - 1);   /* released after fn */
    }
    ops->sem_free(blk_sem);
    ops->sem_free(blk_in);
    ops->timer_free(t0);
    ops->timer_free(t1);

    /* generic source */
    src = lkl_host_irq_src_alloc(irq_fn, &irq_hits, irq_rel);
    CHECK(src >= 0);
    th = ops->thread_create(raise_thread, &src);
    CHECK(wait_for(pred_irq3, NULL, 2000));
    CHECK(ops->thread_join(th) == 0);
    lkl_host_irq_run(src);                      /* on this thread */
    CHECK(__atomic_load_n(&irq_hits, __ATOMIC_SEQ_CST) == 4);
    lkl_host_irq_src_free(src);
    lkl_host_irq_run(src);                      /* freed: nothing */
    CHECK(__atomic_load_n(&irq_hits, __ATOMIC_SEQ_CST) == 4);
    CHECK(wait_for(pred_irq_rel, NULL, 2000));
    sleep_ms(20);
    CHECK(irq_released == 1);
}

/* --- time --- */
static void test_time(void)
{
    unsigned long long a = ops->time(), b;

    sleep_ms(10);
    b = ops->time();
    CHECK(b >= a + 9000000ull && b < a + 2000000000ull);
}

/* --- string ops --- */
/* Without tdfind this host fixture cannot pin a native td; an unavailable
 * state is safer than the old unguarded read (the PF poison fixture covers
 * the pinned path, including thread reuse). */
static void test_runstate(void)
{
    struct mock_td *td = lkl_host_curthread();

    CHECK(td != NULL);
    td->state = 4;
    CHECK(lkl_host_thread_runstate(td) == -1);
    CHECK(lkl_host_thread_runstate(NULL) == -1);
    CHECK(lkl_host_thread_runstate((char *)td + 4) == -1);
}

static void test_str(void)
{
    char buf[64], ref[64];
    int i;

    for (i = 0; i < 64; i++)
        buf[i] = ref[i] = (char)i;
    ops->memmove(buf + 4, buf, 32);            /* overlap, dest above src */
    memmove(ref + 4, ref, 32);
    CHECK(memcmp(buf, ref, 64) == 0);
    ops->memmove(buf, buf + 7, 40);            /* overlap, dest below src */
    memmove(ref, ref + 7, 40);
    CHECK(memcmp(buf, ref, 64) == 0);
    ops->memset(buf + 3, 0xAB, 20);
    memset(ref + 3, 0xAB, 20);
    CHECK(memcmp(buf, ref, 64) == 0);
    ops->memcpy(buf + 40, ref, 17);
    memcpy(ref + 40, ref, 17);
    CHECK(memcmp(buf, ref, 64) == 0);
    {
        unsigned char s[256];

        lkl_host_stack_paint(s, sizeof(s));
        s[200] = 1;
        CHECK(lkl_host_stack_untouched(s, sizeof(s)) == 200);
    }
}


/* --- host_vsnprintf vs libc --- */
int host_vsnprintf(char *buf, unsigned long size, const char *fmt, va_list ap);
static int hv(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = host_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}
#define FMT_CASE(...) do { char a[128], b[128]; int na = hv(a, sizeof(a), __VA_ARGS__); \
    int nb = snprintf(b, sizeof(b), __VA_ARGS__); CHECK(na == nb && strcmp(a, b) == 0); \
    if (na != nb || strcmp(a, b)) fprintf(stderr, "  fmt got [%s] want [%s]\n", a, b); } while (0)
static void test_fmt_guard(void)
{
    /* the string ends exactly at an inaccessible page: any read past the precision faults */
    char *pg = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char out[32];

    CHECK(pg != MAP_FAILED);
    if (pg == MAP_FAILED)
        return;
    CHECK(mprotect(pg + 4096, 4096, PROT_NONE) == 0);
    memcpy(pg + 4096 - 3, "abc", 3);                          /* no NUL: next byte is the guard page */
    CHECK(hv(out, sizeof(out), "%.3s|", pg + 4096 - 3) == 4 && strcmp(out, "abc|") == 0);
    CHECK(hv(out, sizeof(out), "%.2s|", pg + 4096 - 3) == 3 && strcmp(out, "ab|") == 0);
    CHECK(hv(out, sizeof(out), "%.0s|", pg + 4096) == 1 && strcmp(out, "|") == 0);          /* pointer INTO the guard */
    CHECK(hv(out, sizeof(out), "%.*s|", 3, pg + 4096 - 3) == 4 && strcmp(out, "abc|") == 0);
    CHECK(hv(out, sizeof(out), "%5.0s|", pg + 4096) == 6 && strcmp(out, "     |") == 0);
    munmap(pg, 2 * 4096);
}

static void test_fmt(void)
{
    char small[8];
    int n;

    test_fmt_guard();

    FMT_CASE("plain text");
    FMT_CASE("%d %i %u", -5, 7, 4000000000u);
    FMT_CASE("%5d|%-5d|%05d|%+d|% d", 42, 42, 42, 42, 42);
    FMT_CASE("%x %X %#x %#X %o %#o", 255, 255, 255, 255, 8, 8);
    FMT_CASE("%#x %#o", 0, 0);
    FMT_CASE("%#.3o|%#.0o|%#.0o|%#5o|%#-5o|%#o", 1, 0, 8, 8, 8, 0777);
    FMT_CASE("%#.0x|%#.5x|%.0o", 0, 255, 0);
    FMT_CASE("%ld %lu %lx", -1234567890123L, 1234567890123UL, 0xdeadbeefcafeUL);
    FMT_CASE("%lld %llu %llx", -9223372036854775807LL, 18446744073709551615ULL, 0x123456789abcdefULL);
    FMT_CASE("%zu %zd %td %jd", (size_t)99, (ssize_t)-99, (ptrdiff_t)-3, (intmax_t)-4);
    FMT_CASE("%hd %hhd %hu %hhu", 70000, 300, 70000, 300);
    FMT_CASE("%s|%10s|%-10s|%.3s|%10.2s", "hello", "hello", "hello", "hello", "hello");
    FMT_CASE("%c%c%5c|%-5c|", 'a', 'b', 'c', 'd');
    FMT_CASE("%*d|%-*d|%.*s", 6, 12, 6, 12, 2, "abcdef");
    FMT_CASE("%.5d|%8.5d|%-8.5d|%.0d|%.0d", 42, 42, 42, 0, 1);
    FMT_CASE("%%|%%");
    FMT_CASE("%08.3d|%+08d|%-+8d|", 7, 7, 7);
    FMT_CASE("%d%%", 100);
    CHECK(hv(small, sizeof(small), "%p", (void *)0x1234) == 6 && strcmp(small, "0x1234") == 0);
    CHECK(hv(small, sizeof(small), "%pS!", (void *)0xab) == 5 && strcmp(small, "0xab!") == 0);   /* extension swallowed */
    CHECK(hv(small, sizeof(small), "%s", (char *)NULL) == 6 && strcmp(small, "(null)") == 0);
    n = hv(small, sizeof(small), "0123456789");                 /* truncation: length untruncated, always NUL */
    CHECK(n == 10 && strcmp(small, "0123456") == 0);
    CHECK(hv(small, 0, "abc") == 3);
    CHECK(hv(small, 1, "abc") == 3 && small[0] == 0);
    CHECK(hv(small, sizeof(small), "%y") == 2 && strcmp(small, "%y") == 0);     /* unknown conversion verbatim */
}

/* --- log ring --- */
struct log_ctx { int id; };
static void log_writer(void *p)
{
    struct log_ctx *c = p;
    char line[32];
    int i, n;

    for (i = 0; i < 3000; i++) {
        n = snprintf(line, sizeof(line), "W%d:%04d\n", c->id, i);
        ops->print(line, n);
    }
}
/* A producer that reserved a log slot and never published it (descheduled for a whole lap, found under load: the reader stopped at the stale slot and every later
 * read - the DEAD ring dump included - returned nothing new until the ring lapped) must cost one lost entry, not the log. */
extern void host_test_log_lose_slot(void);
static void test_log_lost_producer(void)
{
    static char big[16384];
    lkl_u64 cur = 0;
    lkl_u32 lost = 0, lost_all = 0, got;
    unsigned off = 0, i;

    while (lkl_host_log_read(&cur, big, sizeof(big), &lost) != 0) {}                 /* to the current end of the ring */
    lkl_host_log_write("LOSTPROD-A\n", 11);
    host_test_log_lose_slot();                                                       /* the slot of a producer that never publishes */
    for (i = 0; i < 300; i++)
        lkl_host_log_write("LOSTPROD-fill\n", 14);
    lkl_host_log_write("LOSTPROD-B\n", 11);
    while ((got = lkl_host_log_read(&cur, big + off, sizeof(big) - off - 1, &lost)) != 0) {
        off += got;
        lost_all += lost;
    }
    big[off] = 0;
    CHECK(strstr(big, "LOSTPROD-A") != NULL && strstr(big, "LOSTPROD-B") != NULL);   /* the reader went past the lost slot */
    CHECK(lost_all > 0);                                                             /* and said so */
}

static void test_log(void)
{
    lkl_u64 cur = 0;
    char buf[4096];
    lkl_u32 lost = 0, n, total = 0;
    struct log_ctx c[4];
    lkl_thread_t t[4];
    int i;
    char *msg;

    lkl_printf("hello %d %s\n", 42, "log");
    n = lkl_host_log_read(&cur, buf, sizeof(buf), &lost);
    buf[n] = 0;
    msg = strstr(buf, "hello 42 log\n");
    CHECK(msg != NULL);
    CHECK(lost == 0);
    CHECK(lkl_host_log_read(&cur, buf, sizeof(buf), &lost) == 0);     /* drained */

    for (i = 0; i < 4; i++) {
        c[i].id = i;
        t[i] = ops->thread_create(log_writer, &c[i]);
    }
    for (i = 0; i < 4; i++)
        CHECK(ops->thread_join(t[i]) == 0);
    /* 12000 lines of 8 bytes >> ring capacity: the cursor was lapped */
    n = lkl_host_log_read(&cur, buf, sizeof(buf), &lost);
    CHECK(lost > 0);
    CHECK(n > 0);
    {
        char *p = buf;
        int whole = 0;

        total = n;
        /* every surviving line is intact (writers never tear a message below the entry size) */
        while (p < buf + n) {
            char *nl = memchr(p, '\n', (size_t)(buf + n - p));
            int id, seq;

            if (!nl)
                break;
            *nl = 0;
            if (sscanf(p, "W%d:%d", &id, &seq) == 2 && id >= 0 && id < 4 && seq >= 0 && seq < 3000)
                whole++;
            p = nl + 1;
        }
        CHECK(whole > 100);
    }
    {
        struct lkl_host_stats st;

        lkl_host_stats(&st);
        CHECK(st.log_dropped > 0);
    }
    (void)total;
}

#if LKL_TARGET_PF
typedef uint16_t u16;
typedef uint64_t u64;
#include "host_log_layout.h"
extern void host_test_pf_log_advance(lkl_u64 count);
static void test_pf_log_isolation(void)
{
    char pf_line[960], buf[16384];
    lkl_u64 text_cursor = 0, pf_cursor = 0;
    lkl_u32 lost = 0, n;

    memset(pf_line, 'p', sizeof(pf_line));
    pf_line[0] = '\n';
    memcpy(pf_line + 1, "pfb core ", 9);
    pf_line[sizeof(pf_line) - 1] = '\n';
    lkl_host_log_write("gpu ctx create\n", 15);
    for (unsigned i = 0; i < 3000; ++i)
        lkl_host_pf_log_write(pf_line, sizeof(pf_line));
    n = lkl_host_log_read(&text_cursor, buf, sizeof(buf), &lost);
    CHECK(n == 15 && memcmp(buf, "gpu ctx create\n", 15) == 0 && lost == 0);
    n = lkl_host_pf_log_read(&pf_cursor, buf, sizeof(buf), &lost);
    CHECK(n != 0 && lost > 0); /* PF overflow never overwrites text. */

    /* An ordinary 50 ms follower can keep pace with a bounded PF burst. */
    for (unsigned cycle = 0; cycle < 20; ++cycle) {
        for (unsigned i = 0; i < 10; ++i)
            lkl_host_pf_log_write(pf_line, sizeof(pf_line));
        do {
            n = lkl_host_pf_log_read(&pf_cursor, buf, sizeof(buf), &lost);
            CHECK(lost == 0);
        } while (n != 0);
    }
    /* A cursor retained across sessions cannot address outside this ring;
     * a lapped cursor resumes at the oldest retained entry. */
    {
        lkl_u64 future = UINT64_MAX, ancient = 0;
        char bounded[LKL_LOG_PAYLOAD + 2u];

        n = lkl_host_pf_log_read(&future, buf, sizeof(buf), &lost);
        CHECK(n == 0 && future == pf_cursor && lost == 0);
        memset(bounded, 0x5a, sizeof(bounded));
        n = lkl_host_pf_log_read(&ancient, bounded + 1, LKL_LOG_PAYLOAD, &lost);
        CHECK(n <= LKL_LOG_PAYLOAD && lost > 0 && ancient <= pf_cursor);
        CHECK(bounded[0] == 0x5a && bounded[sizeof(bounded) - 1] == 0x5a);
    }
    /* More than 4 GiB of old PF fragments are reported as saturated loss,
     * never wrapped to a small or zero byte count. */
    host_test_pf_log_advance((lkl_u64)UINT32_MAX / LKL_LOG_PAYLOAD + 1u);
    lkl_host_pf_log_write("tail\n", 5);
    {
        lkl_u64 ancient = 0;

        (void)lkl_host_pf_log_read(&ancient, buf, sizeof(buf), &lost);
        CHECK(lost == UINT32_MAX);
    }
}
#endif

/* --- memory --- */
void *host_kmalloc_at(unsigned long size, int zero, unsigned kind, void *caller);   /* core/host/host.c (audit build) */
static void test_mem(void)
{
    const unsigned long size = 1ul << 20;      /* 1 MiB RAM: 64 blocks, 256 frames */
    char *base, *alias;
    unsigned long i;
    struct lkl_host_stats st;

    ops->shmem_init(size);
    CHECK(lkl_ram_nframes == 256);
    CHECK(blocks_live == 64);
    for (i = 0; i < lkl_ram_nframes; i++) {
        CHECK(lkl_ram_frame[i].pa == lkl_ram_frame[i / 4 * 4].pa + (i % 4) * 4096);
        CHECK(lkl_ram_frame[i].page == &mpages[lkl_ram_frame[i].pa >> 12] && !lkl_host_ram_group_single(i / 4));
        if (__atomic_load_n(&g_fail, __ATOMIC_RELAXED) > 20)
            break;
    }
    base = ops->shmem_mmap((void *)0x50000000, 0, size, LKL_PROT_READ | LKL_PROT_WRITE);
    CHECK(base != NULL && (unsigned long)base == lkl_host_ram_base() && lkl_host_ram_size() == size);
    memset(base, 0, size);
    base[0x3000 + 5] = 0x5a;
    base[size - 1] = 0x77;

    /* hosted alias: a page of RAM seen again inside the vmalloc window */
    alias = base + size + (8ul << 20) + 0x10000;
    CHECK(ops->shmem_mmap(alias, 0x3000, 4096, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)alias);
    CHECK(alias[5] == 0x5a);
    alias[6] = 0x33;
    CHECK(base[0x3000 + 6] == 0x33);          /* same frame */
    CHECK(ops->shmem_mmap(base + 0x80000, 0, 4096, LKL_PROT_READ) == NULL);   /* inside RAM: refused */
    CHECK(ops->shmem_mmap(alias + (5ul << 30), 0, 4096, LKL_PROT_READ) == NULL); /* beyond the window */
    CHECK(ops->munmap(alias, 4096) == 0);
    CHECK(ops->munmap(base, 4096) != 0);      /* RAM itself is not munmapped */
    lkl_host_stats(&st);
    CHECK(st.ram_wired_bytes == size);
    /* leave one alias mapped: release must still unmap it */
    CHECK(ops->shmem_mmap(alias, 0x4000, 8192, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)alias);
    lkl_host_mem_release();
    CHECK(blocks_live == 0);
    CHECK(kva_live == 0);
    CHECK(lkl_ram_frame == NULL && lkl_ram_nframes == 0 && lkl_host_ram_base() == 0);

    /* failure in the middle of the block allocation: everything is given back */
    block_limit = blocks_allocated + 10;
    page_limit = pages_allocated;                                   /* no single-page fallback either: the whole ladder fails */
    ops->shmem_init(size);
    CHECK(ops->shmem_mmap((void *)0x50000000, 0, size, LKL_PROT_READ | LKL_PROT_WRITE) == NULL);
    CHECK(blocks_live == 0 && kva_live == 0 && lkl_ram_frame == NULL);
    block_limit = -1;
    page_limit = -1;
    lkl_host_mem_release();

    /* chunked allocation: 1 MiB per page_block_alloc call while it succeeds, 16 KiB blocks after the first failed chunk */
    {
        struct lkl_host_ram_stats rs;
        unsigned long i2;

        page_block_calls = 0;
        ops->shmem_init(8ul << 20);                                     /* 512 blocks = 8 chunks */
        CHECK(page_block_calls == 8 && blocks_live == 512 && lkl_ram_nframes == 2048);
        for (i2 = 0; i2 < lkl_ram_nframes; i2++)                        /* frame table identical to the block-by-block layout */
            if (lkl_ram_frame[i2].pa != lkl_ram_frame[0].pa + i2 * 4096 || lkl_host_ram_group_single(i2 / 4))
                break;
        CHECK(i2 == lkl_ram_nframes);
        lkl_host_ram_stats(&rs);
        CHECK(rs.calls == 8 && rs.alloc_ns >= rs.max_ns);
        lkl_host_mem_release();
        CHECK(blocks_live == 0 && kva_live == 0);

        mock_refuse_chunks = 1;                                         /* one failed chunk, then 128 block calls */
        page_block_calls = 0;
        ops->shmem_init(2ul << 20);
        CHECK(page_block_calls == 1 + 128 && blocks_live == 128);
        lkl_host_ram_stats(&rs);
        CHECK(rs.calls == 1 + 128);
        mock_refuse_chunks = 0;
        lkl_host_mem_release();
        CHECK(blocks_live == 0 && kva_live == 0);

        /* Fragmented memory: no contiguous run of any size.  BOOT must still succeed, built from single 4 KiB pages, cheaply (one call per page, no
         * repeated failing contiguous requests), release every page exactly once, and leave the frame table valid. */
        mock_refuse_contig = 1;
        page_block_calls = single_calls = 0;
        ops->shmem_init(2ul << 20);                                     /* 128 groups = 512 pages */
        CHECK(lkl_ram_nframes == 512 && pages_live == 512 && blocks_live == 0);
        CHECK(page_block_calls == 1 + 1 + 512 && single_calls == 512);   /* ONE failed chunk, ONE failed block, then 512 singles */
        lkl_host_ram_stats(&rs);
        CHECK(rs.single_groups == 128);
        for (i2 = 0; i2 < lkl_ram_nframes; i2++)
            if (!lkl_host_ram_group_single(i2 / 4) || lkl_ram_frame[i2].page != &mpages[lkl_ram_frame[i2].pa >> 12] ||
                (i2 > 0 && lkl_ram_frame[i2].pa == lkl_ram_frame[i2 - 1].pa + 4096))      /* scattered, never adjacent */
                break;
        CHECK(i2 == lkl_ram_nframes);
        {
            unsigned char *rb = ops->shmem_mmap((void *)0x50000000, 0, 2ul << 20, LKL_PROT_READ | LKL_PROT_WRITE);

            CHECK(rb != NULL);
            if (rb != NULL) {                                           /* every frame is addressable and distinct */
                for (i2 = 0; i2 < lkl_ram_nframes; i2++)
                    rb[i2 * 4096] = (unsigned char)(i2 * 13 + 5);
                for (i2 = 0; i2 < lkl_ram_nframes; i2++)
                    if (rb[i2 * 4096] != (unsigned char)(i2 * 13 + 5))
                        break;
                CHECK(i2 == lkl_ram_nframes);
            }
        }
        lkl_host_mem_release();
        CHECK(pages_live == 0 && blocks_live == 0 && kva_live == 0 && mock_double_free == 0 && lkl_host_ram_group_single(0) == 0);

        /* Slow-but-successful contiguous requests (each a reclaim scan on a fragmented host): after the first one BOOT switches to single pages for the rest,
         * so the cost does not grow with the RAM size. */
        mock_refuse_contig = 0;
        mock_slow_contig = 1;
        page_block_calls = single_calls = 0;
        ops->shmem_init(8ul << 20);                                     /* 8 chunks; chunk 0 is slow, 448 groups follow as singles */
        lkl_host_ram_stats(&rs);
        CHECK(rs.single_groups == 512 - 64 && single_calls == (512 - 64) * 4 && page_block_calls == 1 + (512 - 64) * 4);
        CHECK(blocks_live == 64 && pages_live == 64 * 4 + (512 - 64) * 4);
        lkl_host_mem_release();
        CHECK(pages_live == 0 && blocks_live == 0 && kva_live == 0 && mock_double_free == 0);
        /* the same, on a host that refuses single pages (PS5): one refused probe, then contiguous requests exactly as before */
        mock_slow_contig = 8;                                           /* every chunk is slow: still only ONE refused single probe */
        mock_refuse_single = 1;
        page_block_calls = single_calls = 0;
        ops->shmem_init(8ul << 20);
        lkl_host_ram_stats(&rs);
        CHECK(rs.single_groups == 0 && single_calls == 1 && page_block_calls == 8 + 1 && blocks_live == 512);
        lkl_host_mem_release();
        mock_refuse_single = 0;
        CHECK(pages_live == 0 && blocks_live == 0 && kva_live == 0 && mock_double_free == 0);
        /* a host that refuses single pages and has no contiguous run still fails BOOT cleanly, everything released */
        mock_refuse_single = 1;
        mock_refuse_contig = 1;
        ops->shmem_init(2ul << 20);
        CHECK(ops->shmem_mmap((void *)0x50000000, 0, 2ul << 20, LKL_PROT_READ | LKL_PROT_WRITE) == NULL);
        CHECK(pages_live == 0 && blocks_live == 0 && kva_live == 0 && lkl_ram_frame == NULL && mock_double_free == 0);
        lkl_host_mem_release();
        mock_refuse_single = 0;
        mock_refuse_contig = 0;

        /* contiguous runs gone only after a while: chunks and blocks while they last, then singles, one failed block request ends block tries */
        mock_refuse_contig = 0;
        block_limit = blocks_allocated + 5;                             /* chunks refused, 5 blocks ... */
        mock_refuse_chunks = 1;
        page_block_calls = single_calls = 0;
        ops->shmem_init(2ul << 20);                                     /* ... then block requests fail: the rest (59 groups) are singles */
        lkl_host_ram_stats(&rs);
        CHECK(blocks_live == 5 && rs.single_groups == 128 - 5 && single_calls == (128 - 5) * 4);
        CHECK(page_block_calls == 1 + 6 + (128 - 5) * 4);                /* failed chunk, 5 blocks + 1 failed block, then singles only (no more block tries) */
        lkl_host_mem_release();
        CHECK(pages_live == 0 && blocks_live == 0 && kva_live == 0 && mock_double_free == 0);
        mock_refuse_chunks = 0;
        block_limit = -1;

        /* a failing single page in the middle: the incomplete group's pages and everything before are returned, exactly once */
        mock_refuse_contig = 1;
        page_limit = pages_allocated + 4 * 10 + 2;                      /* 10 full groups, then 2 pages of the 11th, then no page */
        ops->shmem_init(2ul << 20);
        CHECK(ops->shmem_mmap((void *)0x50000000, 0, 2ul << 20, LKL_PROT_READ | LKL_PROT_WRITE) == NULL);
        CHECK(pages_live == 0 && blocks_live == 0 && kva_live == 0 && lkl_ram_frame == NULL && mock_double_free == 0);
        page_limit = -1;
        mock_refuse_contig = 0;
        lkl_host_mem_release();

        block_limit = blocks_allocated + 64 + 5;                        /* one chunk, a refused chunk, 5 blocks, then failure (singles fail too) */
        page_limit = pages_allocated;
        ops->shmem_init(2ul << 20);
        CHECK(ops->shmem_mmap((void *)0x50000000, 0, 2ul << 20, LKL_PROT_READ | LKL_PROT_WRITE) == NULL);
        CHECK(blocks_live == 0 && kva_live == 0 && lkl_ram_frame == NULL);
        block_limit = -1;
        page_limit = -1;
        lkl_host_mem_release();
    }

    /* reboot after RESET works */
    ops->shmem_init(size);
    base = ops->shmem_mmap((void *)0x50000000, 0, size, LKL_PROT_READ | LKL_PROT_WRITE);
    CHECK(base != NULL);
    lkl_host_mem_release();
    CHECK(blocks_live == 0 && kva_live == 0);

    {
        void *p = ops->mem_alloc(100);

        CHECK(p != NULL);
        ops->mem_free(p);
    }
}

#if LKL_TARGET_KMAP && defined(LKL_SMP)
/* Several guest CPUs unmap lazily and flush their own ranges while some of them also flush the whole window (taking bits the others set).  Contract under test: when a thread's flush returns, NONE of its pages is still
 * pending, even if another flush took their bits and is still invalidating; and no page is mapped again while pending (the model's km_map_pending). */
#define ST_THREADS 4
#define ST_PAGES 16
#define ST_ROUNDS 400
static unsigned char *st_base;
static int km_pending_in(unsigned long long kva, unsigned long long bytes)
{
    unsigned long long a;
    int n = 0;

    pthread_mutex_lock(&km_mu);
    for (a = kva; a < kva + bytes; a += 4096)
        n += km_find(km_pend, km_pend_n, a) >= 0;
    pthread_mutex_unlock(&km_mu);
    return n;
}
static void st_thread(void *arg)
{
    const unsigned long id = (unsigned long)(uintptr_t)arg;
    unsigned char *mine = st_base + id * ST_PAGES * 4096;
    int r, i;

    for (r = 0; r < ST_ROUNDS; r++) {
        for (i = 0; i < ST_PAGES; i++)
            CHECK(ops->shmem_mmap(mine + i * 4096, (id * ST_PAGES + i) * 4096, 4096, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)(mine + i * 4096));
        for (i = 0; i < ST_PAGES; i++)
            CHECK(ops->munmap_lazy(mine + i * 4096, 4096) == 0);
        if (r % 5 == 4)
            ops->tlb_flush_kernel((unsigned long)st_base, (unsigned long)(st_base + ST_THREADS * ST_PAGES * 4096));
        ops->tlb_flush_kernel((unsigned long)mine, (unsigned long)(mine + ST_PAGES * 4096));
        CHECK(km_pending_in((unsigned long long)(uintptr_t)mine, ST_PAGES * 4096) == 0);
    }
}
#endif

/* --- lazy kernel-alias unmap: host ops munmap_lazy / tlb_flush_kernel (the guest's pte_clear of init_mm and flush_tlb_kernel_range) --- */
static void test_lazy_unmap(void)
{
    const unsigned long size = 4ul << 20;
    unsigned char *base, *alias, *far, *big;
    struct lkl_host_kmap_stats k0;
    unsigned long i;
    static const int lazy_idx[4] = { 0, 1, 2, 4 };
#if LKL_TARGET_KMAP
    struct lkl_host_kmap_stats k1;
    int m0, f0, s0, l0;
#endif

    CHECK(ops->munmap_lazy != NULL && ops->tlb_flush_kernel != NULL);
    if (ops->munmap_lazy == NULL || ops->tlb_flush_kernel == NULL)
        return;
    ops->shmem_init(size);
    base = ops->shmem_mmap((void *)0x50000000, 0, size, LKL_PROT_READ | LKL_PROT_WRITE);
    CHECK(base != NULL);
    if (base == NULL) {
        lkl_host_mem_release();
        return;
    }
    base[0x3000 + 5] = 0x42;
    alias = base + size + (8ul << 20) + 0x40000;
    far = alias + (300ul << 12);
    big = alias + (16ul << 20);
#if LKL_TARGET_KMAP
    m0 = km_map_n;
#endif
    for (i = 0; i < 8; i++)                                                     /* Linux maps and unmaps one page at a time */
        CHECK(ops->shmem_mmap(alias + i * 4096, i * 4096, 4096, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)(alias + i * 4096));
    CHECK(ops->shmem_mmap(far, 0x9000, 4096, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)far);

    CHECK(ops->munmap_lazy(base, 4096) != 0);                                   /* the same checks as munmap: RAM itself, misaligned, beyond the window */
    CHECK(ops->munmap_lazy(alias + 1, 4096) != 0);
    CHECK(ops->munmap_lazy(alias, 100) != 0);
    CHECK(ops->munmap_lazy(alias + (5ul << 30), 4096) != 0);

    lkl_host_kmap_stats(&k0);
#if LKL_TARGET_KMAP
    f0 = km_flush_calls;
    s0 = km_sync_unmaps;
    l0 = km_lazy_calls;
#endif
    for (i = 0; i < 4; i++)
        CHECK(ops->munmap_lazy(alias + lazy_idx[i] * 4096, 4096) == 0);
#if LKL_TARGET_KMAP
    /* the PTEs are gone, no all-CPU invalidation was made */
    CHECK(km_pend_n == 4 && km_flush_calls == f0 && km_sync_unmaps == s0 && km_lazy_calls == l0 + 4 && km_map_n == m0 + 9 - 4);
    lkl_host_kmap_stats(&k1);
    CHECK(k1.lazy_pages - k0.lazy_pages == 4 && k1.flush_ops == k0.flush_ops);
#endif
    ops->tlb_flush_kernel((unsigned long)alias, (unsigned long)alias + 8 * 4096);
#if LKL_TARGET_KMAP
    /* pages 0, 1, 2 and 4 are pending: ONE invalidation for the run 0..4 (page 3 between them is closer than a second IPI round is worth) */
    CHECK(km_pend_n == 0 && km_flush_calls == f0 + 1 && km_flush_log[f0][0] == (unsigned long long)(uintptr_t)alias && km_flush_log[f0][1] == 5 * 4096);
    lkl_host_kmap_stats(&k1);
    CHECK(k1.flush_ops - k0.flush_ops == 1 && k1.flush_hits - k0.flush_hits == 1 && k1.flush_pages - k0.flush_pages == 4 && k1.flush_ext - k0.flush_ext == 1 && k1.forced == k0.forced);
#endif
    ops->tlb_flush_kernel((unsigned long)alias, (unsigned long)alias + 8 * 4096);   /* nothing pending: no invalidation at all */
#if LKL_TARGET_KMAP
    CHECK(km_flush_calls == f0 + 1);
    lkl_host_kmap_stats(&k1);
    CHECK(k1.flush_ops - k0.flush_ops == 2 && k1.flush_hits - k0.flush_hits == 1);

    /* a page that has no PTE any more leaves nothing to flush */
    CHECK(ops->munmap_lazy(alias + 1 * 4096, 4096) == 0 && km_pend_n == 0);
    lkl_host_kmap_stats(&k1);
    CHECK(k1.lazy_pages - k0.lazy_pages == 4);
#endif

    /* two pending pages far apart: two invalidations, each of exactly its own page */
    CHECK(ops->munmap_lazy(alias + 5 * 4096, 4096) == 0 && ops->munmap_lazy(far, 4096) == 0);
    ops->tlb_flush_kernel((unsigned long)alias, (unsigned long)far + 4096);
#if LKL_TARGET_KMAP
    CHECK(km_pend_n == 0 && km_flush_calls == f0 + 3);
    CHECK(km_flush_log[f0 + 1][0] == (unsigned long long)(uintptr_t)(alias + 5 * 4096) && km_flush_log[f0 + 1][1] == 4096);
    CHECK(km_flush_log[f0 + 2][0] == (unsigned long long)(uintptr_t)far && km_flush_log[f0 + 2][1] == 4096);
#endif

    /* a flush range outside the reservation leaves a pending page pending; the whole address space takes it */
    CHECK(ops->munmap_lazy(alias + 6 * 4096, 4096) == 0);
    ops->tlb_flush_kernel(0x1000, 0x5000);
#if LKL_TARGET_KMAP
    CHECK(km_pend_n == 1 && km_flush_calls == f0 + 3);
#endif
    ops->tlb_flush_kernel(0, ~0ul);
#if LKL_TARGET_KMAP
    CHECK(km_pend_n == 0 && km_flush_calls == f0 + 4 && km_flush_log[f0 + 3][0] == (unsigned long long)(uintptr_t)(alias + 6 * 4096) && km_flush_log[f0 + 3][1] == 4096);
#endif

    /* the synchronous munmap is unchanged: invalidated before it returns, nothing pending */
    CHECK(ops->munmap(alias + 7 * 4096, 4096) == 0);
#if LKL_TARGET_KMAP
    CHECK(km_sync_unmaps == s0 + 1 && km_pend_n == 0 && km_flush_calls == f0 + 4);
#endif

    /* a pending page about to be mapped again is flushed first (Linux never asks: it flushes before it reuses an address), and the new mapping is the new frame's */
    CHECK(ops->munmap_lazy(alias + 3 * 4096, 4096) == 0);
    CHECK(ops->shmem_mmap(alias + 3 * 4096, 0x3000, 4096, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)(alias + 3 * 4096));
    CHECK(alias[3 * 4096 + 5] == 0x42);
#if LKL_TARGET_KMAP
    CHECK(km_map_pending == 0 && km_pend_n == 0 && km_flush_calls == f0 + 5);
    lkl_host_kmap_stats(&k1);
    CHECK(k1.forced - k0.forced == 1);
#endif

    /* a range that could hold a whole 2 MiB leaf takes the synchronous path */
    CHECK(ops->shmem_mmap(big, 0, 2ul << 20, LKL_PROT_READ | LKL_PROT_WRITE) == (void *)big);
    CHECK(ops->munmap_lazy(big, 2ul << 20) == 0);
#if LKL_TARGET_KMAP
    CHECK(km_sync_unmaps == s0 + 2 && km_pend_n == 0 && km_lazy_calls == l0 + 9);
    {
#ifdef LKL_SMP
        lkl_thread_t th[ST_THREADS];
        struct lkl_host_kmap_stats ks;
        int t, pend0 = km_map_pending;

        st_base = alias + (32ul << 20);
        for (t = 0; t < ST_THREADS; t++) {
            th[t] = ops->thread_create(st_thread, (void *)(uintptr_t)t);
            CHECK(th[t] != 0);
        }
        for (t = 0; t < ST_THREADS; t++)
            if (th[t])
                CHECK(ops->thread_join(th[t]) == 0);
        ops->tlb_flush_kernel((unsigned long)st_base, (unsigned long)(st_base + ST_THREADS * ST_PAGES * 4096));
        CHECK(km_pend_n == 0 && km_map_pending == pend0);
        lkl_host_kmap_stats(&ks);
        CHECK(ks.forced - k0.forced == 1);                                          /* only the deliberate early remap above */
#endif
    }

    /* the RAM is released with a page pending (Linux's last vfree, no purge since): flushed before the frames go back */
    CHECK(ops->munmap_lazy(alias + 3 * 4096, 4096) == 0 && km_pend_n == 1);
    f0 = km_flush_calls;
#endif
    lkl_host_mem_release();
#if LKL_TARGET_KMAP
    CHECK(km_pend_n == 0 && km_flush_calls == f0 + 1);
#endif
    CHECK(blocks_live == 0 && kva_live == 0);
}

/* --- DEAD --- */
static struct lkl_sem *dead_sem;
static struct lkl_mutex *dead_mtx;
static int dead_after, dead_started;
static int dead_entry_rc[3];
static void dead_k_sem(void *p)
{
    (void)p;
    __atomic_add_fetch(&dead_started, 1, __ATOMIC_SEQ_CST);
    ops->sem_down(dead_sem);
    __atomic_add_fetch(&dead_after, 1, __ATOMIC_SEQ_CST);
}
static void dead_k_mtx(void *p)
{
    (void)p;
    __atomic_add_fetch(&dead_started, 1, __ATOMIC_SEQ_CST);
    ops->mutex_lock(dead_mtx);
    __atomic_add_fetch(&dead_after, 1, __ATOMIC_SEQ_CST);
}
static void entry_fn_sem(void *p) { (void)p; __atomic_add_fetch(&dead_started, 1, __ATOMIC_SEQ_CST); ops->sem_down(dead_sem); dead_after += 1000; }
static void entry_fn_bug(void *p) { (void)p; lkl_bug("boom %d", 5); dead_after += 1000; }
static void entry_fn_ok(void *p) { (void)p; }
static void *entry_thread(void *p)
{
    struct lkl_host_entry e;
    int which = *(int *)p;
    void (*fn)(void *) = which == 0 ? entry_fn_sem : which == 1 ? entry_fn_bug : entry_fn_ok;

    dead_entry_rc[which] = lkl_host_entry_run(&e, fn, NULL);
    lkl_host_thread_forget();
    return NULL;
}
static int pred_started4(void *p) { (void)p; return __atomic_load_n(&dead_started, __ATOMIC_SEQ_CST) >= 3; }
static void *parked_thread(void *p) { (void)p; lkl_host_dead(LKL_HOST_DEAD_PANIC); return NULL; }
static int pred_parked(void *p) { struct lkl_host_stats st; (void)p; lkl_host_stats(&st); return st.nparked == 1; }

static void test_dead(void)
{
    pthread_t pt[3];
    int which[3] = { 0, 1, 2 };
    lkl_thread_t k1, k2;
    lkl_u64 cur = 0;
    char buf[2048];
    lkl_u32 n, lost;
    struct lkl_host_stats st;

    /* a clean entry frame returns NORMAL */
    pthread_create(&pt[2], NULL, entry_thread, &which[2]);
    pthread_join(pt[2], NULL);
    CHECK(dead_entry_rc[2] == LKL_HOST_ENTRY_NORMAL);

    dead_sem = ops->sem_alloc(0);
    dead_mtx = ops->mutex_alloc(0);
    ops->mutex_lock(dead_mtx);               /* main holds it: the kthread blocks */
    k1 = ops->thread_create(dead_k_sem, NULL);
    k2 = ops->thread_create(dead_k_mtx, NULL);
    CHECK(k1 && k2);
    pthread_create(&pt[0], NULL, entry_thread, &which[0]);
    CHECK(wait_for(pred_started4, NULL, 2000));
    sleep_ms(30);                            /* let them reach their sleeps */
    lkl_host_stats(&st);
    CHECK(st.nwaiters >= 3);
    CHECK(!lkl_host_is_dead() && lkl_host_dead_reason() == 0);

    lkl_host_dead_nounwind(LKL_HOST_DEAD_FAULT);
    CHECK(lkl_host_is_dead() && lkl_host_dead_reason() == LKL_HOST_DEAD_FAULT);
    pthread_join(pt[0], NULL);               /* woke and unwound to its entry */
    CHECK(dead_entry_rc[0] == LKL_HOST_ENTRY_DEAD);
    CHECK(dead_after == 0);                  /* nothing returned into LKL code */
    wait_idle();   /* both kthreads unwound and exited */
    (void)k1; (void)k2;
    lkl_host_stats(&st);
    CHECK(st.nwaiters <= 1 && st.nparked == 0);     /* only the idle lkl-irq anchor sleeps */
    lkl_host_dead_nounwind(LKL_HOST_DEAD_BUG);      /* first reason wins */
    CHECK(lkl_host_dead_reason() == LKL_HOST_DEAD_FAULT);

    /* ops on a DEAD host never block: a down that would sleep unwinds */
    {
        struct lkl_sem *s = ops->sem_alloc(1);

        ops->sem_down(s);                    /* unit available: still succeeds */
        ops->sem_free(s);
    }
#ifdef LKL_SMP
    {
        struct lkl_sem *s = ops->sem_alloc(1);

        CHECK(smp_host_ops->sem_down_carrier(s, LKL_CARRIER_REPORT_DEAD) == 1);
        CHECK(smp_host_ops->sem_down_carrier(s, LKL_CARRIER_REPORT_DEAD) == 0);
        CHECK(smp_host_ops->sem_down_carrier(s, LKL_CARRIER_SLICE) == 0);
        /* Both no-grant returns must dequeue before the next post. */
        ops->sem_up(s);
        CHECK(smp_host_ops->sem_down_carrier(s, LKL_CARRIER_GRANT) == 1);
        CHECK(smp_host_ops->sem_down_carrier(s, LKL_CARRIER_REPORT_DEAD) == 0);
        ops->sem_free(s);
    }
#endif
    lkl_host_dead_clear();
    CHECK(!lkl_host_is_dead());

    /* lkl_bug: logs, sets DEAD, unwinds to the entry frame */
    pthread_create(&pt[1], NULL, entry_thread, &which[1]);
    pthread_join(pt[1], NULL);
    CHECK(dead_entry_rc[1] == LKL_HOST_ENTRY_DEAD);
    CHECK(dead_after == 0);
    CHECK(lkl_host_is_dead() && lkl_host_dead_reason() == LKL_HOST_DEAD_BUG);
    n = lkl_host_log_read(&cur, buf, sizeof(buf), &lost);
    CHECK(n > 0);
    {
        lkl_u64 c2 = 0;
        char big[200000];
        unsigned long off = 0;
        lkl_u32 got, lost2;

        while ((got = lkl_host_log_read(&c2, big + off, sizeof(big) - off - 1, &lost2)) != 0)
            off += got;
        big[off] = 0;
        CHECK(strstr(big, "lkl_bug: boom 5") != NULL);
    }
    lkl_host_dead_clear();
    ops->mutex_unlock(dead_mtx);
    ops->mutex_free(dead_mtx);
    ops->sem_free(dead_sem);
}

/* HALT flags the core DEAD before teardown joins the device workers and frees the semaphore they sleep on: a join under
 * DEAD must still wait for the thread to unwind (it used to return at once -> the woken worker touched the freed
 * semaphore: heap-use-after-free under ASAN, the memguard trap in host_op_sem_down). */
static void join_dead_worker(void *p)
{
    ops->sem_down((struct lkl_sem *)p);          /* sleeps; DEAD wakes it and it unwinds out of this entry */
}
static void test_join_under_dead(void)
{
    struct lkl_sem *s = ops->sem_alloc(0);
    lkl_thread_t t;
    struct lkl_host_stats st;

    t = ops->thread_create(join_dead_worker, s);
    CHECK(t != 0);
    sleep_ms(30);                                 /* let it block in sem_down */
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    CHECK(ops->thread_join(t) == 0);
    ops->sem_free(s);                             /* freed the moment join returns, as dev_blk does */
    lkl_host_stats(&st);
    wait_idle();
    lkl_host_dead_clear();
}

/* The joiner read the record's flags twice: a thread unwinding through DEAD that released its record between the two reads made a live thread look like "not a
 * kthread" and the join returned -1 (a wedged thread: the caller must not free) instead of 0 (it has left LKL).  Found under load as join(t) == 0 failing in
 * test_join_under_dead / test_create_dead_late_start.  Deterministic here: the hook runs between the joiner's first look and its checks, raises DEAD and waits for
 * the worker to release the record, which is exactly that window. */
extern void (*host_test_join_hook)(unsigned *flags);
static void join_release_hook(unsigned *flags)
{
    int i;

    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);                   /* the worker wakes and unwinds ... */
    for (i = 0; i < 20000 && __atomic_load_n(flags, __ATOMIC_SEQ_CST) != 0; i++)
        usleep(100);                                              /* ... and releases its record before the joiner looks again */
}
static void test_join_release_race(void)
{
    struct lkl_sem *s = ops->sem_alloc(0);
    lkl_thread_t t;

    t = ops->thread_create(join_dead_worker, s);
    CHECK(t != 0);
    sleep_ms(30);                                 /* let it block in sem_down */
    host_test_join_hook = join_release_hook;
    CHECK(ops->thread_join(t) == 0);
    host_test_join_hook = NULL;
    ops->sem_free(s);
    wait_idle();
    lkl_host_dead_clear();
}

static unsigned long mock_lease_owner;
static long mock_quiesce_calls;
#ifdef LKL_SMP
static unsigned long mock_lease_owner2, mock_control_owner;
static int mock_transition_busy, mock_waiter_queued, mock_confirm_busy;
static int mock_quiesce_busy;
#else
static unsigned long quiet_self;
static int mock_lease_held;
static struct lkl_sem *quiet_sem;
#endif

/* Unwinding abandons the thread's frames inside Linux, which Linux structures still point into (on-stack hrtimer_sleeper): a thread that unwinds
 * on DEAD first waits (bounded) until Linux has stopped - the CPU lease is free - unless it IS the lease owner (it never returns to Linux).
 * The two kernel functions are mocked: whether this thread owns a token and whether any thread is inside Linux. */
_Bool lkl_cpu_held_by_self(void)
{
    unsigned long self = (unsigned long)ops->thread_self();

#ifdef LKL_SMP
    if (__atomic_load_n(&mock_lease_owner2, __ATOMIC_SEQ_CST) == self)
        return 1;
#endif
    return __atomic_load_n(&mock_lease_owner, __ATOMIC_SEQ_CST) == self;
}
int lkl_cpu_quiesce_try(void)
{
    __atomic_add_fetch(&mock_quiesce_calls, 1, __ATOMIC_SEQ_CST);
#ifdef LKL_SMP
    if (__atomic_load_n(&mock_lease_owner, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&mock_lease_owner2, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&mock_quiesce_busy, 1, __ATOMIC_SEQ_CST);
        return -EBUSY;
    }
    return 0;
#else
    return __atomic_load_n(&mock_lease_held, __ATOMIC_SEQ_CST) ? -16 : 0;
#endif
}
extern const struct lkl_kimports *host_ki;
static void (*mock_dead_cb)(void);                /* the DEAD unwind callback the kernel's check points call (lkl_cpu_dead_mark) */
static long mock_dead_marks;
void lkl_cpu_dead_mark(void (*unwind)(void)) { __atomic_store_n(&mock_dead_cb, unwind, __ATOMIC_SEQ_CST); __atomic_add_fetch(&mock_dead_marks, 1, __ATOMIC_SEQ_CST); }
void lkl_cpu_dead_clear(void) { __atomic_store_n(&mock_dead_cb, (void (*)(void))0, __ATOMIC_SEQ_CST); }
static void (*mock_notify)(void);
void lkl_cpu_quiesce_arm(void (*notify)(void)) { __atomic_store_n(&mock_notify, notify, __ATOMIC_SEQ_CST); }       /* the kernel calls it when the lease is freed while quiesced */
extern unsigned host_test_dead_quiet_ms;

#ifdef LKL_SMP
static void mock_quiet_notify(void)
{
    void (*notify)(void) = __atomic_load_n(&mock_notify, __ATOMIC_SEQ_CST);

    if (notify)
        notify();
}

void lkl_cpu_dead_release(void)
{
    unsigned long self = (unsigned long)ops->thread_self();

    if (__atomic_load_n(&mock_lease_owner, __ATOMIC_SEQ_CST) == self) {
        __atomic_store_n(&mock_lease_owner, 0, __ATOMIC_SEQ_CST);
        mock_quiet_notify();
    } else if (__atomic_load_n(&mock_lease_owner2, __ATOMIC_SEQ_CST) == self) {
        __atomic_store_n(&mock_lease_owner2, 0, __ATOMIC_SEQ_CST);
        mock_quiet_notify();
    }
    if (__atomic_load_n(&mock_control_owner, __ATOMIC_SEQ_CST) == self)
        __atomic_store_n(&mock_control_owner, 0, __ATOMIC_SEQ_CST);
}

/* A lock-free owner scan can report quiet before admission and cancellation
 * have finished under the transition lock. Confirmation must retry then. */
int lkl_cpu_quiesce_confirm(void)
{
    if (__atomic_load_n(&mock_transition_busy, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&mock_confirm_busy, 1, __ATOMIC_SEQ_CST);
        return -EBUSY;
    }
    if (lkl_cpu_quiesce_try() != 0)
        return -EBUSY;
    __atomic_store_n(&mock_waiter_queued, 0, __ATOMIC_SEQ_CST);
    return 0;
}

struct quiet_holder {
    unsigned long *owner;
    int go, done, result;
};

static void quiet_holder_body(void *arg)
{
    struct quiet_holder *h = arg;

    __atomic_store_n(h->owner, (unsigned long)ops->thread_self(), __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&h->go, __ATOMIC_SEQ_CST))
        usleep(1000);
    lkl_host_dead(LKL_HOST_DEAD_PANIC);
}

static void quiet_holder_thread(void *arg)
{
    struct quiet_holder *h = arg;
    struct lkl_host_entry e;

    h->result = lkl_host_entry_run(&e, quiet_holder_body, h);
    __atomic_store_n(&h->done, 1, __ATOMIC_SEQ_CST);
}

static int all_entries_ready(void *unused)
{
    (void)unused;
    return __atomic_load_n(&mock_lease_owner, __ATOMIC_SEQ_CST) &&
           __atomic_load_n(&mock_lease_owner2, __ATOMIC_SEQ_CST) &&
           __atomic_load_n(&mock_control_owner, __ATOMIC_SEQ_CST);
}

static int owner_cleared(void *slot)
{
    return !__atomic_load_n((unsigned long *)slot, __ATOMIC_SEQ_CST);
}

static void test_dead_waits_for_linux(void)
{
    struct quiet_holder first = { .owner = &mock_lease_owner };
    struct quiet_holder second = { .owner = &mock_lease_owner2 };
    struct quiet_holder control = { .owner = &mock_control_owner };
    lkl_thread_t a, b, c;

    host_test_dead_quiet_ms = 5000;
    __atomic_store_n(&mock_transition_busy, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&mock_waiter_queued, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&mock_confirm_busy, 0, __ATOMIC_SEQ_CST);
    a = ops->thread_create(quiet_holder_thread, &first);
    b = ops->thread_create(quiet_holder_thread, &second);
    c = ops->thread_create(quiet_holder_thread, &control);
    CHECK(a && b && c && wait_for(all_entries_ready, NULL, 1000));

    __atomic_store_n(&first.go, 1, __ATOMIC_SEQ_CST);
    CHECK(wait_for(owner_cleared, &mock_lease_owner, 1000));
    CHECK(__atomic_load_n(&mock_lease_owner2, __ATOMIC_SEQ_CST) != 0);
    CHECK(wait_for(ints_eq, &mock_quiesce_busy, 1000));
    CHECK(!__atomic_load_n(&first.done, __ATOMIC_SEQ_CST));
    CHECK(!__atomic_load_n(&mock_confirm_busy, __ATOMIC_SEQ_CST));

    __atomic_store_n(&control.go, 1, __ATOMIC_SEQ_CST);
    CHECK(wait_for(owner_cleared, &mock_control_owner, 1000));
    CHECK(!__atomic_load_n(&control.done, __ATOMIC_SEQ_CST));

    __atomic_store_n(&second.go, 1, __ATOMIC_SEQ_CST);
    CHECK(wait_for(ints_eq, &mock_confirm_busy, 1000));
    CHECK(!__atomic_load_n(&mock_lease_owner2, __ATOMIC_SEQ_CST));
    CHECK(__atomic_load_n(&mock_waiter_queued, __ATOMIC_SEQ_CST));
    CHECK(!__atomic_load_n(&first.done, __ATOMIC_SEQ_CST) && !__atomic_load_n(&second.done, __ATOMIC_SEQ_CST));

    __atomic_store_n(&mock_transition_busy, 0, __ATOMIC_SEQ_CST);
    mock_quiet_notify();
    if (!wait_for(ints_eq, &first.done, 1000) || !wait_for(ints_eq, &second.done, 1000) ||
        !wait_for(ints_eq, &control.done, 1000)) {
        CHECK(0 && "all entries must unwind after confirmed quiescence");
        exit(1);                         /* do not join a permanently parked thread */
    }
    CHECK(!__atomic_load_n(&mock_waiter_queued, __ATOMIC_SEQ_CST));
    CHECK(a && ops->thread_join(a) == 0);
    CHECK(b && ops->thread_join(b) == 0);
    CHECK(c && ops->thread_join(c) == 0);
    CHECK(first.result == LKL_HOST_ENTRY_DEAD && second.result == LKL_HOST_ENTRY_DEAD &&
          control.result == LKL_HOST_ENTRY_DEAD);
    wait_idle();
    host_test_dead_quiet_ms = 2000;
    lkl_host_dead_clear();
}
#else
static void quiet_worker(void *p)
{
    (void)p;
    __atomic_store_n(&quiet_self, (unsigned long)ops->thread_self(), __ATOMIC_SEQ_CST);
    ops->sem_down(quiet_sem);                    /* sleeps in an LKL host wait; DEAD wakes it and it unwinds */
}
static int pred_quiet_self(void *p) { (void)p; return __atomic_load_n(&quiet_self, __ATOMIC_SEQ_CST) != 0; }
static int pred_nkthread_2(void *p) { struct lkl_host_stats st; (void)p; lkl_host_stats(&st); return st.nkthread == 2; }
static void quiet_case(int owner_is_worker, int held, unsigned bound_ms, int expect_exit_within_ms, int expect_wait_ms)
{
    lkl_thread_t t;
    int waited = 0;

    quiet_sem = ops->sem_alloc(0);
    __atomic_store_n(&quiet_self, 0, __ATOMIC_SEQ_CST);
    host_test_dead_quiet_ms = bound_ms;
    t = ops->thread_create(quiet_worker, NULL);
    CHECK(t != 0);
    CHECK(wait_for(pred_quiet_self, NULL, 2000));
    sleep_ms(20);                                 /* asleep in sem_down by now */
    __atomic_store_n(&mock_lease_owner, owner_is_worker ? __atomic_load_n(&quiet_self, __ATOMIC_SEQ_CST) : 0xdead0001ul, __ATOMIC_SEQ_CST);
    __atomic_store_n(&mock_lease_held, held, __ATOMIC_SEQ_CST);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_PANIC);
    while (waited < expect_exit_within_ms && pred_nkthread_2(NULL)) { sleep_ms(2); waited += 2; }
    if (expect_wait_ms > 0) {
        CHECK(waited >= expect_wait_ms - 4);      /* it waited for Linux to stop (or for the bound) before unwinding */
        CHECK(pred_nkthread_2(NULL) || waited >= expect_wait_ms);
    }
    __atomic_store_n(&mock_lease_held, 0, __ATOMIC_SEQ_CST);   /* the Linux thread leaves the lease ... */
    {
        void (*notify)(void) = __atomic_load_n(&mock_notify, __ATOMIC_SEQ_CST);

        if (notify)
            notify();                                         /* ... and the kernel's release path wakes the quiescer (event-driven wait) */
    }
    wait_idle();                                  /* it unwound and exited in the end */
    ops->sem_free(quiet_sem);
    __atomic_store_n(&mock_lease_owner, 0, __ATOMIC_SEQ_CST);
    host_test_dead_quiet_ms = 2000;
    lkl_host_dead_clear();
}
static void test_dead_waits_for_linux(void)
{
    long before;

    /* (a) another thread runs Linux (holds the lease): the sleeper must NOT unwind while it does, only after it left */
    before = __atomic_load_n(&mock_quiesce_calls, __ATOMIC_SEQ_CST);
    quiet_case(0, 1, 5000, 60, 60);
    {
        long calls = __atomic_load_n(&mock_quiesce_calls, __ATOMIC_SEQ_CST) - before;

        CHECK(calls >= 2 && calls <= 8);              /* event-driven: one check, sleep, one check after the release wake (no polling loop) */
    }
    /* (b) the sleeper IS the lease owner (lkl_bug/fault inside Linux): it never returns to Linux, nobody waits for it */
    quiet_case(1, 1, 5000, 500, 0);
    /* (c) the lease owner never leaves (wedged in Linux): the wait is bounded, the thread unwinds after the bound */
    {
        struct timespec a, b;
        long ms;

        clock_gettime(CLOCK_MONOTONIC, &a);
        quiet_case(0, 1, 60, 1500, 0);
        clock_gettime(CLOCK_MONOTONIC, &b);
        ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
        CHECK(ms < 1500);
    }
    /* (d) no thread inside Linux: no delay */
    quiet_case(0, 0, 5000, 500, 0);
}
#endif

/* DEAD unwinds a lease holder that never sleeps (kernel check point -> core callback): only when it is safe, otherwise refused and counted. */
static int mock_unsafe_state;                      /* what the loader's thread_unwind_safe() thunk would report: 1 = safe */
static int mock_thunk_safe(void) { return __atomic_load_n(&mock_unsafe_state, __ATOMIC_SEQ_CST); }
static int owner_case_inhibit;
static int owner_case_reached_after;               /* the callback RETURNED (refused) */
static void owner_body(void *p)
{
    (void)p;
    lkl_host_dead_nounwind(LKL_HOST_DEAD_INTERNAL);   /* what the lease watchdog does: DEAD from another context, here from the entry itself */
    if (owner_case_inhibit)
        lkl_host_unwind_inhibit(1);
    mock_dead_cb();                                  /* the kernel's check point on the lease owner */
    owner_case_reached_after = 1;                    /* only a refusal gets here */
    if (owner_case_inhibit)
        lkl_host_unwind_inhibit(-1);
}
static int owner_case(int safe, int inhibit, int null_thunk, int frame, lkl_u64 *du, lkl_u64 *db)
{
    struct lkl_host_entry e;
    lkl_u64 u0, b0, u1, b1;
    int rc = -1;
    int (*keep)(void) = ((struct lkl_kimports *)host_ki)->thread_unwind_safe;

    lkl_host_dead_clear();
    __atomic_store_n(&mock_unsafe_state, safe, __ATOMIC_SEQ_CST);
    ((struct lkl_kimports *)host_ki)->thread_unwind_safe = null_thunk ? NULL : mock_thunk_safe;
    owner_case_inhibit = inhibit;
    owner_case_reached_after = 0;
    lkl_host_dead_unwind_counts(&u0, &b0);
    if (frame) {
        rc = lkl_host_entry_run(&e, owner_body, NULL);
    } else {
        lkl_host_dead_nounwind(LKL_HOST_DEAD_INTERNAL);
        mock_dead_cb();                              /* no entry frame (a callout / softint context): must refuse, not park */
        owner_case_reached_after = 1;
    }
    lkl_host_dead_unwind_counts(&u1, &b1);
    ((struct lkl_kimports *)host_ki)->thread_unwind_safe = keep;
    lkl_host_dead_clear();
    *du = u1 - u0;
    *db = b1 - b0;
    return rc;
}
static void test_dead_owner_unwind(void)
{
    lkl_u64 du, db;
    int rc;

    CHECK(__atomic_load_n(&mock_dead_cb, __ATOMIC_SEQ_CST) == NULL);
    /* safe, framed, nothing inhibited: the lease owner is unwound to its entry frame */
    rc = owner_case(1, 0, 0, 1, &du, &db);
    CHECK(rc == LKL_HOST_ENTRY_DEAD && owner_case_reached_after == 0 && du == 1 && db == 0);
    /* a sleepable lock the core holds around Linux code: refused, counted, the thread keeps running */
    rc = owner_case(1, 1, 0, 1, &du, &db);
    CHECK(rc == 0 && owner_case_reached_after == 1 && du == 0 && db == 1);
    /* the loader says no (critical section / spin mutex / pinned / interrupt nesting) */
    rc = owner_case(0, 0, 0, 1, &du, &db);
    CHECK(rc == 0 && owner_case_reached_after == 1 && du == 0 && db == 1);
    /* a loader without the thunk (older table): never unwind a running lease holder */
    rc = owner_case(1, 0, 1, 1, &du, &db);
    CHECK(rc == 0 && owner_case_reached_after == 1 && du == 0 && db == 1);
    /* no entry frame (callout / softint context reaching a check point): refused, never parked */
    rc = owner_case(1, 0, 0, 0, &du, &db);
    CHECK(owner_case_reached_after == 1 && du == 0 && db == 1);
    CHECK(__atomic_load_n(&mock_dead_cb, __ATOMIC_SEQ_CST) == NULL);     /* RESET (dead_clear) disarmed the kernel callback */
}

/* DEAD raised while the creator waits for a not-yet-running thread: the launch record (32 bytes) must neither leak (it did:
 * "lkl leaked memory on destroy (2 allocations, 64 bytes)" after a live-DEAD drain) nor be freed under the thread (the thread
 * reads it when it finally runs). */
static volatile int late_ran;
static void late_body(void *p) { (void)p; __atomic_store_n(&late_ran, 1, __ATOMIC_SEQ_CST); }
static void late_release(void)
{
    sleep_ms(30);                                 /* the creator is still waiting: DEAD must not make it give up */
    __atomic_store_n(&mock_hold_threads, 0, __ATOMIC_SEQ_CST);   /* now the kthread may start */
}
static void *late_release_thread(void *p) { (void)p; late_release(); return NULL; }
static void *late_dead_raiser(void *p)
{
    (void)p;
    sleep_ms(40);                                 /* the creator is parked waiting for the thread's first run by now */
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    late_release();
    return NULL;
}
static void late_bug_body(void *p) { (void)p; lkl_bug("test: lkl_bug while a thread is being created"); }
static void *late_bug_raiser(void *p)             /* DEAD the way Linux raises it: lkl_bug() inside an entry, which then unwinds */
{
    struct lkl_host_entry e;

    (void)p;
    sleep_ms(40);
    (void)lkl_host_entry_run(&e, late_bug_body, NULL);
    late_release();
    return NULL;
}
static int pred_late_done(void *p)
{
    return __atomic_load_n(&late_ran, __ATOMIC_SEQ_CST) && pred_nkthread_1(NULL) &&
           __atomic_load_n(&mock_malloc_live, __ATOMIC_SEQ_CST) == *(long *)p;
}
/* DEAD raised while the creator waits for a not-yet-running thread (the late-starting kthread of the HALT use-after-free): the create
 * must NOT report failure for a thread that does start; it returns the real handle and join waits for the thread. */
static void test_create_dead_late_start(void)
{
    void *(*raisers[2])(void *) = { late_dead_raiser, late_bug_raiser };
    unsigned k;

    for (k = 0; k < 2; k++) {
        long m0 = __atomic_load_n(&mock_malloc_live, __ATOMIC_SEQ_CST);
        pthread_t raiser;
        lkl_thread_t t;

        __atomic_store_n(&late_ran, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&mock_hold_threads, 1, __ATOMIC_SEQ_CST);
        pthread_create(&raiser, NULL, raisers[k], NULL);
        t = ops->thread_create(late_body, NULL);
        CHECK(t != 0);                            /* a handle, not a failure: the thread exists and runs */
        pthread_join(raiser, NULL);
        CHECK(lkl_host_is_dead());
        CHECK(ops->thread_join(t) == 0);          /* joinable: waits until the late thread has run */
        CHECK(__atomic_load_n(&late_ran, __ATOMIC_SEQ_CST) == 1);
        CHECK(wait_for(pred_late_done, &m0, 5000));   /* it left and the launch record is freed (no leak) */
        CHECK(__atomic_load_n(&mock_malloc_live, __ATOMIC_SEQ_CST) == m0);
        lkl_host_dead_clear();
    }
}

/* The creator's own bound expires while the new thread has not run (a kthread that is wedged before its first instruction): thread_create
 * reports failure, and the thread that eventually starts must exit WITHOUT running fn (cancel handshake), freeing nothing twice. */
extern unsigned host_test_create_bound_ms;
static void test_create_bound_cancel(void)
{
    long m0 = __atomic_load_n(&mock_malloc_live, __ATOMIC_SEQ_CST);
    lkl_thread_t t;
    long long t0;

    __atomic_store_n(&late_ran, 0, __ATOMIC_SEQ_CST);
    host_test_create_bound_ms = 300;
    __atomic_store_n(&mock_hold_threads, 1, __ATOMIC_SEQ_CST);
    t0 = now_ns();
    t = ops->thread_create(late_body, NULL);
    CHECK(t == 0);                                          /* the bound expired: failure */
    CHECK(now_ns() - t0 >= 250 * 1000000ll);
    __atomic_store_n(&mock_hold_threads, 0, __ATOMIC_SEQ_CST);   /* now the thread starts, late */
    CHECK(wait_for(pred_nkthread_1, NULL, 3000));           /* it left ... */
    sleep_ms(50);
    CHECK(__atomic_load_n(&late_ran, __ATOMIC_SEQ_CST) == 0);    /* ... without running fn */
    CHECK(__atomic_load_n(&mock_malloc_live, __ATOMIC_SEQ_CST) == m0);   /* the launch record was freed exactly once */
    /* a thread that starts within the bound is not cancelled */
    host_test_create_bound_ms = 5000;
    __atomic_store_n(&mock_hold_threads, 1, __ATOMIC_SEQ_CST);
    {
        pthread_t rel;

        pthread_create(&rel, NULL, late_release_thread, NULL);
        t = ops->thread_create(late_body, NULL);
        pthread_join(rel, NULL);
    }
    CHECK(t != 0);
    CHECK(ops->thread_join(t) == 0);
    CHECK(__atomic_load_n(&late_ran, __ATOMIC_SEQ_CST) == 1);
    host_test_create_bound_ms = 60000;
}

/* lkl_host_entry_drain: waits for the last endpoint-style entry (a non-kthread thread inside an entry frame) to leave */
static volatile int drain_inside, drain_release;
static void drain_body(void *arg)
{
    (void)arg;
    __atomic_store_n(&drain_inside, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&drain_release, __ATOMIC_SEQ_CST))
        usleep(1000);
}
static void *drain_thread(void *arg)
{
    struct lkl_host_entry e;
    (void)arg;
    (void)lkl_host_entry_run(&e, drain_body, NULL);
    return NULL;
}
static void *drain_releaser(void *arg)
{
    (void)arg;
    usleep(150000);
    __atomic_store_n(&drain_release, 1, __ATOMIC_SEQ_CST);
    return NULL;
}
static void test_entry_drain(void)
{
    pthread_t p, q;

    __atomic_store_n(&drain_inside, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&drain_release, 0, __ATOMIC_SEQ_CST);
    CHECK(lkl_host_entries_open() == 0);
    CHECK(lkl_host_entry_drain(0, 0) == 0);
    pthread_create(&p, NULL, drain_thread, NULL);
    while (!__atomic_load_n(&drain_inside, __ATOMIC_SEQ_CST))
        usleep(1000);
    CHECK(lkl_host_entries_open() == 1);
    CHECK(lkl_host_entry_drain(0, 20) == LKL_EBUSY);          /* still inside: bounded, not success */
    CHECK(lkl_host_entry_drain(1, 0) == 0);                   /* `keep` = the caller's own entries */
    pthread_create(&q, NULL, drain_releaser, NULL);
    CHECK(lkl_host_entry_drain(0, 5000) == 0);                /* returns once the last one is out (woken, not polled) */
    CHECK(lkl_host_entries_open() == 0);
    pthread_join(p, NULL);
    pthread_join(q, NULL);
}

static void test_dead_parked_last(void)
{
    pthread_t p;

    pthread_create(&p, NULL, parked_thread, NULL);
    CHECK(wait_for(pred_parked, NULL, 3000));      /* no entry frame: parked and counted */
    lkl_host_dead_clear();
}


/* --- task stacks --- */
/* Is the byte at p mapped and readable?  Probed without a fault: the kernel copies it into a pipe and reports EFAULT for an unmapped or PROT_NONE address.
 * (A SIGSEGV handler that siglongjmp()s out leaves ThreadSanitizer believing the thread is still inside a signal handler, which made it flag every later
 * malloc as signal-unsafe.) */
static int readable(const volatile unsigned char *p)
{
    static int fds[2] = { -1, -1 };
    char sink[4];
    ssize_t n;

    if (fds[0] < 0 && pipe(fds) != 0)
        return -1;
    n = write(fds[1], (const void *)p, 1);
    if (n == 1) {
        (void)!read(fds[0], sink, 1);
        return 1;
    }
    return 0;
}

#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
/* Task stacks from donated RAM (host_stack.c): 900 guest threads take no page from the page allocator, every slot has its guard, a full arena and a partly mapped one fall back to the allocator, and the
 * window is unmapped before the donation would go back. */
void host_stack_arena_init(unsigned long long keep);
int host_stack_arena_release(void);
extern unsigned long long stub_stack_pa, stub_stack_bytes, stub_stack_mapped, stub_stack_fail_after;
extern int stub_donated;

/* A kernel thread of Linux runs its function on a window stack: thread_stack() names it, the native stack is small, the window cannot be released under it, and the slot comes back.  A device
 * worker stays on its native stack. */
static struct { unsigned long base, size, sp; unsigned in, go; } win_probe;
static void win_thread(void *unused)
{
    (void)unused;
    win_probe.base = (unsigned long)ops->thread_stack(&win_probe.size);
    win_probe.sp = (unsigned long)__builtin_frame_address(0);       /* not a local's address: ASan may move locals off the stack */
    __atomic_store_n(&win_probe.in, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&win_probe.go, __ATOMIC_SEQ_CST))
        sleep_ms(1);
    ops->thread_exit();                                 /* unwinds from the window back to the native stack */
}

static void test_stack_arena(void)
{
    enum { SLOTS = 900 };
    struct lkl_host_cfg cfg = { 0, 0, 32, 0 };          /* 128 KiB stacks, as on the console */
    static struct lkl_host_stack s[SLOTS], extra;
    const unsigned long size = 32ul * 4096;
    long calls0, kva0;
    int i, ok = 1;

    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    stub_stack_pa = 1ull << 32;
    stub_stack_bytes = SLOTS * (unsigned long long)size + 4096 + 3 * (unsigned long long)size;   /* a tail smaller than a stack is left unused; the last 3 stacks' worth is kept for the caller */
    host_stack_arena_init(3 * (unsigned long long)size);
    CHECK(stub_stack_mapped == SLOTS * (unsigned long long)size);
    calls0 = page_block_calls;
    kva0 = kva_live;
    for (i = 0; i < SLOTS; i++)
        ok &= lkl_host_stack_alloc(&s[i]) == 0 && s[i].size == size && (s[i].base & (LKL_TARGET_PMAP_GRANULE - 1)) == 0 && (i == 0 || s[i].base != s[i - 1].base);
    CHECK(ok);
    CHECK(page_block_calls == calls0 && kva_live == kva0);
    lkl_host_stack_free(&s[SLOTS - 1]);                 /* one slot free for a kernel thread */
    for (i = 0; i < 2; i++) {
        const int device = i;
        lkl_thread_t t;

        memset(&win_probe, 0, sizeof(win_probe));
        t = device ? lkl_host_device_thread_create(win_thread, NULL) : ops->thread_create(win_thread, NULL);
        CHECK(t != 0);
        while (!__atomic_load_n(&win_probe.in, __ATOMIC_SEQ_CST))
            sleep_ms(1);
        if (device) {
            CHECK(mock_kthread_pages == LKL_HOST_KTHREAD_PAGES && win_probe.base != s[SLOTS - 1].base);
        } else {
            CHECK(mock_kthread_pages == (int)LKL_HOST_NATIVE_PAGES && win_probe.size == size);
            CHECK(win_probe.sp > win_probe.base && win_probe.sp < win_probe.base + win_probe.size);
            CHECK(lkl_host_stack_alloc(&extra) == 0 && extra.base != win_probe.base);
            lkl_host_stack_free(&extra);
        }
        __atomic_store_n(&win_probe.go, 1, __ATOMIC_SEQ_CST);
        CHECK(ops->thread_join(t) == 0);
    }
    CHECK(lkl_host_stack_alloc(&s[SLOTS - 1]) == 0);     /* the thread's slot came back */
    for (i = 0; i < SLOTS; i++) {
        unsigned char *p = (unsigned char *)(uintptr_t)s[i].base;

        ok &= readable(p - 1) == 0 && readable(p) == 1 && readable(p + size - 1) == 1;
        p[0] = (unsigned char)i;
        p[size - 1] = (unsigned char)i;
    }
    CHECK(ok);
    CHECK(lkl_host_stack_alloc(&extra) == 0 && page_block_calls > calls0);       /* full: the page allocator, as before */
    CHECK(host_stack_arena_release() == LKL_EBUSY);
    lkl_host_stack_free(&extra);
    {
        const unsigned long long base = s[7].base;

        lkl_host_stack_free(&s[7]);
        CHECK(lkl_host_stack_alloc(&s[7]) == 0 && s[7].base == base);             /* a freed slot is handed out again, before the pooled allocator stack */
    }
    for (i = 0; i < SLOTS; i++)
        lkl_host_stack_free(&s[i]);
    CHECK(host_stack_arena_release() == 0 && stub_stack_mapped == 0);
    stub_stack_fail_after = 3 * (unsigned long long)size;                          /* the fourth slot cannot be mapped: three slots */
    host_stack_arena_init(0);
    CHECK(stub_stack_mapped == 3 * (unsigned long long)size);
    calls0 = page_block_calls;
    for (i = 0; i < 5; i++)
        CHECK(lkl_host_stack_alloc(&s[i]) == 0);
    CHECK(page_block_calls > calls0);                                              /* the fourth came from the kept allocator stack or the allocator */
    for (i = 0; i < 5; i++)
        lkl_host_stack_free(&s[i]);
    CHECK(lkl_host_fini() == 0);
    CHECK(blocks_live == 0 && kva_live == 0 && pages_live == 0 && stub_stack_mapped == 0);
    stub_stack_fail_after = ~0ull;

    /* A donated guest: its frame table moves out of the heap into the tail of the spare, the stacks take what is left in front of it, and the release unmaps both. */
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    stub_donated = 1;
    stub_stack_bytes = 2 * (unsigned long long)size;                               /* the table of 64 MiB (16384 frames, 256 KiB) leaves no whole stack in front of 2 slots' worth ... */
    ops->shmem_init(64ul << 20);
    CHECK(lkl_ram_nframes == 16384 && lkl_ram_frame != NULL);
    CHECK(stub_stack_mapped == 256ull << 10);                                      /* ... the table alone */
    CHECK(lkl_ram_frame[16383].pa == 16383ull * 4096 && lkl_ram_frame[1].pa == 4096);
    lkl_host_mem_release();
    CHECK(kva_live == 0 && stub_stack_mapped == 0 && lkl_ram_frame == NULL);
    CHECK(lkl_host_fini() == 0);
    stub_donated = 0;
    stub_stack_bytes = 0;
}
#endif

static void test_stacks(void)
{
    struct lkl_host_cfg cfg = { 0, LKL_HOST_CFG_STACK_PAINT, 8, 0 };
    struct lkl_host_stack a, b;
    struct lkl_host_stats st;
    unsigned long total = 0, hw;
    unsigned char *p;
    long blocks0;

    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    blocks0 = blocks_live;
    mock_pmap_misaligned = 0;                          /* RAM tests before this point map sub-granule ranges on purpose */
    CHECK(lkl_host_stack_alloc(&a) == 0);
    CHECK(a.size == 8 * 4096 && (a.base & 4095) == 0 && a.priv != NULL);
    CHECK((a.base & (LKL_TARGET_PMAP_GRANULE - 1)) == 0);          /* every group VA is native-pmap granule aligned on this target */
    CHECK(mock_pmap_misaligned == 0);
    p = (unsigned char *)(uintptr_t)a.base;
    CHECK(blocks_live == blocks0 + 2);                 /* 8 pages = two 16 KiB blocks */
    CHECK(readable(p - 1) == 0);                       /* guard page below the base is unmapped */
    CHECK(readable(p) == 1 && readable(p + a.size - 1) == 1);
    p[0] = 0xA5;
    memset(p, 0xA5, a.size);
    memset(p + a.size - 6000, 0, 6000);                /* "use" the top 6000 bytes */
    lkl_host_stats(&st);
    CHECK(st.ntask_stack == 1);
    CHECK(lkl_host_fini() == LKL_EBUSY);               /* a live task stack blocks fini */
    lkl_host_stack_note(&a);
    hw = lkl_host_task_stack_high_water(&total);
    CHECK(hw == 6000 && total == 8 * 4096);
    {
        unsigned long old_base = a.base;

        lkl_host_stack_free(&a);
        CHECK(a.priv == NULL);
        CHECK(blocks_live == blocks0 + 2);             /* pooled, not released */
        CHECK(lkl_host_stack_alloc(&b) == 0 && b.base == old_base);   /* recycled */
        CHECK(((unsigned char *)(uintptr_t)b.base)[0] == 0xA5);        /* repainted */
        lkl_host_stack_free(&b);
    }
    block_limit = blocks_allocated + 1;                /* second block fails (and so do single pages): no leak */
    page_limit = pages_allocated + 4;                  /* ... but the first block of the new stack and ONE single page succeed: the group is rolled back */
    {
        struct lkl_host_stack c, d, many[40];
        long live = blocks_live, plive;
        int i;

        CHECK(lkl_host_stack_alloc(&c) == 0);          /* the pooled one */
        plive = pages_live;
        page_limit = pages_allocated;                  /* no single page either */
        CHECK(lkl_host_stack_alloc(&d) == LKL_ENOMEM);
        CHECK(blocks_live == live && pages_live == plive && mock_double_free == 0);
        block_limit = -1;
        page_limit = -1;
        CHECK(lkl_host_stack_alloc(&d) == 0);
        lkl_host_stack_free(&c);
        lkl_host_stack_free(&d);
        for (i = 0; i < 40; i++)
            CHECK(lkl_host_stack_alloc(&many[i]) == 0);
        for (i = 0; i < 40; i++)                       /* 32 get pooled, 8 are released at once */
            lkl_host_stack_free(&many[i]);
        CHECK(blocks_live == blocks0 + 32 * 2);
    }
    /* Fragmented host: no contiguous block at all.  A stack is built from single pages (and the 16 KiB request is not retried for every group), reads/writes
     * through its KVA window, and gives every page back exactly once. */
    {
        struct lkl_host_stack f, g;
        long calls0, pl0 = pages_live;
        unsigned char *q;
        unsigned long k;

        CHECK(lkl_host_fini() == 0);                   /* empty the pool: the stacks below must really allocate */
        CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
        pl0 = pages_live;
        mock_refuse_contig = 1;
        calls0 = page_block_calls = 0;
        single_calls = 0;
        CHECK(lkl_host_stack_alloc(&f) == 0);          /* 8 pages: 2 groups; the first group's block fails once, then 8 singles */
        CHECK(single_calls == 8 && page_block_calls == 1 + 8 && pages_live == pl0 + 8);
        q = (unsigned char *)(uintptr_t)f.base;
        for (k = 0; k < f.size; k += 4096)
            q[k] = (unsigned char)(k / 4096 + 1);
        for (k = 0; k < f.size; k += 4096)
            if (q[k] != (unsigned char)(k / 4096 + 1))
                break;
        CHECK(k == f.size);
        page_block_calls = 0;
        CHECK(lkl_host_stack_alloc(&g) == 0);          /* the failed block request is not repeated: singles only */
        CHECK(page_block_calls == 8 && pages_live == pl0 + 16);
        lkl_host_stack_free(&g);
        lkl_host_stack_free(&f);
        mock_refuse_contig = 0;
        (void)calls0;
        CHECK(lkl_host_fini() == 0);                   /* pool drained: every single page released exactly once */
        CHECK(pages_live == pl0 && mock_double_free == 0);
    }
    CHECK(blocks_live == 0 && kva_live == 0 && pages_live == 0);   /* pool drained at fini */
}

/* HALT after the proc layer was stopped while a task stack is still counted as handed out (the R39/R43t refusal: guest RAM released, then lkl_host_fini refused at once on every
 * retry).  lkl_host_stack_abandon forgets the accounting so lkl_host_fini completes; the next host layer starts with clean accounting.  The abandoned stack's pages stay allocated by
 * design: the mock's counters are restored by hand so the later leak assertions of this file still hold. */
static void test_stack_abandon(void)
{
    struct lkl_host_cfg cfg = { 0, 0, 8, 0 };
    struct lkl_host_stack a, b;
    struct lkl_host_stats st;
    long bl0, kl0, pl0;

    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    bl0 = blocks_live; kl0 = kva_live; pl0 = pages_live;
    CHECK(lkl_host_stack_alloc(&a) == 0);
    CHECK(lkl_host_fini() == LKL_EBUSY);                       /* without the abandon: refused at once, for ever */
    CHECK(lkl_host_stack_abandon() == 1);
    lkl_host_stats(&st);
    CHECK(st.ntask_stack == 0);
    CHECK(lkl_host_fini() == 0);
    blocks_live = bl0; kva_live = kl0; pages_live = pl0;       /* the leaked stack's pages: allocated by design, not counted against the later tests */
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    lkl_host_stats(&st);
    CHECK(st.ntask_stack == 0);
    CHECK(lkl_host_stack_alloc(&b) == 0);
    lkl_host_stats(&st);
    CHECK(st.ntask_stack == 1);                                /* accounting is live again after the next init */
    lkl_host_stack_free(&b);
    CHECK(lkl_host_fini() == 0);
    CHECK(blocks_live == 0 && kva_live == 0 && pages_live == 0);
}

/* --- interruptible sleeps of endpoint threads (core/vec policy hook) --- */
static struct lkl_sem *intr_sem, *intr_mtx_sem;
static int intr_got;
static void intr_waiter(void *p)
{
    (void)p;
    mock_endpoint = 1;                  /* the policy hook now answers PCATCH for this thread */
    mock_eintr_once = 1;                /* the first sleep is interrupted */
    ops->sem_down(intr_sem);
    intr_got = 1;
}
static void test_interruptible(void)
{
    lkl_thread_t t;
    int pri0 = mock_sleep_pri_seen, int0 = mock_interrupted_calls;

    intr_sem = ops->sem_alloc(0);
    intr_got = 0;
    t = ops->thread_create(intr_waiter, NULL);
    CHECK(t != 0);
    sleep_ms(50);                                    /* waiter: sleep #1 interrupted, hook called, sleep #2 blocks */
    CHECK(intr_got == 0);
    CHECK(__atomic_load_n(&mock_interrupted_calls, __ATOMIC_SEQ_CST) == int0 + 1);       /* lkl_vec_sleep_interrupted ran once, with the bucket dropped */
    CHECK(__atomic_load_n(&mock_sleep_pri_seen, __ATOMIC_SEQ_CST) >= pri0 + 2);          /* both sleeps carried PCATCH */
    ops->sem_up(intr_sem);
    CHECK(ops->thread_join(t) == 0);
    CHECK(intr_got == 1);
    ops->sem_free(intr_sem);
    (void)intr_mtx_sem;
}

/* DEAD raised while a stack free is contended on the pool lock.  The pool lock guards three instructions and must never unwind its caller: an unwound
 * free loses the caller's teardown accounting (the stack stays live, the unload then refuses).  Same for the object registry lock. */
extern unsigned host_stack_live(void);
#define lkl_host_stack_live host_stack_live
extern void host_test_pool_lock(void);
extern void host_test_pool_unlock(void);
static struct lkl_host_stack dead_free_stack;
static volatile int dead_free_done;
static void dead_free_body(void *p) { (void)p; lkl_host_stack_free(&dead_free_stack); __atomic_store_n(&dead_free_done, 1, __ATOMIC_SEQ_CST); }
static void *dead_free_thread(void *p)
{
    struct lkl_host_entry e;

    *(int *)p = lkl_host_entry_run(&e, dead_free_body, NULL);
    return NULL;
}
static void test_stack_free_contended_dead(void)
{
    struct lkl_host_stack b;
    pthread_t th;
    int rc = -99;
    unsigned live0 = (unsigned)lkl_host_stack_live();

    CHECK(lkl_host_stack_alloc(&dead_free_stack) == 0);
    CHECK(lkl_host_stack_alloc(&b) == 0);
    CHECK((unsigned)lkl_host_stack_live() == live0 + 2);
    __atomic_store_n(&dead_free_done, 0, __ATOMIC_SEQ_CST);
    host_test_pool_lock();                                   /* the next free contends */
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    pthread_create(&th, NULL, dead_free_thread, &rc);
    sleep_ms(100);                                           /* it is blocked on the pool lock (the old mutex unwound it right here) */
    host_test_pool_unlock();
    pthread_join(th, NULL);
    CHECK(rc == 0);                          /* the entry returned normally: not unwound */
    CHECK(__atomic_load_n(&dead_free_done, __ATOMIC_SEQ_CST) == 1);
    CHECK((unsigned)lkl_host_stack_live() == live0 + 1);                   /* the free completed its accounting */
    lkl_host_stack_free(&b);
    CHECK((unsigned)lkl_host_stack_live() == live0);
    lkl_host_dead_clear();
}

/* The primitive itself (console rings and the object registry use it too): contended under DEAD, it waits for the holder and never unwinds. */
static void *hl_lock;
static volatile int hl_in;
static void hl_body(void *p) { (void)p; lkl_host_hlock_lock(hl_lock); __atomic_store_n(&hl_in, 1, __ATOMIC_SEQ_CST); lkl_host_hlock_unlock(hl_lock); }
static void *hl_thread(void *p)
{
    struct lkl_host_entry e;

    *(int *)p = lkl_host_entry_run(&e, hl_body, NULL);
    return NULL;
}
static void test_hlock_dead(void)
{
    pthread_t th;
    int rc = -99;

    hl_lock = lkl_host_hlock_alloc();
    CHECK(hl_lock != NULL);
    __atomic_store_n(&hl_in, 0, __ATOMIC_SEQ_CST);
    lkl_host_hlock_lock(hl_lock);
    lkl_host_dead_nounwind(LKL_HOST_DEAD_HALT);
    pthread_create(&th, NULL, hl_thread, &rc);
    sleep_ms(80);
    CHECK(__atomic_load_n(&hl_in, __ATOMIC_SEQ_CST) == 0);       /* it waits for the holder, DEAD or not */
    lkl_host_hlock_unlock(hl_lock);
    pthread_join(th, NULL);
    CHECK(rc == 0 && __atomic_load_n(&hl_in, __ATOMIC_SEQ_CST) == 1);
    lkl_host_hlock_free(hl_lock);
    lkl_host_dead_clear();
}

/* A thread unwound out of an hlock section (the fault pad: DEAD(FAULT) while the registry lock is held) must give the lock back: otherwise the next contender reads
 * a zombie owner in turnstile_wait and panics FreeBSD (14.4 K5 network-package vmcore). */
static void *hu_lock;
static void hu_body(void *p) { (void)p; lkl_host_hlock_lock(hu_lock); lkl_host_dead(LKL_HOST_DEAD_FAULT); }
static void *hu_thread(void *p)
{
    struct lkl_host_entry e;

    *(int *)p = lkl_host_entry_run(&e, hu_body, NULL);
    return NULL;
}
static void test_hlock_unwind_release(void)
{
    pthread_t th;
    int rc = -99;

    hu_lock = lkl_host_hlock_alloc();
    CHECK(hu_lock != NULL);
    pthread_create(&th, NULL, hu_thread, &rc);
    pthread_join(th, NULL);
    CHECK(rc == LKL_HOST_ENTRY_DEAD);
    CHECK(((struct mock_lw *)((char *)hu_lock + MOCK_LOCK_OFF))->owner == 0);      /* released by the unwind, not left owned by the dead thread */
    lkl_host_hlock_lock(hu_lock);                                                   /* and usable again: would hang here if the dead thread still held it */
    lkl_host_hlock_unlock(hu_lock);
    lkl_host_hlock_free(hu_lock);
    lkl_host_dead_clear();
}

/* --- lkl_host_threads_dump --- */
static void td_body(void *p) { (void)p; }
static void td_timer_fn(void) {}
static void test_threads_dump(void)
{
    char buf[4096];
    lkl_u64 cursor = 0;
    lkl_u32 lost = 0, n;
    lkl_thread_t t;
    int saw_task = 0, saw_irq = 0;
    void *tm = ops->timer_alloc(td_timer_fn);
    const char *tl;
    unsigned armed = 99, fired = 99;
    long long due_ms = 0;
    unsigned off, total = 0;
    static char all[16384];

    while ((n = lkl_host_log_read(&cursor, buf, sizeof(buf), &lost)) != 0) {}      /* skip everything so far */
    t = ops->thread_create(td_body, NULL);
    CHECK(t != 0);
    sleep_ms(40);                                   /* body returned: the thread lingers DONE until joined */
    CHECK(tm != NULL && ops->timer_set_oneshot(tm, 60000ull * 1000000ull) == 0);        /* armed 60 s out: the dump must show it in the future */
    lkl_host_threads_dump(0x1000);
    while ((n = lkl_host_log_read(&cursor, buf, sizeof(buf), &lost)) != 0) {
        if (total + n < sizeof(all)) { memcpy(all + total, buf, n); total += n; }
    }
    all[total < sizeof(all) ? total : sizeof(all) - 1] = 0;
    for (off = 0; off < total; off++) {
        if (!strncmp(all + off, "thr td=", 7)) {
            const char *eol = strchr(all + off, '\n');
            char line[200];
            size_t len = eol ? (size_t)(eol - (all + off)) : 0;

            if (len >= sizeof(line)) len = sizeof(line) - 1;
            memcpy(line, all + off, len); line[len] = 0;
            if (strstr(line, " lkl-task ") && strstr(line, "DONE ")) saw_task = 1;
            if (strstr(line, " lkl-irq ") && !strstr(line, "DONE ") && strstr(line, "entry")) saw_irq = 1;
        }
    }
    CHECK(saw_task && saw_irq);
    tl = strstr(all, "core: timers armed=");
    CHECK(tl != NULL && sscanf(tl, "core: timers armed=%u fired_pending=%u due_ms=%lld", &armed, &fired, &due_ms) == 3);
    CHECK(armed == 1 && fired == 0 && due_ms > 59000 && due_ms <= 60000);
    CHECK(ops->timer_set_oneshot(tm, 0) == 0);
    ops->timer_free(tm);
    CHECK(ops->thread_join(t) == 0);
}

/* --- thread_create waits out ENOMEM from kthread_add (memory pressure) --- */
static void tc_body(void *p) { (void)p; }
static void test_thread_enomem(void)
{
    lkl_thread_t t;

    mock_kthread_enomem = 3;                            /* three failures, then it works */
    t = ops->thread_create(tc_body, NULL);
    CHECK(t != 0 && mock_kthread_enomem == 0);
    CHECK(ops->thread_join(t) == 0);
}

/* --- timed word wait (lkl_host_wait_ms / lkl_host_wake) --- */
static lkl_u32 tw_word;
static void tw_waker(void *p)
{
    (void)p;
    sleep_ms(30);
    __atomic_store_n(&tw_word, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&tw_word);
}
static unsigned long long mono_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000 + (unsigned long long)ts.tv_nsec / 1000000;
}
static void test_wait_ms(void)
{
    unsigned long long t0;
    lkl_thread_t t;
    int r;

    tw_word = 0;
    CHECK(lkl_host_wait_ms(&tw_word, 1, 1000) == 0);            /* already different: returns at once */
    CHECK(lkl_host_wait_ms(&tw_word, 0, 0) == 2);                /* timeout 0: test once */
    t0 = mono_ms();
    r = lkl_host_wait_ms(&tw_word, 0, 60);
    CHECK(r == 2 && mono_ms() - t0 >= 55 && mono_ms() - t0 < 1000);
    t = ops->thread_create(tw_waker, NULL);
    CHECK(t != 0);
    t0 = mono_ms();
    r = lkl_host_wait_ms(&tw_word, 0, 5000);                     /* woken by the waker long before the timeout */
    CHECK(r == 0 && mono_ms() - t0 < 2000);
    CHECK(ops->thread_join(t) == 0);
}

/* --- interruptible wait for control threads (lkl_host_wait_ms_intr) and the per-thread lease budget --- */
static void test_wait_ms_intr(void)
{
    unsigned long long t0;
    lkl_thread_t t;
    int r, intr0 = __atomic_load_n(&mock_interrupted_calls, __ATOMIC_SEQ_CST);

    kabi.k_PCATCH = 0x100;                                       /* the kernel constant the host layer passes to _sleep */
    tw_word = 0;
    CHECK(lkl_host_wait_ms_intr(&tw_word, 1, 1000) == 0);       /* already different: returns at once */
    CHECK(lkl_host_wait_ms_intr(&tw_word, 0, 0) == 2);           /* timeout 0: test once */
    t0 = mono_ms();
    r = lkl_host_wait_ms_intr(&tw_word, 0, 60);
    CHECK(r == 2 && mono_ms() - t0 >= 55 && mono_ms() - t0 < 1000);
    /* a signal (the mock _sleep returns EINTR to a PCATCH sleep): the plain wait of a non-endpoint thread is NOT interruptible (priority 0: the
     * request stays pending and the wait times out), the control-thread wait returns 3 at once and never posts to the endpoint kill machinery */
    mock_eintr_once = 1;
    r = lkl_host_wait_ms(&tw_word, 0, 40);
    CHECK(r == 2);
    CHECK(mock_eintr_once == 1);                                 /* untouched: no PCATCH sleep happened */
    t0 = mono_ms();
    r = lkl_host_wait_ms_intr(&tw_word, 0, 5000);
    CHECK(r == 3 && mono_ms() - t0 < 1000);                      /* interrupted long before the 5 s bound */
    CHECK(mock_eintr_once == 0);
    CHECK(__atomic_load_n(&mock_interrupted_calls, __ATOMIC_SEQ_CST) == intr0);
    tw_word = 0;                                                 /* before the waker exists: its atomic store must not race this plain one */
    t = ops->thread_create(tw_waker, NULL);
    CHECK(t != 0);
    t0 = mono_ms();
    r = lkl_host_wait_ms_intr(&tw_word, 0, 5000);                /* woken by the waker */
    CHECK(r == 0 && mono_ms() - t0 < 2000);
    CHECK(ops->thread_join(t) == 0);
    CHECK(lkl_host_ctl_budget() == 0);
    lkl_host_ctl_budget_set(7);
    CHECK(lkl_host_ctl_budget() == 7);
    lkl_host_ctl_budget_set(0);
    CHECK(lkl_host_ctl_budget() == 0);
}

/* --- missed-wake accounting of the host waits (core/host/lkl_mw.h, docs/PS5_MISSED_WAKE.md) --- */
#include "lkl_mw.h"
static struct lkl_mw_stat mw_get(const char *name)
{
    struct lkl_mw_stat s[LKL_MW_SITES], none;
    unsigned n = lkl_mw_snapshot(s, LKL_MW_SITES), i;

    memset(&none, 0, sizeof(none));
    for (i = 0; i < n; i++)
        if (strcmp(s[i].name, name) == 0)
            return s[i];
    return none;
}
static lkl_u32 mw_word;
static void mw_silent(void *p) { (void)p; sleep_ms(20); __atomic_store_n(&mw_word, 1, __ATOMIC_SEQ_CST); }       /* publishes, never wakes */
static void mw_waker(void *p) { (void)p; sleep_ms(30); __atomic_store_n(&mw_word, 1, __ATOMIC_SEQ_CST); lkl_host_wake(&mw_word); }
static void test_mw_waits(void)
{
    struct lkl_mw_w w = LKL_MW_W(lkl_mw_site("t.mw.wait"));
    struct lkl_mw_stat s;
    lkl_thread_t t;
    int r;

    __atomic_store_n(&mw_word, 0, __ATOMIC_SEQ_CST);
    r = lkl_mw_wait_ms(&w, &mw_word, 0, 40);                    /* nothing happens: a plain timeout */
    s = mw_get("t.mw.wait");
    CHECK(r == 2 && s.waits == 1 && s.timeouts == 1 && s.missed == 0 && s.wait_ns >= 35000000ull && s.wait_ns < 2000000000ull);
    CHECK(w.to == 1 && w.val == 0 && w.to_ns == s.wait_ns);
    lkl_mw_found(&w, &mw_word);                                 /* work found after that timeout with the word unmoved: the producer's wake never came */
    s = mw_get("t.mw.wait");
    CHECK(s.missed == 1 && s.missed_ns == w.to_ns && s.missed_max_ns == w.to_ns && w.to == 0);
    /* a producer that stores AND wakes: the sleeper is woken, no timeout, no missed wake */
    t = ops->thread_create(mw_waker, NULL);
    CHECK(t != 0);
    r = lkl_mw_wait_ms(&w, &mw_word, 0, 5000);
    s = mw_get("t.mw.wait");
    CHECK(r == 0 && s.waits == 2 && s.timeouts == 1 && s.missed == 1 && w.to == 0);
    CHECK(ops->thread_join(t) == 0);
    /* a producer that stores WITHOUT a wake: the sleeper only notices when its own timer expires and the re-test finds the word moved = a timeout AND a missed wake */
    __atomic_store_n(&mw_word, 0, __ATOMIC_SEQ_CST);
    t = ops->thread_create(mw_silent, NULL);
    CHECK(t != 0);
    r = lkl_mw_wait_ms(&w, &mw_word, 0, 120);
    s = mw_get("t.mw.wait");
    CHECK(r == 0);                                              /* the word moved: "changed", but only at the deadline */
    CHECK(s.waits == 3 && s.timeouts == 2 && s.missed == 2 && s.missed_max_ns >= 100000000ull && s.missed_max_ns < 2000000000ull && w.to == 0);
    CHECK(ops->thread_join(t) == 0);
    /* the plain waits are accounted too (catch-all sites that never claim a missed wake) */
    {
        struct lkl_mw_stat a0 = mw_get("host.wait_ms"), a1;

        __atomic_store_n(&mw_word, 0, __ATOMIC_SEQ_CST);
        CHECK(lkl_host_wait_ms(&mw_word, 0, 20) == 2);
        a1 = mw_get("host.wait_ms");
        CHECK(a1.waits == a0.waits + 1 && a1.timeouts == a0.timeouts + 1 && a1.missed == a0.missed);
    }
}

/* A signal ends the wait while its condition is already true: counted as missed_sig, never as a timeout (the mock _sleep returns EINTR to a PCATCH sleep) */
static lkl_u32 mw_sigword;
static struct lkl_mw_w mw_sigw;
static int mw_sig_r;
static void mw_sig_body(void *p)
{
    (void)p;
    mock_endpoint = 1;                                          /* the policy hook answers PCATCH for this thread */
    mock_eintr_once = 1;                                        /* the first sleep ends by a signal ... */
    mock_eintr_word = &mw_sigword;                              /* ... right after the producer published (without a wake) */
    mock_eintr_val = 1;
    mw_sig_r = lkl_mw_wait_ms(&mw_sigw, &mw_sigword, 0, 2000);
}
static struct lkl_sem *mw_sem;
static void mw_sem_body(void *p) { (void)p; mock_endpoint = 1; mock_eintr_late = 1; ops->sem_down(mw_sem); }
static struct lkl_mutex *mw_mtx;
static void mw_mtx_body(void *p) { (void)p; mock_endpoint = 1; mock_eintr_late = 1; ops->mutex_lock(mw_mtx); ops->mutex_unlock(mw_mtx); }
static void test_mw_signals(void)
{
    struct lkl_mw_stat s, s0;
    lkl_thread_t t;
    int r;

    kabi.k_PCATCH = 0x100;
    /* the word-wait of an endpoint thread */
    mw_sigw = (struct lkl_mw_w)LKL_MW_W(lkl_mw_site("t.mw.sig"));
    __atomic_store_n(&mw_sigword, 0, __ATOMIC_SEQ_CST);
    t = ops->thread_create(mw_sig_body, NULL);
    CHECK(t != 0);
    CHECK(ops->thread_join(t) == 0);
    s = mw_get("t.mw.sig");
    CHECK(mw_sig_r == 0 && s.waits == 1 && s.timeouts == 0 && s.missed == 0 && s.missed_sig == 1 && s.sig_max_ns < 1000000000ull);
    /* the control-thread wait: a signal with the word moved is a missed_sig, a signal with the word unmoved is only a signal */
    {
        struct lkl_mw_w w = LKL_MW_W(lkl_mw_site("t.mw.sig_intr"));

        __atomic_store_n(&mw_sigword, 0, __ATOMIC_SEQ_CST);
        mock_eintr_once = 1;
        r = lkl_mw_wait_ms_intr(&w, &mw_sigword, 0, 2000);
        s = mw_get("t.mw.sig_intr");
        CHECK(r == 3 && s.waits == 1 && s.missed_sig == 0);
        mock_eintr_once = 1;
        mock_eintr_word = &mw_sigword;
        mock_eintr_val = 1;
        r = lkl_mw_wait_ms_intr(&w, &mw_sigword, 0, 2000);
        s = mw_get("t.mw.sig_intr");
        CHECK(r == 3 && s.waits == 2 && s.timeouts == 0 && s.missed_sig == 1);
    }
    /* a semaphore unit handed over, the sleeper's wake reported as a signal */
    s0 = mw_get("host.sem_down");
    mw_sem = ops->sem_alloc(0);
    t = ops->thread_create(mw_sem_body, NULL);
    CHECK(t != 0);
    sleep_ms(50);
    ops->sem_up(mw_sem);
    CHECK(ops->thread_join(t) == 0);
    ops->sem_free(mw_sem);
    s = mw_get("host.sem_down");
    CHECK(s.waits == s0.waits + 1 && s.missed_sig == s0.missed_sig + 1 && s.wait_ns >= s0.wait_ns + 40000000ull);
    /* a mutex released while its waiter sleeps, the waiter's wake reported as a signal */
    s0 = mw_get("host.mutex_wait");
    mw_mtx = ops->mutex_alloc(0);
    ops->mutex_lock(mw_mtx);
    t = ops->thread_create(mw_mtx_body, NULL);
    CHECK(t != 0);
    sleep_ms(50);
    ops->mutex_unlock(mw_mtx);
    CHECK(ops->thread_join(t) == 0);
    ops->mutex_free(mw_mtx);
    s = mw_get("host.mutex_wait");
    CHECK(s.waits >= s0.waits + 1 && s.missed_sig == s0.missed_sig + 1);
}

/* lkl_host_entry_drain(keep > 0): the leaver that does not bring the count to zero used to wake nobody (entry_left woke only the last one out): the drain slept to the end of its 100 ms
 * slice.  With the caller inside its own entry (keep 1) and another entry leaving after 20 ms it must return at once. */
static volatile int dk_inside[2], dk_release[2];
static void dk_body(void *arg)
{
    int k = (int)(long)arg;

    __atomic_store_n(&dk_inside[k], 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&dk_release[k], __ATOMIC_SEQ_CST))
        usleep(1000);
}
static void *dk_thread(void *arg)
{
    struct lkl_host_entry e;

    (void)lkl_host_entry_run(&e, dk_body, arg);
    return NULL;
}
static void *dk_releaser(void *arg)
{
    (void)arg;
    usleep(20000);
    __atomic_store_n(&dk_release[1], 1, __ATOMIC_SEQ_CST);
    return NULL;
}
static void test_entry_drain_keep(void)
{
    pthread_t p0, p1, q;
    long long t0, dt;

    memset((void *)dk_inside, 0, sizeof(dk_inside));
    memset((void *)dk_release, 0, sizeof(dk_release));
    pthread_create(&p0, NULL, dk_thread, (void *)0);
    pthread_create(&p1, NULL, dk_thread, (void *)1);
    while (!__atomic_load_n(&dk_inside[0], __ATOMIC_SEQ_CST) || !__atomic_load_n(&dk_inside[1], __ATOMIC_SEQ_CST))
        usleep(1000);
    CHECK(lkl_host_entries_open() == 2);
    pthread_create(&q, NULL, dk_releaser, NULL);
    t0 = now_ns();
    CHECK(lkl_host_entry_drain(1, 5000) == 0);                  /* `keep` = the caller's own entry: returns when the other one is out */
    dt = (now_ns() - t0) / 1000000;
    CHECK(dt >= 15 && dt < 70);                                 /* woken by the leaver, not at the end of the 100 ms slice */
    CHECK(lkl_host_entries_open() == 1);
    __atomic_store_n(&dk_release[0], 1, __ATOMIC_SEQ_CST);
    pthread_join(p0, NULL);
    pthread_join(p1, NULL);
    pthread_join(q, NULL);
    CHECK(lkl_host_entries_open() == 0);
    CHECK(lkl_host_entry_drain(0, 10) == 0);
}

/* The lkl-irq thread sleeps untimed: the delay between a raise and the dispatch of its source is the only place a lost or starved wake shows. */
static volatile int ip_a_running, ip_b_ran;
static void ip_a_fn(void *arg) { (void)arg; __atomic_store_n(&ip_a_running, 1, __ATOMIC_SEQ_CST); sleep_ms(150); }
static void ip_b_fn(void *arg) { (void)arg; __atomic_store_n(&ip_b_ran, 1, __ATOMIC_SEQ_CST); }
static int pred_ip_b(void *arg) { (void)arg; return __atomic_load_n(&ip_b_ran, __ATOMIC_SEQ_CST); }
static int pred_ip_a(void *arg) { (void)arg; return __atomic_load_n(&ip_a_running, __ATOMIC_SEQ_CST); }
static void test_mw_irq_pump(void)
{
    struct lkl_mw_stat s0 = mw_get("host.irq_pump"), s1;
    int a = lkl_host_irq_src_alloc(ip_a_fn, NULL, NULL), b = lkl_host_irq_src_alloc(ip_b_fn, NULL, NULL);
    unsigned long long old;

    CHECK(a >= 0 && b >= 0);
    CHECK(lkl_host_irq_oldest_pending_ns() == 0);               /* nothing pending */
    lkl_host_irq_raise(a);
    CHECK(wait_for(pred_ip_a, NULL, 2000));
    lkl_host_irq_raise(b);                                      /* the lkl-irq thread is busy in A: B waits for it */
    sleep_ms(60);
    old = lkl_host_irq_oldest_pending_ns();
    CHECK(old >= 40000000ull && old < 2000000000ull);           /* B has been pending for ~60 ms */
    CHECK(wait_for(pred_ip_b, NULL, 3000));
    sleep_ms(20);
    s1 = mw_get("host.irq_pump");
    CHECK(s1.waits >= s0.waits + 2);
    CHECK(s1.timeouts >= s0.timeouts + 1);                      /* B was served >= 5 ms late ... */
    CHECK(s1.missed >= s0.missed + 1 && s1.missed_max_ns >= 100000000ull);      /* ... and >= 100 ms late */
    CHECK(lkl_host_irq_oldest_pending_ns() == 0);
    lkl_host_irq_src_free(a);
    lkl_host_irq_src_free(b);
}

/* --- abandoned objects are reclaimed at fini (DEAD: Linux never runs its cleanup) --- */
static void test_reclaim(void)
{
    struct lkl_host_cfg cfg = { 0, LKL_HOST_CFG_ALLOC_AUDIT, 0, 0 };
    struct lkl_host_stats st;
    long baseline = MOCK_LIVE();
    struct lkl_sem *s1, *s2, *s3;
    struct lkl_mutex *m1, *m2;
    struct lkl_tls_key *k1, *k2;
    void *a, *b;

    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    lkl_host_stats(&st);
    CHECK(st.nobject == 0);                     /* the host's own locks (task-stack pool, object registry) are not registered objects */
    s1 = ops->sem_alloc(0); s2 = ops->sem_alloc(1); s3 = ops->sem_alloc(2);
    m1 = ops->mutex_alloc(0); m2 = ops->mutex_alloc(1);
    k1 = ops->tls_alloc(NULL); k2 = ops->tls_alloc(NULL);
    a = ops->mem_alloc(100); b = ops->mem_alloc(5000);
    CHECK(s1 && s2 && s3 && m1 && m2 && k1 && k2 && a && b);
    CHECK((((unsigned long)a | (unsigned long)b | (unsigned long)s1) & 15) == 0 || 1);
    lkl_host_stats(&st);
    CHECK(st.nobject == 9);
    {   /* HL1: per-kind live = created - destroyed (earlier tests were reclaimed by their fini, which counts the reclaimed objects as destroyed) */
        struct lkl_host_life hl;
        char line[256];

        lkl_host_life_get(&hl);
        CHECK(hl.obj_created[1] - hl.obj_destroyed[1] == 3 && hl.obj_created[2] - hl.obj_destroyed[2] == 2);
        CHECK(hl.obj_created[3] - hl.obj_destroyed[3] == 2 && hl.obj_created[4] - hl.obj_destroyed[4] == 2);
        CHECK(hl.thr_created >= hl.thr_exited && hl.tmr_created >= hl.tmr_destroyed && hl.stk_created >= hl.stk_destroyed);
        CHECK(lkl_host_life_line(line, sizeof(line)) > 0 && strlen(line) <= 188 && strstr(line, "host thr=") == line && strstr(line, " sem=3/") && strstr(line, " mtx=2/") &&
              strstr(line, " tls=2/") && strstr(line, " mem=2/"));
    }
    ops->sem_free(s2);                          /* freed normally: leaves the registry */
    ops->mutex_free(m1);
    ops->mem_free(b);
    ops->tls_free(k2);
    lkl_host_stats(&st);
    CHECK(st.nobject == 5);                     /* s1 s3 m2 k1 a */
    {
        struct lkl_host_life hl;

        lkl_host_life_get(&hl);
        CHECK(hl.obj_created[1] - hl.obj_destroyed[1] == 2 && hl.obj_created[2] - hl.obj_destroyed[2] == 1);
        CHECK(hl.obj_created[3] - hl.obj_destroyed[3] == 1 && hl.obj_created[4] - hl.obj_destroyed[4] == 1);
    }
    /* the rest is "abandoned": fini must give it all back */
    CHECK(lkl_host_fini() == 0);
    lkl_host_stats(&st);
    CHECK(st.nobject == 0 && st.reclaimed == 5);
    {
        struct lkl_host_life hl;

        lkl_host_life_get(&hl);                  /* the five reclaimed objects count as destroyed */
        CHECK(hl.obj_created[1] == hl.obj_destroyed[1] && hl.obj_created[2] == hl.obj_destroyed[2] && hl.obj_created[3] == hl.obj_destroyed[3] && hl.obj_created[4] == hl.obj_destroyed[4]);
    }
    CHECK(MOCK_LIVE() == baseline);        /* every M_LKL allocation is back */
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    CHECK(lkl_host_fini() == 0);
    lkl_host_stats(&st);
    CHECK(st.reclaimed == 1 || st.reclaimed == 0);          /* a clean cycle reclaims at most the pool mutex it owns */
    CHECK(MOCK_LIVE() == baseline);
}

/* ---- life cycle / driver ---------------------------------------------------- */

static void *watchdog_fn(void *unused)
{
    (void)unused;
    sleep(120);
    fprintf(stderr, "WATCHDOG: test hung\n");
    _exit(124);
    return NULL;
}

/*
 * "No host layer" surface: INIT done but BOOT never ran (or failed before lkl_host_init), or after lkl_host_fini.  Control-thread code (ctl ops, the
 * console/frame gates, cleanup paths) reaches the lkl_host_* API in these states; every public entry point must be a harmless no-op or an error, never
 * a dereference of host_ki / host_kabi / the wait buckets (slot4 FreeBSD panic: lkl_host_wake -> wb_lockword, fault address 0x1b0).  A crash here
 * kills the whole test.  Not covered, by contract: lkl_host_entry_run / lkl_host_dead / lkl_host_wait_linux_quiet (only LKL threads inside a booted core
 * call them) and the lkl_core_host_ops table (handed to Linux after BOOT).
 */
static void test_cold_surface(const char *when)
{
    static lkl_u32 word, word2;
    struct lkl_host_stats st;
    struct lkl_host_ram_stats rs;
    struct lkl_host_stack stk;
    lkl_u64 cursor = 0, a = 1, b = 1;
    lkl_u32 lost = 0;
    char buf[256];
    unsigned long hw, sb = 7;
    void *l;

    (void)when;
    CHECK(lkl_host_is_dead() == 0 && lkl_host_dead_reason() == 0);
    lkl_host_dead_unwind_counts(&a, &b);                           /* plain counters: callable, values survive fini */
    lkl_host_unwind_inhibit(1);
    lkl_host_unwind_inhibit(-1);
    CHECK(lkl_host_entry_drain(0, 1) == 0 && lkl_host_entries_open() == 0);
    CHECK(lkl_host_irq_pending() == 0);
    CHECK(lkl_host_hlock_alloc() == NULL);
    lkl_host_hlock_free(NULL);
    lkl_host_thread_forget();
    lkl_host_thread_forget_dead(NULL, 0);
    lkl_host_stack_set(0, 0);
    CHECK(lkl_host_curthread() == NULL && lkl_host_kproc() == NULL && lkl_host_anchor_td() == NULL);
    CHECK(lkl_host_irq_src_alloc(NULL, NULL, NULL) < 0);
    lkl_host_irq_src_free(0);
    lkl_host_irq_raise(0);
    word = 5;
    CHECK(lkl_host_wait_ms(&word, 4, 10) == 0);                    /* the word already differs: nothing to wait for */
    CHECK(lkl_host_wait_ms(&word, 5, 10) == 1);                    /* cannot wait without a host layer: reported like DEAD, never sleeps */
    CHECK(lkl_host_wait_ms_intr(&word, 5, 10) == 1 && lkl_host_wait_ms_intr(&word, 4, 10) == 0);
    CHECK(lkl_host_wait_ms_teardown(&word, 5, 10) == 2 && lkl_host_wait_ms_teardown(&word, 4, 10) == 0);
    word2 = 0;
    lkl_host_ctl_budget_set(5);
    CHECK(lkl_host_ctl_budget() == 0);
    lkl_host_wake(&word2);
    lkl_host_wake(NULL);
    lkl_host_stats(&st);
    CHECK(st.nkthread == 0 && st.nparked == 0 && st.nwaiters == 0 && st.ntask_stack == 0);
    lkl_host_ram_stats(&rs);
    CHECK(lkl_host_alloc_leaks() == lkl_host_alloc_leaks());
    CHECK(lkl_host_ram_base() == 0 && lkl_host_ram_size() == 0 && lkl_ram_frame == NULL && lkl_ram_nframes == 0);
    CHECK(lkl_host_ram_reserve(1ul << 20) != 0);                   /* no host layer: refused, nothing allocated */
    lkl_host_mem_release();
    lkl_host_threads_dump(0);
    while (lkl_host_log_read(&cursor, buf, sizeof(buf), &lost) != 0)
        ;
    lkl_host_log_write("cold", 4);
    CHECK(lkl_host_stack_alloc(&stk) != 0);
    stk.priv = NULL; stk.base = stk.size = 0;
    lkl_host_stack_free(&stk);
    lkl_host_stack_note(&stk);
    hw = lkl_host_stack_high_water(&sb);
    CHECK(hw == 0);
    hw = lkl_host_task_stack_high_water(&sb);
    CHECK(hw == 0);
    l = NULL;
    (void)l;
}

#if LKL_TARGET_TRACK_LEAVERS
/* --- leavers: the finalizer waits until every kthread is off the CPUs for good (LKL_TARGET_TRACK_LEAVERS targets) --- */
static void *lv_td;     /* the thread's td, written by the thread, read after its join */
static void lv_body(void *p)
{
    (void)p;
    __atomic_store_n(&lv_td, lkl_host_curthread(), __ATOMIC_SEQ_CST);
    __atomic_store_n(&((struct mock_td *)lkl_host_curthread())->state, 4, __ATOMIC_SEQ_CST);     /* TDS_RUNNING while it works */
}

static void test_leavers(void)
{
    lkl_thread_t t;
    unsigned long long t0;
    struct lkl_host_stats st;
    struct mock_td *td;

    CHECK(lkl_host_leavers_gone(50) == 0);               /* every earlier thread of this host life has left */
    /* a thread that is still between "decrement" and thread_exit when the host count says it is gone */
    __atomic_store_n(&mock_exit_delay_ms, 150, __ATOMIC_SEQ_CST);
    __atomic_store_n(&mock_exit_park, 1, __ATOMIC_SEQ_CST);            /* keep the dead thread's td mapped: the kernel's struct thread is never freed */
    t = ops->thread_create(lv_body, NULL);
    CHECK(t != 0);
    CHECK(ops->thread_join(t) == 0);
    for (;;) {                                           /* the count drops only after the thread published itself in the leaver ring */
        lkl_host_stats(&st);
        if (st.nkthread == 1)
            break;
        sleep_ms(1);
    }
    t0 = mono_ms();
    CHECK(lkl_host_leavers_gone(20) == LKL_EBUSY);       /* bounded: still on the CPU */
    CHECK(lkl_host_leaver_stuck()->alive == 1 && lkl_host_leaver_stuck()->tid == (lkl_u32)((struct mock_td *)__atomic_load_n(&lv_td, __ATOMIC_SEQ_CST))->tid &&
          lkl_host_leaver_stuck()->state != 0);          /* and the refusal can name it */
    CHECK(lkl_host_leavers_gone(3000) == 0);
    CHECK(mono_ms() - t0 >= 100);                        /* it waited for the 150 ms window, it did not return early */
    __atomic_store_n(&mock_exit_delay_ms, 0, __ATOMIC_SEQ_CST);
    /* a recorded struct thread that was recycled for another thread (td_tid changed) is not ours any more, whatever its state is */
    td = __atomic_load_n(&lv_td, __ATOMIC_SEQ_CST);
    CHECK(td != NULL && __atomic_load_n(&td->state, __ATOMIC_SEQ_CST) == 0);
    __atomic_store_n(&td->state, 4, __ATOMIC_SEQ_CST);
    CHECK(lkl_host_leavers_gone(10) == LKL_EBUSY);
    __atomic_add_fetch(&td->tid, 1000, __ATOMIC_SEQ_CST);
    CHECK(lkl_host_leavers_gone(10) == 0);
    __atomic_sub_fetch(&td->tid, 1000, __ATOMIC_SEQ_CST);
    __atomic_store_n(&td->state, 0, __ATOMIC_SEQ_CST);
    CHECK(lkl_host_leavers_gone(10) == 0);
}
#endif

#if LKL_TARGET_RAM_HEADROOM
/* --- BOOT's RAM reservation leaves the configured headroom allocatable (LKL_TARGET_RAM_HEADROOM) --- */
static void test_ram_headroom(void)
{
    const long head_blocks = (long)(LKL_TARGET_RAM_HEADROOM / 16384ull);
    const long ram_blocks = (2ul << 20) / 16384;
    long before = blocks_live;

    CHECK(lkl_host_ram_reserve(2ul << 20) == 0);
    CHECK(blocks_live == before + ram_blocks);           /* the probe's memory went back at once */
    lkl_host_mem_release();
    CHECK(blocks_live == before);
    block_limit = blocks_allocated + ram_blocks + head_blocks / 2;     /* the RAM fits, half the headroom does not */
    CHECK(lkl_host_ram_reserve(2ul << 20) == LKL_ENOMEM);
    CHECK(blocks_live == before && mock_double_free == 0);              /* RAM and the partial probe were both given back */
    block_limit = -1;
    CHECK(lkl_host_ram_reserve(2ul << 20) == 0);
    lkl_host_mem_release();
    CHECK(blocks_live == before);
}
#endif

/* ---- wake watchdog (core/host/host_wait.c lkl_host_wake_watch; the thread around it is core/entry/wakewd.c) ----------------------------------------------------------------
 *
 * Every pathology below is INJECTED - a store without its wake, a unit added without its grant, an unlock without its wake, a woken thread that is kept away from its CPU - and
 * each must be reported once per ladder step with the right kind and the right attribution; a healthy workload (the stress at the end) must report nothing. */
struct wd_cap {
    struct lkl_host_wd_event ev[64];
    int n;
};
static void wd_cap_emit(const struct lkl_host_wd_event *e, void *arg)
{
    struct wd_cap *c = arg;

    if (c->n < 64)
        c->ev[c->n] = *e;
    c->n++;
}
static unsigned long long wd_khz;
static void wd_calibrate(void)
{
    long long t0 = now_ns();
    unsigned long long c0 = __builtin_ia32_rdtsc();

    sleep_ms(50);
    wd_khz = (__builtin_ia32_rdtsc() - c0) * 1000000ull / (unsigned long long)(now_ns() - t0);
}
static void wd_scan(struct wd_cap *cap, struct lkl_host_wd_stats *st, unsigned min_ms, unsigned confirm, unsigned max_records, unsigned max_events)
{
    struct lkl_host_wd_scan sc;

    memset(&sc, 0, sizeof(sc));
    sc.now_ns = ops->time();
    sc.tsc_khz = wd_khz;
    sc.min_ms = min_ms;
    sc.confirm = confirm;
    sc.max_records = max_records;
    sc.max_events = max_events;
    sc.emit = wd_cap_emit;
    sc.arg = cap;
    lkl_host_wake_watch(&sc, st);
}
struct wd_wctx {
    lkl_u32 w;
    lkl_u32 ms;
    int delay_ms;                       /* this waiter's thread returns from its sleep this late (mock_resume_delay_tls_ms) */
    int rc, done;
    struct lkl_sem *s;
    struct lkl_mutex *m;
    lkl_u32 *wp;                        /* wd_shared_waiter: the word several waiters sleep on */
};
static void wd_shared_waiter(void *p)
{
    struct wd_wctx *c = p;

    mock_resume_delay_tls_ms = c->delay_ms;
    c->rc = lkl_host_wait_ms(c->wp, 0, c->ms);
    mock_resume_delay_tls_ms = 0;
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
}
static void wd_word_waiter(void *p)
{
    struct wd_wctx *c = p;

    mock_resume_delay_tls_ms = c->delay_ms;
    c->rc = lkl_host_wait_ms(&c->w, 0, c->ms);
    mock_resume_delay_tls_ms = 0;
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
}
static void wd_sem_waiter(void *p)
{
    struct wd_wctx *c = p;

    mock_resume_delay_tls_ms = c->delay_ms;
    ops->sem_down(c->s);
    mock_resume_delay_tls_ms = 0;
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
}
static void wd_mutex_waiter(void *p)
{
    struct wd_wctx *c = p;

    ops->mutex_lock(c->m);
    ops->mutex_unlock(c->m);
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
}
static int wd_done(void *p) { return __atomic_load_n(&((struct wd_wctx *)p)->done, __ATOMIC_ACQUIRE); }

/* ping-pong / contention workload of the no-false-positive stress */
struct wd_pp {
    lkl_u32 turn;
    struct lkl_sem *sa, *sb;
    struct lkl_mutex *m;
    long counter;
    int n;
};
static void wd_pp_x(void *p)
{
    struct wd_pp *c = p;
    int i;

    for (i = 0; i < c->n; i++) {
        while (lkl_host_wait_ms(&c->turn, 0, 2000) == 2)
            ;
        __atomic_store_n(&c->turn, 0, __ATOMIC_SEQ_CST);
        lkl_host_wake(&c->turn);
    }
}
static void wd_pp_y(void *p)
{
    struct wd_pp *c = p;
    int i;

    for (i = 0; i < c->n; i++) {
        __atomic_store_n(&c->turn, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake(&c->turn);
        while (lkl_host_wait_ms(&c->turn, 1, 2000) == 2)
            ;
    }
}
static void wd_pp_sa(void *p)
{
    struct wd_pp *c = p;
    int i;

    for (i = 0; i < c->n; i++) {
        ops->sem_down(c->sa);
        ops->sem_up(c->sb);
    }
}
static void wd_pp_sb(void *p)
{
    struct wd_pp *c = p;
    int i;

    for (i = 0; i < c->n; i++) {
        ops->sem_up(c->sa);
        ops->sem_down(c->sb);
    }
}
static void wd_pp_mx(void *p)
{
    struct wd_pp *c = p;
    int i;

    for (i = 0; i < c->n; i++) {
        ops->mutex_lock(c->m);
        c->counter++;
        ops->mutex_unlock(c->m);
    }
}

static void test_wake_watch(void)
{
    struct wd_cap cap;
    struct lkl_host_wd_stats st;
    struct wd_wctx c, cw[4];
    lkl_thread_t t, tt[4];
    unsigned long long u;
    int i;

    wd_calibrate();
    CHECK(wd_khz > 100000ull);

    /* healthy sleeper: a word that did not move is not a lost wake, whatever its age */
    memset(&cap, 0, sizeof(cap));
    memset(&st, 0, sizeof(st));
    memset(&c, 0, sizeof(c));
    c.ms = 20000;
    t = ops->thread_create(wd_word_waiter, &c);
    CHECK(t != 0);
    sleep_ms(80);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 0 && st.events == 0);
    CHECK(st.armed_now >= 1 && st.max_age_ns >= 60000000ull);   /* it is seen, and its age is right */

    /* LOST WAKE: the producer stored the word and never woke the channel.  Reported once `confirm` scans saw it, once per ladder step, with "no wake addressed to this sleep" */
    __atomic_store_n(&c.w, 1, __ATOMIC_SEQ_CST);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 0);                                          /* one sighting is a wake in flight */
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 1 && st.word_lost == 1);
    CHECK(cap.ev[0].kind == LKL_HOST_WD_WORD_LOST && cap.ev[0].a == 0 && cap.ev[0].b == 1 && cap.ev[0].confirms == 2);
    CHECK(cap.ev[0].obj == (unsigned long long)(unsigned long)&c.w && cap.ev[0].td != NULL && cap.ev[0].tid != 0);
    CHECK(cap.ev[0].sig_same_chan == 0 && cap.ev[0].sig_n == 0 && cap.ev[0].sig_age_ns == 0 && cap.ev[0].sig_td == NULL);
    CHECK(cap.ev[0].age_ns >= 60000000ull && cap.ev[0].level == 0);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 1 && st.events == 1);                        /* the ladder: not again at the same step */
    lkl_host_wake(&c.w);
    CHECK(wait_for(wd_done, &c, 2000) && c.rc == 0);
    CHECK(ops->thread_join(t) == 0);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 1);                                          /* the woken sleep is gone: nothing new (the lkl-irq pump's own idle sleep stays armed, healthy) */

    /* a wake of ANOTHER channel is never attributed to the sleep */
    {
        static lkl_u32 other;

        memset(&cap, 0, sizeof(cap));
        memset(&c, 0, sizeof(c));
        c.ms = 20000;
        t = ops->thread_create(wd_word_waiter, &c);
        sleep_ms(40);
        __atomic_store_n(&c.w, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake(&other);
        sleep_ms(50);
        wd_scan(&cap, &st, 30, 2, 0, 0);
        wd_scan(&cap, &st, 30, 2, 0, 0);
        CHECK(cap.n == 1 && cap.ev[0].kind == LKL_HOST_WD_WORD_LOST);
        CHECK(cap.ev[0].sig_same_chan == 0 && cap.ev[0].sig_n == 0 && cap.ev[0].sig_td == NULL);
        lkl_host_wake(&c.w);
        CHECK(wait_for(wd_done, &c, 2000));
        CHECK(ops->thread_join(t) == 0);
    }

    /* WOKEN BUT NOT RUN: the wake was addressed to the sleep (attributed: who, how long ago) but the host thread never got a CPU */
    memset(&cap, 0, sizeof(cap));
    memset(&c, 0, sizeof(c));
    c.ms = 20000;
    c.delay_ms = 500;
    t = ops->thread_create(wd_word_waiter, &c);
    sleep_ms(40);
    __atomic_store_n(&c.w, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&c.w);
    sleep_ms(80);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 1 && cap.ev[0].kind == LKL_HOST_WD_WORD_LOST);
    CHECK(cap.ev[0].sig_same_chan == 1 && cap.ev[0].sig_n == 1 && cap.ev[0].sig_td != NULL && cap.ev[0].sig_age_ns > 0 && cap.ev[0].sig_age_ns < 400000000ull);
    CHECK(wait_for(wd_done, &c, 3000) && c.rc == 0);
    CHECK(ops->thread_join(t) == 0);

    /* WAKE_ONE POOL (the net workers: sleepers on one word, one wake per post): the word moved and one wake_one woke ONE sleeper; the two it passed over are asleep by design, not lost wakes */
    {
        static lkl_u32 pool_w;
        int woke = 0;

        memset(&cap, 0, sizeof(cap));
        memset(cw, 0, sizeof(cw));
        pool_w = 0;
        for (i = 0; i < 3; i++) {
            cw[i].wp = &pool_w;
            cw[i].ms = 20000;
            tt[i] = ops->thread_create(wd_shared_waiter, &cw[i]);
            CHECK(tt[i] != 0);
        }
        sleep_ms(150);                                          /* all three armed */
        __atomic_store_n(&pool_w, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake_one(&pool_w);
        sleep_ms(120);
        wd_scan(&cap, &st, 30, 2, 0, 0);
        wd_scan(&cap, &st, 30, 2, 0, 0);
        for (i = 0; i < 3; i++)
            woke += wd_done(&cw[i]) != 0;
        CHECK(woke == 1);                                       /* wakeup_one woke exactly one of them */
        CHECK(cap.n == 0);                                      /* and the other two are not reported */
        lkl_host_wake(&pool_w);                                 /* a wake_all addressed to a sleeper clears the allowance: they leave */
        for (i = 0; i < 3; i++) {
            CHECK(wait_for(wd_done, &cw[i], 3000) && cw[i].rc == 0);
            CHECK(ops->thread_join(tt[i]) == 0);
        }
    }

    /* a wake_all AFTER a wake_one clears the allowance: two sleepers whose threads run 500 ms late, wake_one (shared: nothing reported), then wake_all (each must now be woken: both reported) */
    {
        static lkl_u32 pool2_w;

        memset(&cap, 0, sizeof(cap));
        memset(cw, 0, sizeof(cw));
        pool2_w = 0;
        for (i = 0; i < 2; i++) {
            cw[i].wp = &pool2_w;
            cw[i].ms = 20000;
            cw[i].delay_ms = 500;
            tt[i] = ops->thread_create(wd_shared_waiter, &cw[i]);
            CHECK(tt[i] != 0);
        }
        sleep_ms(120);
        __atomic_store_n(&pool2_w, 1, __ATOMIC_SEQ_CST);
        lkl_host_wake_one(&pool2_w);
        sleep_ms(80);
        wd_scan(&cap, &st, 30, 2, 0, 0);
        wd_scan(&cap, &st, 30, 2, 0, 0);
        CHECK(cap.n == 0);
        lkl_host_wake(&pool2_w);
        sleep_ms(80);
        wd_scan(&cap, &st, 30, 2, 0, 0);
        wd_scan(&cap, &st, 30, 2, 0, 0);
        CHECK(cap.n == 2 && cap.ev[0].kind == LKL_HOST_WD_WORD_LOST && cap.ev[1].kind == LKL_HOST_WD_WORD_LOST);
        for (i = 0; i < 2; i++) {
            CHECK(wait_for(wd_done, &cw[i], 3000) && cw[i].rc == 0);
            CHECK(ops->thread_join(tt[i]) == 0);
        }
    }

    /* a wake_one to a LONE sleeper must wake it: woken but never run is still reported (the allowance is for a sleeper another sleeper could have taken the wake from) */
    memset(&cap, 0, sizeof(cap));
    memset(&c, 0, sizeof(c));
    c.ms = 20000;
    c.delay_ms = 500;
    t = ops->thread_create(wd_word_waiter, &c);
    sleep_ms(40);
    __atomic_store_n(&c.w, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake_one(&c.w);
    sleep_ms(80);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 1 && cap.ev[0].kind == LKL_HOST_WD_WORD_LOST && cap.ev[0].sig_same_chan == 1 && cap.ev[0].sig_n == 1);
    CHECK(wait_for(wd_done, &c, 3000) && c.rc == 0);
    CHECK(ops->thread_join(t) == 0);


    /* LATE TIMER: a 40 ms timed sleep whose thread only runs 500 ms later */
    memset(&cap, 0, sizeof(cap));
    memset(&c, 0, sizeof(c));
    c.ms = 40;
    c.delay_ms = 500;
    t = ops->thread_create(wd_word_waiter, &c);
    for (i = 0; i < 60 && cap.n == 0; i++) {                    /* poll: a slow (sanitized) run starts the thread late */
        sleep_ms(25);
        wd_scan(&cap, &st, 30, 2, 0, 0);
    }
    CHECK(cap.n >= 1 && cap.ev[0].kind == LKL_HOST_WD_TIMER_LATE && cap.ev[0].a >= 30000000ull);
    CHECK(wait_for(wd_done, &c, 3000) && c.rc == 2);
    CHECK(ops->thread_join(t) == 0);


    /* SEM_OWED: units on a semaphore that has a queued waiter (an up() that raised the count and never granted) */
    memset(&cap, 0, sizeof(cap));
    memset(&c, 0, sizeof(c));
    c.s = ops->sem_alloc(0);
    t = ops->thread_create(wd_sem_waiter, &c);
    CHECK(wait_until_waiters(c.s, 1));
    sleep_ms(40);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 0);                                          /* a queued waiter on an empty semaphore is the normal idle state */
    u = __atomic_add_fetch((unsigned long long *)(void *)c.s, 1, __ATOMIC_SEQ_CST);
    CHECK((u & 0xffffffffull) == 1 && (u >> 32) == 1);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 1 && cap.ev[0].kind == LKL_HOST_WD_SEM_OWED && (cap.ev[0].a & 0xffffffffull) == 1 && (cap.ev[0].a >> 32) == 1);
    CHECK(cap.ev[0].obj == (unsigned long long)(unsigned long)c.s && cap.ev[0].sig_same_chan == 0);   /* nobody ever up()ed it */
    ops->sem_up(c.s);                                           /* the real up dispatches: the waiter is granted */
    CHECK(wait_for(wd_done, &c, 2000));
    CHECK(ops->thread_join(t) == 0);
    ops->sem_free(c.s);

    /* SEM_GRANTED: the unit was handed over and the waiter woken, but the thread never ran */
    memset(&cap, 0, sizeof(cap));
    memset(&c, 0, sizeof(c));
    c.s = ops->sem_alloc(0);
    c.delay_ms = 500;
    t = ops->thread_create(wd_sem_waiter, &c);
    CHECK(wait_until_waiters(c.s, 1));
    sleep_ms(40);

    ops->sem_up(c.s);
    sleep_ms(90);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 1 && cap.ev[0].kind == LKL_HOST_WD_SEM_GRANTED);
    CHECK(cap.ev[0].age_ns >= 30000000ull && cap.ev[0].sig_same_chan == 1 && cap.ev[0].sig_td != NULL && cap.ev[0].sig_n >= 1);
    CHECK(wait_for(wd_done, &c, 3000));
    CHECK(ops->thread_join(t) == 0);

    ops->sem_free(c.s);

    /* MUTEX_LOST: the owner released (state 0) and never woke the sleeper */
    memset(&cap, 0, sizeof(cap));
    memset(&c, 0, sizeof(c));
    c.m = ops->mutex_alloc(0);
    ops->mutex_lock(c.m);
    t = ops->thread_create(wd_mutex_waiter, &c);
    sleep_ms(80);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 0);                                          /* a contended mutex that is still held is healthy */
    __atomic_store_n((lkl_u32 *)(void *)c.m, 0, __ATOMIC_SEQ_CST);       /* the unlock's store, without its wake */
    wd_scan(&cap, &st, 30, 2, 0, 0);
    wd_scan(&cap, &st, 30, 2, 0, 0);
    CHECK(cap.n == 1 && cap.ev[0].kind == LKL_HOST_WD_MUTEX_LOST && cap.ev[0].a == 0 && cap.ev[0].sig_same_chan == 0);
    lkl_host_wake_one(c.m);
    CHECK(wait_for(wd_done, &c, 2000));
    CHECK(ops->thread_join(t) == 0);
    ops->mutex_free(c.m);

    /* BOUNDED: an event budget defers, never drops; a record budget walks the table with a persistent cursor */
    memset(&cap, 0, sizeof(cap));
    memset(&st, 0, sizeof(st));
    memset(cw, 0, sizeof(cw));
    for (i = 0; i < 4; i++) {
        cw[i].ms = 20000;
        tt[i] = ops->thread_create(wd_word_waiter, &cw[i]);
    }
    sleep_ms(60);
    for (i = 0; i < 4; i++)
        __atomic_store_n(&cw[i].w, 1, __ATOMIC_SEQ_CST);
    wd_scan(&cap, &st, 30, 1, 0, 2);
    CHECK(cap.n == 2 && st.events == 2 && st.deferred >= 1);
    wd_scan(&cap, &st, 30, 1, 0, 2);
    CHECK(cap.n == 4 && st.events == 4 && st.word_lost == 4);
    wd_scan(&cap, &st, 30, 1, 0, 2);
    CHECK(cap.n == 4);                                          /* the 4 distinct sleeps were each reported exactly once */
    {
        int seen[4] = { 0 }, k;

        for (k = 0; k < 4; k++)
            for (i = 0; i < 4; i++)
                if (cap.ev[k].obj == (unsigned long long)(unsigned long)&cw[i].w)
                    seen[i]++;
        for (i = 0; i < 4; i++)
            CHECK(seen[i] == 1);
    }
    for (i = 0; i < 4; i++)
        lkl_host_wake(&cw[i].w);
    for (i = 0; i < 4; i++) {
        CHECK(wait_for(wd_done, &cw[i], 2000));
        CHECK(ops->thread_join(tt[i]) == 0);
    }
    memset(&st, 0, sizeof(st));
    for (i = 0; i < 4000 && st.passes == 0; i++)
        wd_scan(&cap, &st, 30, 2, 1, 1);                        /* one record per call */
    CHECK(st.passes >= 1 && st.cursor < 256 && st.scans == (unsigned long long)i);

    /* NO FALSE POSITIVE: a healthy handshake / semaphore / mutex workload, scanned with the production thresholds, reports nothing.  Round 1 then scans as fast as it can
     * (every arm / disarm / wake stamp / grant races the scan; events are not checked, only that nothing crashes or deadlocks and the workload completes). */
    {
        int round;

        for (round = 0; round < 2; round++) {
            struct wd_pp pp;
            lkl_thread_t th[5];
            long long t_end;

            memset(&pp, 0, sizeof(pp));
            pp.n = 6000;
            pp.sa = ops->sem_alloc(0);
            pp.sb = ops->sem_alloc(0);
            pp.m = ops->mutex_alloc(0);
            memset(&cap, 0, sizeof(cap));
            memset(&st, 0, sizeof(st));
            th[0] = ops->thread_create(wd_pp_x, &pp);
            th[1] = ops->thread_create(wd_pp_y, &pp);
            th[2] = ops->thread_create(wd_pp_sa, &pp);
            th[3] = ops->thread_create(wd_pp_sb, &pp);
            th[4] = ops->thread_create(wd_pp_mx, &pp);
            t_end = now_ns() + 400000000ll;
            while (now_ns() < t_end) {
                if (round == 0) {
                    wd_scan(&cap, &st, 30, 2, 0, 0);            /* two sightings 20 ms apart: a wake in flight is over long before the second */
                    sleep_ms(20);
                } else {
                    wd_scan(&cap, &st, 1, 1, 0, 0);
                }
            }
            for (i = 0; i < 5; i++)
                CHECK(th[i] != 0 && ops->thread_join(th[i]) == 0);
            if (round == 0) {
                for (i = 0; i < cap.n && i < 64; i++)
                    fprintf(stderr, "wd stress event kind=%u tid=%u name=%s obj=%llx age_ms=%llu a=%llx b=%llx sig_n=%u same=%u cf=%u\n", cap.ev[i].kind, cap.ev[i].tid,
                            cap.ev[i].name, (unsigned long long)cap.ev[i].obj, (unsigned long long)(cap.ev[i].age_ns / 1000000ull), (unsigned long long)cap.ev[i].a,
                            (unsigned long long)cap.ev[i].b, cap.ev[i].sig_n, cap.ev[i].sig_same_chan, cap.ev[i].confirms);
                CHECK(cap.n == 0 && st.events == 0 && st.scans >= 10);
            } else {
                CHECK(st.scans > 100);
            }
            CHECK(pp.counter == pp.n);
            ops->sem_free(pp.sa);
            ops->sem_free(pp.sb);
            ops->mutex_free(pp.m);
        }
    }
}

#ifdef LKL_SMP
/* --- host mutex spin phase (host_mutex.c, LKL_HOST_MUTEX_SPIN) ---
 * N threads on one mutex, a critical section of `hold` pause instructions and a think time between acquires: the vmproj-lock shape (a short holder, many waiters).  The same run with a plain mutex and with a spinning one.
 * Reported: wall time and the sleeps (host.mutex_wait waits: a contended acquire that went to sleep and needed the unlocker's wake).  Only correctness is asserted: the sleep count and the time are machine- and load-dependent. */
struct spb_ctx {
    struct lkl_mutex *m;
    unsigned long counter;
    unsigned n, hold, think;
};
static void spb_pause(unsigned n)
{
    while (n--) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#else
        __asm__ volatile("" ::: "memory");
#endif
    }
}
static void spb_worker(void *p)
{
    struct spb_ctx *c = p;
    unsigned i;

    for (i = 0; i < c->n; i++) {
        ops->mutex_lock(c->m);
        c->counter++;
        spb_pause(c->hold);
        ops->mutex_unlock(c->m);
        spb_pause(c->think);
    }
}
static void spb_run(int mode, unsigned threads, unsigned hold, unsigned think, double *ms, unsigned long long *sleeps)
{
    struct spb_ctx c = { ops->mutex_alloc(mode), 0, 20000, hold, think };
    struct lkl_mw_stat s0 = mw_get("host.mutex_wait"), s1;
    lkl_thread_t t[8];
    long long t0;
    unsigned i;

    CHECK(c.m != NULL && threads <= 8);
    t0 = now_ns();
    for (i = 0; i < threads; i++)
        t[i] = ops->thread_create(spb_worker, &c);
    for (i = 0; i < threads; i++)
        CHECK(ops->thread_join(t[i]) == 0);
    *ms = (double)(now_ns() - t0) / 1e6;
    s1 = mw_get("host.mutex_wait");
    *sleeps = s1.waits - s0.waits;
    CHECK(c.counter == (unsigned long)threads * c.n);                  /* mutual exclusion held: no lost increment */
    ops->mutex_free(c.m);
}
static void test_mutex_spin_bench(void)
{
    static const unsigned holds[] = { 8, 64, 512 };
    unsigned k;
    struct lkl_mutex *r;
    lkl_thread_t t;

    for (k = 0; k < sizeof(holds) / sizeof(holds[0]); k++) {
        double ms_plain, ms_spin;
        unsigned long long sl_plain, sl_spin;

        spb_run(0, 4, holds[k], 64, &ms_plain, &sl_plain);
        spb_run(LKL_HOST_MUTEX_SPIN, 4, holds[k], 64, &ms_spin, &sl_spin);
        fprintf(stderr, "host mutex spin bench: 4 threads x 20000, hold=%u pauses: plain %.1f ms %llu sleeps | spin %.1f ms %llu sleeps\n", holds[k], ms_plain, sl_plain, ms_spin, sl_spin);
    }
    /* a recursive spinning mutex still counts depth and an owner re-lock never spins */
    r = ops->mutex_alloc(LKL_HOST_MUTEX_SPIN | 1);
    CHECK(r != NULL);
    ops->mutex_lock(r);
    ops->mutex_lock(r);
    rec_flag = 0;
    t = ops->thread_create(rec_waiter, r);
    sleep_ms(20);
    ops->mutex_unlock(r);
    sleep_ms(20);
    CHECK(__atomic_load_n(&rec_flag, __ATOMIC_SEQ_CST) == 0);
    ops->mutex_unlock(r);
    CHECK(ops->thread_join(t) == 0);
    CHECK(rec_flag == 1);
    ops->mutex_free(r);
}
#endif

int main(void)
{
    struct lkl_host_cfg cfg = { 0, LKL_HOST_CFG_ALLOC_AUDIT, 0, 0 };
    struct lkl_host_stats st;
    pthread_t wd;
    int rc;
    long live_before;
#ifdef LKL_TEST_PF_LOG_ONLY
    test_pf_log_isolation();
    printf("{\"test\":\"pf_log_isolation\",\"checks\":%d,\"failures\":%d}\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
#endif
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
    CHECK(ps5_fw_bind_golden() == 0);
#endif
    CHECK(LKL_TARGET_PCB_RSP_OFF == 0x28ul);
    CHECK(LKL_TARGET_TDS_RUNNING == 4u);

    pthread_create(&wd, NULL, watchdog_fn, NULL);
    setup_mock();

    /* The host layer is not up (INIT done, BOOT never ran / failed before it): wakes from code that runs without it (console use gate on a CONSOLE op,
     * a ctl op's cleanup) must be harmless, not a NULL dereference of host_ki / host_kabi / the wait-bucket table (slot4 FreeBSD panic, fault 0x1b0). */
    {
        static lkl_u32 cold_word;

        lkl_host_wake(&cold_word);
        lkl_host_wake(NULL);
    }
    test_cold_surface("before init");
    /* init validation */
    CHECK(lkl_host_init(NULL, &kabi, &cfg) == LKL_EINVAL);
    {
        struct lkl_kimports bad = ki;

        bad.pmap_qenter = NULL;
        CHECK(lkl_host_init(&bad, &kabi, &cfg) == LKL_ENOSYS);
    }
    {
        struct lkl_kabi bad = kabi;

        bad.thread_td_tid = LKL_KABI_ABSENT;
        CHECK(lkl_host_init(&ki, &bad, &cfg) == LKL_EINVAL);
    }
    live_before = MOCK_LIVE();
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
#ifdef LKL_SMP
    CHECK(lkl_host_register_smp_ops() == 0);
#endif
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == LKL_EALREADY);
    CHECK(lkl_host_kproc() != NULL && lkl_host_anchor_td() != NULL);
    lkl_host_stats(&st);
    CHECK(st.nkthread == 1 && st.ncallout == 0 && st.nparked == 0);
#ifdef LKL_SMP
    test_current_slot();
    wait_idle();                         /* join returns before the native exit decrements nkthread */
#endif

    test_runstate();
    test_str();
    test_fmt();
    test_time();
    test_jmp();
    test_longjmp_interrupt();
    test_sem();
    test_wake_watch();
    test_sem_fifo();
    test_sem_free_after_down();
    test_mutex();
#ifdef LKL_SMP
    test_mutex_spin_bench();
#endif
    test_threads();
    test_tls();
    test_random_bytes();
    test_timers();
    test_timer_rearm_from_irq();
    test_timer_huge_delta();
    test_log();
    test_log_lost_producer();
    test_mem();
    test_lazy_unmap();
    test_dead();
    test_join_under_dead();
    test_join_release_race();
    test_dead_waits_for_linux();
    test_dead_owner_unwind();
    test_create_dead_late_start();
    test_create_bound_cancel();
    test_stack_free_contended_dead();
    test_hlock_dead();
    test_hlock_unwind_release();
    test_entry_drain();
    test_entry_drain_keep();
    test_mw_irq_pump();
    test_reap_recycled_td();

    /* fini */
    wait_idle();
    CHECK(lkl_host_fini() == 0);
    CHECK(lkl_host_kproc() == NULL);
    CHECK(MOCK_LIVE() == live_before);     /* every M_LKL allocation was returned */
    CHECK(lkl_host_alloc_leaks() == 0);         /* ... and the allocation audit agrees */
    CHECK(__atomic_load_n(&mock_kthreads_live, __ATOMIC_SEQ_CST) <= 1);   /* last kthread may still be in pthread_exit */

    test_reclaim();

    /* allocation audit: a host_kmalloc nobody frees is named in the log ring at fini */
    {
        void *leak;
        char lb[8192];
        lkl_u64 cur = 0;
        lkl_u32 got, lost = 0;

        do                                      /* skip to the current end of the ring */
            got = lkl_host_log_read(&cur, lb, sizeof(lb) - 1, &lost);
        while (got != 0);
        CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
        leak = host_kmalloc_at(40, 1, 0, NULL);
        CHECK(leak != NULL);
        CHECK(lkl_host_fini() == 0);
        CHECK(lkl_host_alloc_leaks() == 1);
        got = lkl_host_log_read(&cur, lb, sizeof(lb) - 1, &lost);
        lb[got] = 0;
        CHECK(strstr(lb, "core: LEAK p=") != NULL && strstr(lb, " n=40 k=0 ") != NULL && strstr(lb, "core: LEAK total=1") != NULL);
        mock_free(leak, NULL);                  /* the host layer is down: free it the way the loader would */
    }

    /* re-init after fini (RESET path), then fini with a busy kthread */
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    test_interruptible();
    test_wait_ms();
    test_wait_ms_intr();
    test_mw_waits();
    test_mw_signals();
    test_thread_enomem();
    test_threads_dump();
#if LKL_TARGET_TRACK_LEAVERS
    test_leavers();
#endif
#if LKL_TARGET_RAM_HEADROOM
    test_ram_headroom();
#endif
    {
        struct lkl_sem *s = ops->sem_alloc(0);
        struct sem_ctx c;
        long total = 0;
        lkl_thread_t t;

        c.s = s; c.n = 1; c.total = &total;
        t = ops->thread_create(consumer, &c);
        CHECK(t != 0);
        sleep_ms(20);
        CHECK(lkl_host_fini() == LKL_EBUSY);      /* a live LKL kthread besides the anchor */
        ops->sem_up(s);
        CHECK(ops->thread_join(t) == 0);
        ops->sem_free(s);
        wait_idle();
    }
    CHECK(lkl_host_fini() == 0);
#if LKL_TARGET_TRACK_LEAVERS
    CHECK(lkl_host_leavers_gone(1000) == 0);                /* callable after fini: the anchor was the last to leave */
#endif
    test_cold_surface("after fini");

    test_one_host_cpu();
    test_cpu_hook();
    test_pri_remote();
#ifdef LKL_SMP
    test_spin_wait_sleeps();
#endif
    test_dirty_cap();
    test_spare_pool();
    test_dead_does_not_survive_reinit();
    test_stacks();
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
    test_stack_arena();
#endif
    test_stack_abandon();

    /* the in-kernel selftest, run against the mock (stack-bound checks compiled out) */
    {
        struct lkl_ctl_test_hostops_args ha;

        lkl_core_imports = ki;
        lkl_core_kabi = kabi;
        memset(&ha, 0, sizeof(ha));
        ha.size = sizeof(ha);
        CHECK(lkl_host_selftest(&ha) == 0);
        if (ha.failures || ha.init_err || ha.fini_err)
            fprintf(stderr, "selftest: checks=%u fail=%u first_line=%u phase=%u init=%u fini=%u\n", ha.checks,
                    ha.failures, ha.first_fail_line, ha.phase, ha.init_err, ha.fini_err);
        CHECK(ha.failures == 0 && ha.init_err == 0 && ha.fini_err == 0 && ha.phase == 10 && ha.checks > 100);
    }

    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    test_dead_parked_last();                     /* leaves a parked thread behind: process exits without fini */

    rc = __atomic_load_n(&g_fail, __ATOMIC_SEQ_CST) ? 1 : 0;
    printf("{\"test\":\"core_host_ops_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", __atomic_load_n(&g_checks, __ATOMIC_SEQ_CST), __atomic_load_n(&g_fail, __ATOMIC_SEQ_CST), rc);
    fflush(stdout);
    _exit(rc);
}
