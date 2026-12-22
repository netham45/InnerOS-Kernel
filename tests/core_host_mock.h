/*
 * core_host_mock.h - pthread/mmap/memfd stand-ins for the FreeBSD imports the
 * core host layer uses (shared by core_host_ops_host.c and core_mm_host.c).
 * Header-only, static; include after <pthread.h> etc. and lkl_host.h.
 */
#ifndef CORE_HOST_MOCK_H
#define CORE_HOST_MOCK_H

/* ---- mock kernel --------------------------------------------------------- */

struct mock_td {
    unsigned long long kstack;
    int kstack_pages;
    long retval[2];                      /* td_retval */
    void *ucred;                         /* td_ucred */
    int tid;                             /* td_tid: assigned on first use */
    unsigned sigpend[4];                 /* td_siglist: pending FreeBSD signals (sigset_t = 4 x u32, signal n = bit n-1); only core_bridge_host.c fills it */
    int state;                           /* td_state (TDS_RUNNING = 4): lkl_host_thread_runstate */
    void *emuldata;
};
static __thread struct mock_td tls_td = {
    .kstack = 0x1000, .kstack_pages = 8, .ucred = (void *)0x77
};
static int mock_next_tid = 100;
void *(*host_test_curthread)(void);
static void *mock_curthread(void) { if (tls_td.tid == 0) tls_td.tid = __atomic_add_fetch(&mock_next_tid, 1, __ATOMIC_SEQ_CST); return &tls_td; }
/* core/vec policy hooks (host layer calls them): see below for the definitions. */
static int mock_sleep_pri_seen, mock_interrupted_calls, mock_kthread_enomem;
static __thread int mock_endpoint, mock_eintr_once;
/* Wake-watchdog tests: every sleeper that returns from mock_sleep (woken or timed out) first stays away from its interlock for this many ms - a host thread that was woken and
 * never got a CPU (or whose timer ran late).  0 = off. */
static volatile int mock_resume_delay_ms;
static __thread int mock_resume_delay_tls_ms;           /* the same for the calling thread only (a test thread sets it for itself) */
/* Missed-wake tests: mock_eintr_word/val = a word the "producer" stores just before the next PCATCH sleep returns EINTR (the signal ends the sleep, the word had moved without a wake);
 * mock_eintr_late = the next PCATCH sleep that was woken is reported as EINTR instead of 0 (the wake was delivered, a signal got the credit). */
static __thread int mock_eintr_late;
static __thread unsigned *mock_eintr_word;
static __thread unsigned mock_eintr_val;

/* struct mtx stand-in: 8 bytes of lock_object, then the lock word (kabi.mtx_mtx_lock == 8).  The mtx_* imports
 * take the LOCK-WORD pointer; _sleep takes the struct (lock_object) pointer, exactly like the kernel. */
#define MOCK_LOCK_OFF 8
static pthread_mutex_t mock_mu = PTHREAD_MUTEX_INITIALIZER;
struct msleeper {
    struct msleeper *next;
    const void *chan;
    int woken;
    pthread_cond_t cv;
};
static struct msleeper *sleepers;
static long mock_malloc_live;                 /* updated by any thread: read it with MOCK_LIVE() */
#define MOCK_LIVE() __atomic_load_n(&mock_malloc_live, __ATOMIC_SEQ_CST)

static void *mock_malloc(unsigned long size, void *type, int flags)
{
    void *p = (flags & 0x100) ? calloc(1, size) : malloc(size);

    (void)type;
    if (p)
        __atomic_add_fetch(&mock_malloc_live, 1, __ATOMIC_RELAXED);
    return p;
}
/* Rollback-race probe (test_one_host_cpu): a thread marked slow_unlock_armed (the anchor whose CPU confinement the mock refuses) lingers after every mutex release it
 * does - the wait-bucket unlock of its final host_wake_all is the last host state it touches after publishing its failure - and notes whether the creator
 * tore the wait buckets down meanwhile.  The old rollback did (TSAN: bucket destroy vs. the unlock; host_ki/host_kabi and the audit table too). */
static long mock_destroy_n;                   /* mutexes destroyed (host_wait_fini destroys the wait buckets) */
static int mock_slow_free_ms;                 /* >0: arm the pause for the next thread whose pin is refused */
static long mock_rollback_during_free;        /* teardown seen while the failed thread was still using the host layer: must stay 0 */
static __thread int slow_unlock_armed;
static void mock_free(void *p, void *type)
{
    (void)type;
    if (p)
        __atomic_sub_fetch(&mock_malloc_live, 1, __ATOMIC_RELAXED);
    free(p);
}

/* The kernel's lock word holds the owner thread pointer (low bits are flags): the mock does the same so owner-based code (host_hlocks_release_owned) is testable. */
struct mock_lw { unsigned long owner; pthread_mutex_t mu; };
static void mock_mtx_init(void *m, const char *n, const char *t, int o)
{
    struct mock_lw *w = m;

    (void)n; (void)t; (void)o;
    w->owner = 0;
    pthread_mutex_init(&w->mu, NULL);
}
static void mock_mtx_destroy(void *m) { __atomic_add_fetch(&mock_destroy_n, 1, __ATOMIC_SEQ_CST); pthread_mutex_destroy(&((struct mock_lw *)m)->mu); }
static void mock_mtx_lock(void *m, int o, const char *f, int l)
{
    struct mock_lw *w = m;

    (void)o; (void)f; (void)l;
    pthread_mutex_lock(&w->mu);
    __atomic_store_n(&w->owner, (unsigned long)&tls_td, __ATOMIC_RELEASE);
}
static void mock_mtx_unlock(void *m, int o, const char *f, int l)
{
    struct mock_lw *w = m;

    (void)o; (void)f; (void)l;
    __atomic_store_n(&w->owner, 0, __ATOMIC_RELEASE);
    if (slow_unlock_armed) {
        long d0 = __atomic_load_n(&mock_destroy_n, __ATOMIC_SEQ_CST);

        pthread_mutex_unlock(&w->mu);
        usleep((useconds_t)__atomic_load_n(&mock_slow_free_ms, __ATOMIC_SEQ_CST) * 1000u);
        if (__atomic_load_n(&mock_destroy_n, __ATOMIC_SEQ_CST) != d0)
            __atomic_add_fetch(&mock_rollback_during_free, 1, __ATOMIC_SEQ_CST);
        return;
    }
    pthread_mutex_unlock(&w->mu);
}

static int mock_sleep(const void *chan, void *lock, int pri, const char *wm, long long sbt, long long pr, int fl)
{
    struct msleeper s;
    int timedout = 0;

    (void)wm; (void)pr; (void)fl;
    if (pri & 0x100) {
        __atomic_add_fetch(&mock_sleep_pri_seen, 1, __ATOMIC_SEQ_CST);
        if (mock_eintr_once) {
            mock_eintr_once = 0;
            if (mock_eintr_word != NULL) {
                __atomic_store_n(mock_eintr_word, mock_eintr_val, __ATOMIC_SEQ_CST);
                mock_eintr_word = NULL;
            }
            return 4;                       /* EINTR: returns with the interlock still held, like the kernel */
        }
    }
    s.chan = chan;
    s.woken = 0;
    pthread_cond_init(&s.cv, NULL);
    pthread_mutex_lock(&mock_mu);
    s.next = sleepers;
    sleepers = &s;
    if (lock)
        mock_mtx_unlock((char *)lock + MOCK_LOCK_OFF, 0, NULL, 0);   /* registered before the interlock drops */
    if (sbt != 0) {
        struct timespec ts;
        unsigned long long ns = ((unsigned long long)(sbt >> 32) * 1000000000ull) +
                                (((unsigned long long)sbt & 0xffffffffull) * 1000000000ull >> 32);

        clock_gettime(CLOCK_REALTIME, &ts);
        ns += (unsigned long long)ts.tv_nsec;
        ts.tv_sec += (time_t)(ns / 1000000000ull);
        ts.tv_nsec = (long)(ns % 1000000000ull);
        while (!s.woken && pthread_cond_timedwait(&s.cv, &mock_mu, &ts) == 0)
            ;
        timedout = !s.woken;
    } else {
        while (!s.woken)
            pthread_cond_wait(&s.cv, &mock_mu);
    }
    {
        struct msleeper **pp;

        for (pp = &sleepers; *pp != &s; pp = &(*pp)->next)
            ;
        *pp = s.next;
    }
    pthread_mutex_unlock(&mock_mu);
    {
        int dl = __atomic_load_n(&mock_resume_delay_ms, __ATOMIC_RELAXED);

        if (mock_resume_delay_tls_ms > dl)
            dl = mock_resume_delay_tls_ms;
        if (dl > 0)
            usleep((useconds_t)dl * 1000u);
    }
    if (lock)
        mock_mtx_lock((char *)lock + MOCK_LOCK_OFF, 0, NULL, 0);
    pthread_cond_destroy(&s.cv);
    if (!timedout && (pri & 0x100) && mock_eintr_late) {
        mock_eintr_late = 0;
        return 4;                           /* woken, but reported as a signal */
    }
    return timedout ? 35 : 0;
}
static void mock_wake(const void *chan, int one)
{
    struct msleeper *s;

    pthread_mutex_lock(&mock_mu);
    for (s = sleepers; s; s = s->next)
        if (s->chan == chan && !s->woken) {
            s->woken = 1;
            pthread_cond_signal(&s->cv);
            if (one)
                break;
        }
    pthread_mutex_unlock(&mock_mu);
}
static void mock_wakeup(const void *c) { mock_wake(c, 0); }
static void mock_wakeup_one(const void *c) { mock_wake(c, 1); }
static int mock_pause(const char *wm, long long sbt, long long pr, int fl)
{
    (void)wm; (void)pr; (void)fl;
    usleep(1000);
    return 0;
}

/* callout */
struct mcallout {
    struct mcallout *next;
    long long deadline;
    void (*fn)(void *);
    void *arg;
    int pending, running;
};
static pthread_mutex_t cmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ccv = PTHREAD_COND_INITIALIZER, cdone = PTHREAD_COND_INITIALIZER;
static struct mcallout *clist;
static int cstarted;
static long mock_callouts_run;
static volatile int mock_reset_fires_old;               /* test: callout_reset on a pending callout runs the old callback first */

static void clist_remove(struct mcallout *c)
{
    struct mcallout **pp;

    for (pp = &clist; *pp; pp = &(*pp)->next)
        if (*pp == c) {
            *pp = c->next;
            return;
        }
}
static void *callout_thread(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&cmu);
    for (;;) {
        struct mcallout *c = clist;

        if (!c) {
            pthread_cond_wait(&ccv, &cmu);
            continue;
        }
        long long now = now_ns();

        if (now < c->deadline) {
            struct timespec ts;
            long long t = c->deadline;

            clock_gettime(CLOCK_MONOTONIC, &ts);
            (void)ts;
            struct timespec abs;
            clock_gettime(CLOCK_REALTIME, &abs);
            long long ra = (long long)abs.tv_sec * 1000000000ll + abs.tv_nsec + (t - now);
            abs.tv_sec = ra / 1000000000ll;
            abs.tv_nsec = ra % 1000000000ll;
            pthread_cond_timedwait(&ccv, &cmu, &abs);
            continue;
        }
        clist = c->next;
        c->pending = 0;
        c->running = 1;
        pthread_mutex_unlock(&cmu);
        c->fn(c->arg);
        __atomic_add_fetch(&mock_callouts_run, 1, __ATOMIC_RELAXED);
        pthread_mutex_lock(&cmu);
        c->running = 0;
        pthread_cond_broadcast(&cdone);
    }
    return NULL;
}
static void mock_callout_init(void *c, int mp) { (void)mp; memset(c, 0, sizeof(struct mcallout)); }
static int mock_callout_reset(void *cc, long long sbt, long long pr, void (*fn)(void *), void *arg, int cpu, int fl)
{
    struct mcallout *c = cc, **pp;
    long long ns = (long long)(((unsigned long long)sbt >> 32) * 1000000000ull +
                               (((unsigned long long)sbt & 0xffffffffull) * 1000000000ull >> 32));
    int was;

    (void)pr; (void)cpu; (void)fl;
    pthread_mutex_lock(&cmu);
    if (!cstarted) {
        pthread_t t;

        cstarted = 1;
        pthread_create(&t, NULL, callout_thread, NULL);
        pthread_detach(t);
    }
    if (mock_reset_fires_old && c->pending) {
        /* The old callout FIRES while it is being re-armed (the race of host_op_timer_set_oneshot): its callback runs now, after the
         * caller's armed-flag check and before the new arming is registered. */
        void (*ofn)(void *) = c->fn;
        void *oarg = c->arg;

        clist_remove(c);
        c->pending = 0;
        pthread_mutex_unlock(&cmu);
        ofn(oarg);
        pthread_mutex_lock(&cmu);
    }
    was = c->pending;
    if (c->pending)
        clist_remove(c);
    c->fn = fn;
    c->arg = arg;
    c->deadline = now_ns() + ns;
    c->pending = 1;
    for (pp = &clist; *pp && (*pp)->deadline <= c->deadline; pp = &(*pp)->next)
        ;
    c->next = *pp;
    *pp = c;
    pthread_cond_signal(&ccv);
    pthread_mutex_unlock(&cmu);
    return was;
}
static int mock_callout_stop(void *cc, int flags, void (*drain)(void *))
{
    struct mcallout *c = cc;
    int was;

    (void)drain;
    pthread_mutex_lock(&cmu);
    was = c->pending;
    if (c->pending) {
        clist_remove(c);
        c->pending = 0;
    }
    if (flags & 1)
        while (c->running)
            pthread_cond_wait(&cdone, &cmu);
    pthread_mutex_unlock(&cmu);
    return was;
}
static void mock_nanouptime(void *ts)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    ((long long *)ts)[0] = t.tv_sec;
    ((long long *)ts)[1] = t.tv_nsec;
}
static void mock_nanotime(void *ts)
{
    struct timespec t;

    clock_gettime(CLOCK_REALTIME, &t);
    ((long long *)ts)[0] = t.tv_sec;
    ((long long *)ts)[1] = t.tv_nsec;
}
/* Sony's CLOCK_EXT_RAW_NETWORK (id 19) behind kern_clock_gettime: mode 0 = invalid clock id (stock FreeBSD / an old kernel), 1 = the network clock, running mock_net_behind_ns behind
 * nanotime (the console: nanotime is 48 min 21 s fast), 2 = answers success with a zeroed base (the shell has not synced), 3 = answers success with nsec out of range. */
static int mock_net_mode;
static long long mock_net_behind_ns;
static int mock_kern_clock_gettime(long td, int id, void *ts)
{
    long long *o = ts;
    struct timespec t;

    (void)td;
    if (id != 19 || mock_net_mode == 0)
        return 22;
    clock_gettime(CLOCK_REALTIME, &t);
    if (mock_net_mode == 2) { o[0] = 0; o[1] = 0; return 0; }
    if (mock_net_mode == 3) { o[0] = t.tv_sec; o[1] = 2000000000ll; return 0; }
    long long ns = (long long)t.tv_sec * 1000000000ll + t.tv_nsec - mock_net_behind_ns;
    o[0] = ns / 1000000000ll;
    o[1] = ns % 1000000000ll;
    return 0;
}

static unsigned mock_arc4rand_calls, mock_arc4rand_reseed;
static void mock_arc4rand(void *p, unsigned int len, int reseed)   /* FreeBSD arc4rand(ptr, len, reseed): a counter pattern (a test only needs distinguishable bytes) */
{
    unsigned char *b = p;
    unsigned call = ++mock_arc4rand_calls;

    mock_arc4rand_reseed |= (unsigned)reseed;
    for (unsigned int i = 0; i < len; i++)
        b[i] = (unsigned char)(call * 31u + i * 7u + 1u);
}

/* kthreads */
struct mk_start {
    void (*fn)(void *);
    void *arg;
    void *td;
    int ready;
    pthread_mutex_t mu;
    pthread_cond_t cv;
};
static long mock_kthreads_live;
static volatile int mock_hold_threads;                  /* test: a created thread does not start running until this is cleared */
static void *mk_main(void *p)
{
    struct mk_start *s = p;
    void (*fn)(void *) = s->fn;
    void *arg = s->arg;

    pthread_mutex_lock(&s->mu);
    s->td = &tls_td;
    s->ready = 1;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
    while (__atomic_load_n(&mock_hold_threads, __ATOMIC_SEQ_CST))
        usleep(500);
    fn(arg);
    return NULL;
}
static int mock_kthread_pages;                       /* `pages` of the latest kproc_kthread_add */
static int mock_kproc_kthread_add(void (*fn)(void *), void *arg, void **procptr, void **tdptr,
                                  int flags, int pages, const char *pn, const char *fmt, ...)
{
    struct mk_start s;
    pthread_t t;

    (void)flags; (void)pn; (void)fmt;
    __atomic_store_n(&mock_kthread_pages, pages, __ATOMIC_SEQ_CST);
    if (mock_kthread_enomem > 0) {                      /* injected: kernel stack allocation failed (memory pressure) */
        __atomic_sub_fetch(&mock_kthread_enomem, 1, __ATOMIC_SEQ_CST);
        return 12;
    }
    memset(&s, 0, sizeof(s));
    s.fn = fn;
    s.arg = arg;
    pthread_mutex_init(&s.mu, NULL);
    pthread_cond_init(&s.cv, NULL);
    if (*procptr == NULL)
        *procptr = (void *)0x1;
    __atomic_add_fetch(&mock_kthreads_live, 1, __ATOMIC_RELAXED);
    if (pthread_create(&t, NULL, mk_main, &s))
        return EAGAIN;
    pthread_detach(t);
    pthread_mutex_lock(&s.mu);
    while (!s.ready)
        pthread_cond_wait(&s.cv, &s.mu);
    pthread_mutex_unlock(&s.mu);
    *tdptr = s.td;
    return 0;
}
static int mock_exit_delay_ms;                       /* >0: the dying thread stays on the CPU this long between "decrement" and thread_exit (the leaver window) */
static int mock_exit_park;                           /* 1: a dying thread never exits its pthread, so its td (thread-local here) stays mapped like a UMA NOFREE struct thread */
static void mock_kthread_exit(void)
{
    int delay = __atomic_load_n(&mock_exit_delay_ms, __ATOMIC_SEQ_CST);

    if (delay > 0)
        usleep((useconds_t)delay * 1000);
    __atomic_store_n(&tls_td.state, 0, __ATOMIC_SEQ_CST);     /* thread_exit leaves the struct thread TDS_INACTIVE right before cpu_throw */
    __atomic_sub_fetch(&mock_kthreads_live, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&mock_exit_park, __ATOMIC_SEQ_CST))
        usleep(100000);
    pthread_exit(NULL);
}

/* page blocks / KVA through a memfd */
struct mpage { unsigned long long pa; unsigned char live; };
static struct mpage mpages[1 << 18];
static int memfd = -1;
static unsigned long long next_off = 16384;
static long blocks_live, blocks_allocated, block_limit = -1, page_block_calls, mock_refuse_chunks;   /* blocks_* count 16 KiB units (requests of >= 4 pages) */
/* Fragmented-memory model: mock_refuse_contig refuses every request of more than one page (no free run at all); single pages are handed out scattered (a
 * gap page between neighbours, so no two frames are physically adjacent).  pages_* count 4 KiB pages of ALL requests; page_limit (-1: none) bounds the number of
 * single-page allocations that succeed; mock_double_free counts frees of a page that was not live. */
static long pages_live, pages_allocated, page_limit = -1, mock_refuse_contig, mock_double_free, single_calls;
static long mock_slow_contig, mock_refuse_single;     /* next N contiguous requests succeed after 12 ms (a reclaim scan); single-page requests are refused (PS5 memory manager) */
static int kva_live;
#include "lkl_target.h"
/* The native pmap maps whole granules at granule-aligned VAs (FreeBSD 4 KiB; PS5 16 KiB: Sony's pmap_qenter rounds a VA down to 0x4000):
 * kva_alloc returns granule-aligned windows and every qenter/qremove VA is checked, so a layout that is 4 KiB off a group boundary shows up. */
#define MOCK_GRANULE ((unsigned long long)LKL_TARGET_PMAP_GRANULE)
static int mock_pmap_misaligned;

static void *mock_page_block_alloc(unsigned long npages, unsigned long align)
{
    unsigned long long pa;
    unsigned long i;
    long units = (long)(npages / 4 ? npages / 4 : 0);

    (void)align;
    page_block_calls++;
    if (npages == 1)
        single_calls++;
    if (npages == 1 && mock_refuse_single)
        return NULL;
    if (npages > 1 && mock_slow_contig > 0) {
        mock_slow_contig--;
        usleep(12000);
    }
    if (mock_refuse_chunks && npages > 4)
        return NULL;                                    /* fragmented memory: no 1 MiB run, 16 KiB blocks still work */
    if (mock_refuse_contig && npages > 1)
        return NULL;                                    /* no contiguous run at all */
    if (npages == 1 && page_limit >= 0 && pages_allocated >= page_limit)
        return NULL;
    if (block_limit >= 0 && units && blocks_allocated + units > block_limit)
        return NULL;
    pa = next_off;
    next_off += npages * 4096 + (npages == 1 ? 4096 : 0);
    if (ftruncate(memfd, (off_t)next_off))
        abort();
    for (i = 0; i < npages; i++) {
        mpages[(pa >> 12) + i].pa = pa + i * 4096;
        mpages[(pa >> 12) + i].live = 1;
    }
    blocks_allocated += units;
    blocks_live += units;
    pages_allocated += (long)npages;
    pages_live += (long)npages;
    return &mpages[pa >> 12];
}
static void mock_page_block_free(void *m, unsigned long npages)
{
    struct mpage *p = m;
    unsigned long i;

    for (i = 0; i < npages; i++) {
        if (!p[i].live)
            mock_double_free++;
        p[i].live = 0;
    }
    blocks_live -= (long)(npages / 4);
    pages_live -= (long)npages;
}
static void *mock_phys_to_vm_page(unsigned long long pa) { return &mpages[pa >> 12]; }
static void (*mock_kva_grow_hook)(unsigned long long va, unsigned long long size);   /* the PS5 model: pmap_growkernel leaves page-table pages behind the new KVA */
static unsigned long long mock_kva_alloc(unsigned long long size)
{
    void *p = mmap(NULL, size + MOCK_GRANULE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    unsigned long long a;

    if (p == MAP_FAILED)
        return 0;
    a = ((unsigned long long)(uintptr_t)p + MOCK_GRANULE - 1) & ~(MOCK_GRANULE - 1);
    munmap(p, a - (unsigned long long)(uintptr_t)p);                       /* trim the head so the window is exactly [a, a + size) of our mapping */
    if (a + size < (unsigned long long)(uintptr_t)p + size + MOCK_GRANULE)
        munmap((void *)(uintptr_t)(a + size), (unsigned long long)(uintptr_t)p + size + MOCK_GRANULE - (a + size));
    kva_live++;
    if (mock_kva_grow_hook)
        mock_kva_grow_hook(a, size);
    return a;
}
static void (*mock_kva_free_hook)(unsigned long long va, unsigned long long size);   /* the PS5 model: what Sony's kernel_map sees at the moment the range is handed back */
static void mock_kva_free(unsigned long long a, unsigned long long size)
{
    if (mock_kva_free_hook)
        mock_kva_free_hook(a, size);
    munmap((void *)(uintptr_t)a, size);
    kva_live--;
}
static void mock_qenter(unsigned long long va, void **ma, int n)
{
    int i;

    if (va % MOCK_GRANULE || ((unsigned long long)n * 4096) % MOCK_GRANULE)
        mock_pmap_misaligned++;

    for (i = 0; i < n; i++) {
        struct mpage *p = ma[i];
        void *r = mmap((void *)(uintptr_t)(va + (unsigned long long)i * 4096), 4096, PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_FIXED, memfd, (off_t)p->pa);

        if (r == MAP_FAILED)
            abort();
    }
}
static void mock_qremove(unsigned long long va, int n)
{
    if (va % MOCK_GRANULE || ((unsigned long long)n * 4096) % MOCK_GRANULE)
        mock_pmap_misaligned++;
    if (mmap((void *)(uintptr_t)va, (size_t)n * 4096, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        abort();
}

/* cpuset_setthread (LKL_BOOT_F_ONE_HOST_CPU): every call is logged with the id and the CPU bit of the mask; the mask must have exactly one bit set. */
#define MOCK_PIN_MAX 64
static int mock_ncpus = 4;
static int mock_pin_n, mock_pin_rc, mock_pin_badmask;
static struct { int tid, cpu; } mock_pin_log[MOCK_PIN_MAX];
static int mock_cpuset_setthread(int id, void *mask)
{
    const unsigned long long *w = mask;
    int bits = 0, cpu = -1, i, n;

    for (i = 0; i < 32; i++)
        for (int b = 0; b < 64; b++)
            if (w[i] >> b & 1) { bits++; cpu = i * 64 + b; }
    if (bits != 1)
        __atomic_add_fetch(&mock_pin_badmask, 1, __ATOMIC_SEQ_CST);
    n = __atomic_fetch_add(&mock_pin_n, 1, __ATOMIC_SEQ_CST);
    if (n < MOCK_PIN_MAX) { mock_pin_log[n].tid = id; mock_pin_log[n].cpu = cpu; }
    if (mock_pin_rc != 0 && __atomic_load_n(&mock_slow_free_ms, __ATOMIC_SEQ_CST) > 0)
        slow_unlock_armed = 1;
    return mock_pin_rc;
}
static struct lkl_kimports ki;
static struct lkl_kabi kabi;
struct lkl_kimports lkl_core_imports;      /* what the in-blob selftest reads */
struct lkl_kabi lkl_core_kabi;

static void setup_mock(void)
{
    memfd = memfd_create("lklhost", 0);
    host_test_curthread = mock_curthread;
    ki.magic = LKL_KIMPORTS_MAGIC;
    ki.version = LKL_KIMPORTS_VERSION;
    ki.size = sizeof(ki);
    ki.m_lkl = (void *)0x1;
    ki.malloc = mock_malloc;
    ki.free = mock_free;
    ki._sleep = mock_sleep;
    ki.wakeup = mock_wakeup;
    ki.wakeup_one = mock_wakeup_one;
    ki.pause_sbt = mock_pause;
    ki.mtx_init = mock_mtx_init;
    ki.mtx_destroy_ = mock_mtx_destroy;
    ki.mtx_lock_flags_ = mock_mtx_lock;
    ki.mtx_unlock_flags_ = mock_mtx_unlock;
    ki.kproc_kthread_add = (void *)mock_kproc_kthread_add;
    ki.kthread_exit = mock_kthread_exit;
    ki.callout_init = mock_callout_init;
    ki.callout_reset_sbt_on = mock_callout_reset;
    ki.callout_stop_safe = mock_callout_stop;
    ki.nanouptime = mock_nanouptime;
    ki.nanotime = mock_nanotime;
    ki.kern_clock_gettime = (void *)mock_kern_clock_gettime;
    ki.arc4rand = mock_arc4rand;
    ki.cpuset_setthread = mock_cpuset_setthread;
    ki.mp_ncpus = &mock_ncpus;
    ki.page_block_alloc = mock_page_block_alloc;
    ki.page_block_free = mock_page_block_free;
    ki.PHYS_TO_VM_PAGE = mock_phys_to_vm_page;
    ki.kva_alloc = mock_kva_alloc;
    ki.kva_free = mock_kva_free;
    ki.pmap_qenter = mock_qenter;
    ki.pmap_qremove = mock_qremove;
    kabi.magic = LKL_KABI_MAGIC;
    kabi.sizeof_mtx = MOCK_LOCK_OFF + sizeof(struct mock_lw);
    kabi.sizeof_callout = sizeof(struct mcallout);
    kabi.mtx_mtx_lock = MOCK_LOCK_OFF;
    kabi.vm_page_phys_addr = 0;
    kabi.thread_td_kstack = offsetof(struct mock_td, kstack);
    kabi.thread_td_kstack_pages = offsetof(struct mock_td, kstack_pages);
    kabi.thread_td_tid = offsetof(struct mock_td, tid);
    kabi.thread_td_state = offsetof(struct mock_td, state);
    kabi.thread_td_emuldata = offsetof(struct mock_td, emuldata);
}



/* core/vec policy hooks: the test thread is never an endpoint thread (priority 0).  A test may force the
 * interrupted-sleep path by setting mock_sleep_eintr (the mock _sleep then returns EINTR once). */
int lkl_vec_sleep_priority(void) { return mock_endpoint ? 0x100 /* PCATCH */ : 0; }
void lkl_vec_sleep_interrupted(void) { __atomic_add_fetch(&mock_interrupted_calls, 1, __ATOMIC_SEQ_CST); }


#endif

/* The kernel's CPU-quiesce hooks that host_dead.c calls (the kernel lease is not part of these host tests): Linux is never running.
 * tests/core_host_ops_host.c models them itself (HOST_MOCK_OWN_CPU_HOOKS). */
#ifndef HOST_MOCK_OWN_CPU_HOOKS
_Bool lkl_cpu_held_by_self(void) { return 0; }
int lkl_cpu_quiesce_try(void) { return 0; }
#ifdef LKL_SMP
int lkl_cpu_quiesce_confirm(void) { return 0; }
void lkl_cpu_dead_release(void) { }
#endif
void lkl_cpu_quiesce_arm(void (*notify)(void)) { (void)notify; }
void lkl_cpu_dead_mark(void (*unwind)(void)) { (void)unwind; }
void lkl_cpu_dead_clear(void) { }
#endif
