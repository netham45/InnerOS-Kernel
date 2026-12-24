/*
 * dev_blk_host.c - user-space harness for core/dev (virtio-mmio transport,
 * virtio-blk over the kernel-descriptor backend, virtio-net with a virtual router, the
 * virtio-PCI transport on a fake device: dev_vpci_host.inc)
 * against MOCK imports.  The core/dev sources are compiled unchanged with
 * -DLKL_DEV_TEST; this file plays the guest virtio driver (negotiation, ring
 * setup, requests, interrupts) through lkl_dev_iomem_access() and mocks every
 * FreeBSD import (descriptor table, kern_preadv/kern_pwritev with partial
 * transfers, EINTR and error injection, fsync, close) plus the host layer
 * (threads, sems, mutexes, irq sources).  See run.sh.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <stdarg.h>
#include <unistd.h>

#include "lkl_dev.h"
#include "lkl_host.h"
#include "dev_internal.h"                                   /* DEV_BLK_READ_LANES */

/* ---- tiny assertion framework --------------------------------------------------- */
static int g_failed, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s == %lld, want %s == %lld\n", \
    __FILE__, __LINE__, #a, _a, #b, _b); } } while (0)

/* ---- mock host layer (struct lkl_host_operations) -------------------------------- */
static _Atomic long g_mem_outstanding, g_mem_allocs;
static _Atomic int g_threads_live;

static void *mock_mem_alloc(unsigned long n)
{
    unsigned long *p = malloc(n + 16);
    if (!p) return NULL;
    p[0] = n;
    atomic_fetch_add(&g_mem_outstanding, 1);
    atomic_fetch_add(&g_mem_allocs, 1);
    return p + 2;
}
static void mock_mem_free(void *q)
{
    if (!q) return;
    atomic_fetch_sub(&g_mem_outstanding, 1);
    free((unsigned long *)q - 2);
}

struct mock_sem { pthread_mutex_t m; pthread_cond_t c; int n; };
static struct lkl_sem *mock_sem_alloc(int count)
{
    struct mock_sem *s = mock_mem_alloc(sizeof(*s));
    pthread_mutex_init(&s->m, NULL); pthread_cond_init(&s->c, NULL); s->n = count;
    return (struct lkl_sem *)s;
}
static void mock_sem_free(struct lkl_sem *x)
{
    struct mock_sem *s = (struct mock_sem *)x;
    pthread_mutex_destroy(&s->m); pthread_cond_destroy(&s->c); mock_mem_free(s);
}
static void mock_sem_up(struct lkl_sem *x)
{
    struct mock_sem *s = (struct mock_sem *)x;
    pthread_mutex_lock(&s->m); s->n++; pthread_cond_signal(&s->c); pthread_mutex_unlock(&s->m);
}
static _Atomic int g_dead;                                  /* the core is DEAD (HALT with processes flags it before the devices go) */
static int t_td_is_worker(void);
static _Atomic int g_unwound;
static void mock_sem_down(struct lkl_sem *x)
{
    struct mock_sem *s = (struct mock_sem *)x;
    pthread_mutex_lock(&s->m);
    while (s->n == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 5000000L; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&s->c, &s->m, &ts);
        if (s->n == 0 && atomic_load(&g_dead) && t_td_is_worker()) {    /* the real host: DEAD wakes the sleeper and unwinds it out of LKL */
            pthread_mutex_unlock(&s->m);
            atomic_fetch_add(&g_unwound, 1); atomic_fetch_sub(&g_threads_live, 1);
            pthread_exit(NULL);
        }
    }
    s->n--; pthread_mutex_unlock(&s->m);
}
static struct lkl_mutex *mock_mutex_alloc(int r)
{
    pthread_mutex_t *m = mock_mem_alloc(sizeof(*m)); (void)r;
    pthread_mutex_init(m, NULL); return (struct lkl_mutex *)m;
}
static void mock_mutex_free(struct lkl_mutex *m) { pthread_mutex_destroy((pthread_mutex_t *)m); mock_mem_free(m); }
static void mock_mutex_lock(struct lkl_mutex *m) { pthread_mutex_lock((pthread_mutex_t *)m); }
static void mock_mutex_unlock(struct lkl_mutex *m) { pthread_mutex_unlock((pthread_mutex_t *)m); }
int host_op_mutex_trylock(struct lkl_mutex *m)
{
    return pthread_mutex_trylock((pthread_mutex_t *)m) == 0;
}

/* Per-thread "struct thread" identity: workers get their own, main has g_main_td. */
struct mock_td { int is_worker; int id; };
static struct mock_td g_main_td = { 0, 0 };
static _Atomic int g_close_wrong_td, g_install_wrong_td;   /* fd-table ops must run with td == curthread, on a worker */
static _Thread_local struct mock_td *t_td = &g_main_td;
static _Atomic int g_next_td = 1;
static void *mock_curthread(void) { return t_td; }
static int t_td_is_worker(void) { return t_td->is_worker; }
extern void *(*dev_test_curthread)(void);

struct tramp { void (*f)(void *); void *arg; };
static void *tramp_main(void *p)
{
    struct tramp t = *(struct tramp *)p;
    struct mock_td *td = malloc(sizeof(*td));
    free(p);
    td->is_worker = 1; td->id = atomic_fetch_add(&g_next_td, 1);
    t_td = td;
    t.f(t.arg);
    free(td);
    atomic_fetch_sub(&g_threads_live, 1);
    return NULL;
}
static lkl_thread_t mock_thread_create(void (*f)(void *), void *arg)
{
    pthread_t th;
    struct tramp *t = malloc(sizeof(*t));
    t->f = f; t->arg = arg;
    atomic_fetch_add(&g_threads_live, 1);
    if (pthread_create(&th, NULL, tramp_main, t) != 0) { atomic_fetch_sub(&g_threads_live, 1); free(t); return 0; }
    return (lkl_thread_t)th;
}
static int mock_thread_join(lkl_thread_t t) { return pthread_join((pthread_t)t, NULL); }
static void mock_panic(void) { fprintf(stderr, "PANIC host op called\n"); abort(); }

static struct lkl_host_operations g_ops;
static int g_fail_thread_create;
static lkl_thread_t mock_thread_create_maybe_fail(void (*f)(void *), void *arg)
{
    static int n; /* fail the Nth creation when armed */
    if (g_fail_thread_create && ++n == g_fail_thread_create) { n = 0; return 0; }
    return mock_thread_create(f, arg);
}

/* ---- mock lkl.o and host-layer symbols --------------------------------------------- */
#define IRQ_SLOTS 8
static struct irq_src { int inuse; void (*fn)(void *); void *arg; void (*release)(void *); atomic_int pending; } g_irq[IRQ_SLOTS];
static pthread_t g_irq_thread; static int g_irq_thread_run; static pthread_mutex_t g_irq_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_irq_c = PTHREAD_COND_INITIALIZER;
static _Atomic int g_irq_busy;
static _Atomic long g_trigger_count;
static int g_irq_numbers_used;

static void *irq_thread(void *a)
{
    (void)a;
    pthread_mutex_lock(&g_irq_m);
    while (g_irq_thread_run) {
        int any = 0;
        for (int i = 0; i < IRQ_SLOTS; i++)
            if (g_irq[i].inuse && atomic_exchange(&g_irq[i].pending, 0)) {
                void (*fn)(void *) = g_irq[i].fn; void *arg = g_irq[i].arg;
                g_irq_busy = 1;
                pthread_mutex_unlock(&g_irq_m);
                fn(arg);
                pthread_mutex_lock(&g_irq_m);
                g_irq_busy = 0;
                any = 1;
            }
        if (!any) pthread_cond_wait(&g_irq_c, &g_irq_m);
    }
    pthread_mutex_unlock(&g_irq_m);
    return NULL;
}

int lkl_host_irq_src_alloc(void (*fn)(void *), void *arg, void (*release)(void *))
{
    pthread_mutex_lock(&g_irq_m);
    for (int i = 0; i < IRQ_SLOTS; i++)
        if (!g_irq[i].inuse) {
            g_irq[i].inuse = 1; g_irq[i].fn = fn; g_irq[i].arg = arg; g_irq[i].release = release;
            atomic_store(&g_irq[i].pending, 0);
            pthread_mutex_unlock(&g_irq_m);
            return i;
        }
    pthread_mutex_unlock(&g_irq_m);
    return -LKL_ENOMEM;
}
void lkl_host_irq_src_set_class(int src, int source_class)
{
    assert(src >= 0 && src < IRQ_SLOTS &&
           (source_class == LKL_IRQ_SRC_BLOCK ||
            source_class == LKL_IRQ_SRC_NETWORK));
}
void lkl_host_irq_src_free(int src)
{
    void (*rel)(void *); void *arg;
    pthread_mutex_lock(&g_irq_m);
    while (g_irq_busy) { pthread_mutex_unlock(&g_irq_m); usleep(100); pthread_mutex_lock(&g_irq_m); }
    rel = g_irq[src].release; arg = g_irq[src].arg;
    memset(&g_irq[src], 0, sizeof(g_irq[src]));
    pthread_mutex_unlock(&g_irq_m);
    if (rel) rel(arg);
}
void lkl_host_irq_raise(int src)
{
    atomic_store(&g_irq[src].pending, 1);
    pthread_mutex_lock(&g_irq_m); pthread_cond_signal(&g_irq_c); pthread_mutex_unlock(&g_irq_m);
}
int lkl_trigger_irq(int irq) { (void)irq; atomic_fetch_add(&g_trigger_count, 1); return 0; }

static int g_irq_free_next = 1, g_running;
int lkl_get_free_irq(const char *u) { (void)u; g_irq_numbers_used++; return g_irq_free_next++; }
void lkl_put_irq(int i, const char *u) { (void)i; (void)u; g_irq_numbers_used--; }
int lkl_is_running(void) { return g_running; }
int lkl_host_is_dead(void) { return atomic_load(&g_dead); }
int (*lkl_host_ram_exports_live)(void);   /* the gpu device's in-place hold hook (core/host/host.c in the blob and the other host tests): no RAMMAP windows here */
lkl_u64 lkl_host_gpu_guest_bytes;         /* the gpu device's guest-page record (core/host/host.c) */
void *lkl_host_gpu_xferbuf(void) { return NULL; }   /* core/host/host_mem.c (not linked): the gpu device's transfer buffer, never used here */
struct lkl_ram_frame *lkl_ram_frame;      /* core/host/host_mem.c: the gpu device translates guest pages through it (none here) */
lkl_u64 lkl_ram_linear_pa;
/* lkl_host_wait_ms_teardown / lkl_host_wake: one bucket (mutex+cond) for every word; DEAD does not interrupt it (teardown waits are DEAD-agnostic). */
static pthread_mutex_t g_wb_m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_wb_c = PTHREAD_COND_INITIALIZER;
int lkl_host_wait_ms_teardown(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms)
{
    struct timespec ts;
    int r = 0;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000; ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&g_wb_m);
    while (__atomic_load_n(word, __ATOMIC_SEQ_CST) == val)
        if (pthread_cond_timedwait(&g_wb_c, &g_wb_m, &ts) != 0) { r = 2; break; }
    pthread_mutex_unlock(&g_wb_m);
    return r;
}
void lkl_host_wake(const void *word) { (void)word; pthread_mutex_lock(&g_wb_m); pthread_cond_broadcast(&g_wb_c); pthread_mutex_unlock(&g_wb_m); }
/* The missed-wake accounted wait (lkl_mw.h, implemented in core/host/host_wait.c) is the plain wait here; host_mw.c (the counter table) is linked in by run.sh. */
#include "lkl_mw.h"
int lkl_mw_wait_ms_teardown(struct lkl_mw_w *w, lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms) { (void)w; return lkl_host_wait_ms_teardown(word, val, timeout_ms); }
static _Atomic uint64_t g_fake_ns;                       /* nonzero: lkl_mw_now() returns it (the write log's and blkdiag dur's clock) */
lkl_u64 lkl_mw_now(void) { struct timespec ts; uint64_t f = atomic_load(&g_fake_ns); if (f) return f; clock_gettime(CLOCK_MONOTONIC, &ts); return (lkl_u64)ts.tv_sec * 1000000000ull + (lkl_u64)ts.tv_nsec; }
/* lkl_host_hlock_*: the non-unwinding short-section lock */
void *lkl_host_hlock_alloc(void) { pthread_mutex_t *m = mock_mem_alloc(sizeof(*m)); if (m) pthread_mutex_init(m, NULL); return m; }
void lkl_host_hlock_free(void *l) { if (l) { pthread_mutex_destroy(l); mock_mem_free(l); } }
void lkl_host_hlock_lock(void *l) { pthread_mutex_lock(l); }
void lkl_host_hlock_unlock(void *l) { pthread_mutex_unlock(l); }
/* core/bridge/window.c is not part of this harness: the GPU device (core/dev/dev_gpu.c, compiled in through dev_*.c) calls it, the block/net tests never reach it. */
int lkl_win_init(void) { return 0; }
int lkl_win_import_fd_at(int kfd, lkl_u64 wbase, lkl_u64 wlen, void *out) { (void)kfd; (void)wbase; (void)wlen; (void)out; return LKL_ENOSYS; }
int lkl_win_release(lkl_u64 id) { (void)id; return 0; }

/* LKL RAM window: guest buffers and rings live here. */
#define ARENA_BYTES (16u << 20)
static unsigned char *g_arena; static unsigned long g_arena_off;
unsigned long lkl_host_ram_base(void) { return (unsigned long)g_arena; }
unsigned long lkl_host_ram_size(void) { return ARENA_BYTES; }
static void *arena_alloc(unsigned long n)
{
    g_arena_off = (g_arena_off + 63) & ~63ul;
    void *p = g_arena + g_arena_off; g_arena_off += n; assert(g_arena_off <= ARENA_BYTES); return p;
}

/* ---- mock FreeBSD imports ---------------------------------------------------------- */
struct mock_uio { struct iovec *uio_iov; int uio_iovcnt; off_t uio_offset; ssize_t uio_resid; int uio_segflg; int uio_rw; void *uio_td; };
struct mock_file { int real_fd; int refs; };

#define KFD_BASE 100
static struct mock_file *g_kproc_table[32];       /* the kproc "lkl" descriptor table */
static struct mock_file g_files[36];
static _Atomic int g_fdrop_count, g_close_count, g_close_in_worker, g_finstall_count, g_bad_td, g_segflg_bad;
static int g_fget_err, g_finstall_err;

struct inject { int err; int skip; int count; };      /* err returned (no progress) for `count` calls after `skip` */
static struct inject g_inj_read, g_inj_write, g_inj_fsync;
struct rfail { int err; long lo, hi; };
static struct rfail g_rf[36];                         /* persistent read failure of one mock file (g_files index): every read that overlaps [lo, hi) returns err */
static _Atomic int g_max_chunk;                       /* 0 = unlimited bytes per call */
static _Atomic long g_read_calls, g_write_calls, g_fsync_calls;
static _Atomic int g_max_write_iovs;
static _Atomic long g_event_seq; static long g_ev_write_start[8], g_ev_write_end[8], g_ev_fsync[8];
static _Atomic int g_ev_n_write, g_ev_n_fsync;
static _Atomic int g_fsync_by_file[36];                 /* fsync calls per mock file (g_files index) */
static _Atomic int g_fsync_delay_us, g_fsync_active, g_fsync_peak;
static int g_ev_fsync_file[8];                          /* which mock file the n-th logged fsync hit */
static _Atomic int g_write_delay_us;
static _Atomic int g_write_delay_all_us;                /* every write sleeps this long (concurrency tests) */
static _Atomic int g_host_writes_active, g_host_writes_peak;
static _Atomic int g_host_reads_active, g_host_reads_peak;
static _Atomic int g_read_delay_all_us;                 /* continuous short-read pressure */
static _Atomic int g_write_gate_strict, g_write_gate_entered;
static _Atomic long g_write_gate_off, g_read_gate_off;     /* hold a host call at this offset; -2 holds all, -1 disables */
static _Atomic int g_read_gate_min_bytes;                /* optional: block only bulk host reads */
static _Atomic long g_burst_observe_off, g_burst_reads_at_write;
static _Atomic int g_log_events;
/* Every host write call: file index, offset and length.  Each must be 64 KiB aligned and a whole number of 64 KiB blocks, except one that ends at the end of its file (a part
 * file is exactly as long as the geometry says); calls forced short by g_max_chunk are continuations and exempt. end() checks g_bad_writes == 0 for every test. */
#define WLOG_MAX 4096
static struct { long off, len; int file; } g_wlog[WLOG_MAX];
static _Atomic int g_wlog_n, g_bad_writes;
static _Atomic int g_burst_observe_file;               /* g_files index the burst observation is limited to; -1 = any */
static _Atomic int g_write_gate_file = -1;             /* limit the write gate to this g_files index; -1 = every file */
#define BLK_OFF(sector) ((long)((sector) * 512ul) & ~65535l)   /* the host offset of the block a sector lies in */
static pthread_mutex_t g_inj_m = PTHREAD_MUTEX_INITIALIZER;

static int take_inject(struct inject *i)
{
    int e = 0;
    pthread_mutex_lock(&g_inj_m);
    if (i->count > 0) {
        if (i->skip > 0) i->skip--;
        else { e = i->err; i->count--; }
    }
    pthread_mutex_unlock(&g_inj_m);
    return e;
}


/* ---- mock BFS (batch writes, bitmap sync) ------------------------------------------------------------------------------------------------------------------------
 * A model of Sony's compat write path just deep enough for the ordering rule: a host write call that touches >= 2 blocks of which one was never mapped is "risky" (BFS maps the
 * holes, flushes the map, skips the bitmap).  Its completion takes a ticket (g_bfs_completed); the mock bfs_fbc_sync clears every ticket completed before it started (g_bfs_cleared).
 * The rule under test: a thread that completed a risky call makes no other host call (read, write, fsync) before its ticket is cleared (g_bfs_viol counts violations), and when the
 * request is acknowledged nothing is outstanding (completed == cleared).  Disabled unless g_bfs_model is set. */
static _Atomic int g_bfs_model, g_bfs_sync_delay_us, g_bfs_sync_active, g_bfs_sync_peak;
static _Atomic unsigned long long g_bfs_map[36];          /* per mock file: blocks BFS has mapped (blocks < 64) */
static _Atomic long g_bfs_completed, g_bfs_cleared, g_bfs_viol, g_bfs_sync_calls, g_bfs_sync_bad;
static struct inject g_inj_sync;
static pthread_mutex_t g_bfs_m = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local long t_bfs_ticket;

static void bfs_check_ticket(void)
{
    if (t_bfs_ticket != 0) {
        if (atomic_load(&g_bfs_cleared) < t_bfs_ticket) atomic_fetch_add(&g_bfs_viol, 1);
        t_bfs_ticket = 0;
    }
}

static int mock_bfs_sync(void *fs)
{
    long n0; int err, a, peak, d;

    if (fs != NULL) atomic_fetch_add(&g_bfs_sync_bad, 1);                         /* the core passes NULL (all mounts) */
    if (!t_td->is_worker) atomic_fetch_add(&g_bfs_sync_bad, 1);                   /* sleepable worker thread, not the controller */
    atomic_fetch_add(&g_bfs_sync_calls, 1);
    n0 = atomic_load(&g_bfs_completed);
    a = atomic_fetch_add(&g_bfs_sync_active, 1) + 1; peak = atomic_load(&g_bfs_sync_peak);
    while (peak < a && !atomic_compare_exchange_weak(&g_bfs_sync_peak, &peak, a)) ;
    d = atomic_load(&g_bfs_sync_delay_us); if (d) usleep(d);
    atomic_fetch_sub(&g_bfs_sync_active, 1);
    if ((err = take_inject(&g_inj_sync)) != 0) return err;
    pthread_mutex_lock(&g_bfs_m);
    if (atomic_load(&g_bfs_cleared) < n0) atomic_store(&g_bfs_cleared, n0);
    pthread_mutex_unlock(&g_bfs_m);
    return 0;
}
static struct mock_file *mock_lookup(void *td, int fd)
{
    struct mock_td *t = td;
    if (t != t_td || !t->is_worker) atomic_fetch_add(&g_bad_td, 1);   /* I/O must run on a worker with curthread */
    if (fd < KFD_BASE || fd >= KFD_BASE + 32) return NULL;
    return g_kproc_table[fd - KFD_BASE];
}

static _Thread_local int t_write_slot = -1;
static int mock_io_inner(void *td, int fd, struct mock_uio *u, off_t off, int is_write);
static int mock_io(void *td, int fd, struct mock_uio *u, off_t off, int is_write)
{
    struct mock_file *f = (fd >= KFD_BASE && fd < KFD_BASE + 32) ? g_kproc_table[fd - KFD_BASE] : NULL;
    int risky = 0, rc;

    bfs_check_ticket();                                      /* any host call of a thread that completed a risky call needs its sync first */
    if (is_write && f != NULL && atomic_load(&g_bfs_model) && u->uio_resid > 0) {
        const long first = (long)(off >> 16), last = (long)((off + u->uio_resid - 1) >> 16);

        if (last < 64) {
            unsigned long long bits = 0, m = atomic_load(&g_bfs_map[f - g_files]);

            for (long b = first; b <= last; b++) bits |= 1ull << b;
            if (bits & ~m) {                                  /* a hole: BFS maps it (even if the write then fails) */
                atomic_fetch_or(&g_bfs_map[f - g_files], bits);
                risky = last > first;                         /* one block: the single-block path syncs the bitmap itself */
            }
        }
    }
    rc = mock_io_inner(td, fd, u, off, is_write);
    if (risky) t_bfs_ticket = atomic_fetch_add(&g_bfs_completed, 1) + 1;
    return rc;
}
static int mock_io_inner(void *td, int fd, struct mock_uio *u, off_t off, int is_write)
{
    struct mock_file *f = mock_lookup(td, fd);
    int err = take_inject(is_write ? &g_inj_write : &g_inj_read);
    long evstart = 0;
    size_t budget, total = 0;

    if (is_write) {
        int n = atomic_load(&g_max_write_iovs);

        while (n < u->uio_iovcnt && !atomic_compare_exchange_weak(&g_max_write_iovs, &n, u->uio_iovcnt))
            ;
        atomic_fetch_add(&g_write_calls, 1);
    } else {
        atomic_fetch_add(&g_read_calls, 1);
    }
    if (is_write && f != NULL) {
        long len = (long)u->uio_resid;
        int n = atomic_fetch_add(&g_wlog_n, 1);

        if (n < WLOG_MAX) { g_wlog[n].off = (long)off; g_wlog[n].len = len; g_wlog[n].file = (int)(f - g_files); }
        if (!atomic_load(&g_max_chunk) &&
            ((off & 65535) || ((len & 65535) && (off_t)(off + len) != lseek(f->real_fd, 0, SEEK_END))))
            atomic_fetch_add(&g_bad_writes, 1);
    }
    if (is_write && off == atomic_load(&g_burst_observe_off) &&
        (atomic_load(&g_burst_observe_file) < 0 || (f != NULL && f - g_files == atomic_load(&g_burst_observe_file))))
        atomic_store(&g_burst_reads_at_write, atomic_load(&g_read_calls));
    if (f == NULL) return 9;                               /* EBADF */
    if (!is_write && g_rf[f - g_files].err && off < g_rf[f - g_files].hi && off + (long)u->uio_resid > g_rf[f - g_files].lo)
        return g_rf[f - g_files].err;
    if (u->uio_segflg != 1) atomic_fetch_add(&g_segflg_bad, 1);
    if (err) return err;
    if (is_write && atomic_load(&g_log_events)) {
        evstart = atomic_fetch_add(&g_event_seq, 1);
        int n = atomic_fetch_add(&g_ev_n_write, 1);
        t_write_slot = n;
        if (n < 8) g_ev_write_start[n] = evstart;
    }
    if (is_write) {
        int active = atomic_fetch_add(&g_host_writes_active, 1) + 1;
        int peak = atomic_load(&g_host_writes_peak);
        while (peak < active &&
               !atomic_compare_exchange_weak(&g_host_writes_peak, &peak, active))
            ;
    }
    if (!is_write) {
        int active = atomic_fetch_add(&g_host_reads_active, 1) + 1;
        int peak = atomic_load(&g_host_reads_peak);
        while (peak < active &&
               !atomic_compare_exchange_weak(&g_host_reads_peak, &peak, active))
            ;
    }
    if (is_write) { int d = atomic_exchange(&g_write_delay_us, 0); if (d) usleep(d); d = atomic_load(&g_write_delay_all_us); if (d) usleep(d); }
    else { int d = atomic_load(&g_read_delay_all_us); if (d) usleep(d); }
    for (int i = 0; i < 3000 || (is_write && atomic_load(&g_write_gate_strict)); i++) {
        long gate = atomic_load(is_write ? &g_write_gate_off : &g_read_gate_off);

        if (!is_write && u->uio_resid < atomic_load(&g_read_gate_min_bytes))
            break;
        if ((gate != off && gate != -2) ||
            (is_write && atomic_load(&g_write_gate_file) >= 0 && (f - g_files) != atomic_load(&g_write_gate_file)))
            break;
        if (is_write && i == 0)
            atomic_fetch_add(&g_write_gate_entered, 1);
        usleep(1000);
    }
    if (is_write)
        atomic_fetch_sub(&g_host_writes_active, 1);
    if (!is_write)
        atomic_fetch_sub(&g_host_reads_active, 1);
    budget = atomic_load(&g_max_chunk) ? (size_t)atomic_load(&g_max_chunk) : (size_t)-1;
    if (budget > (size_t)u->uio_resid) budget = (size_t)u->uio_resid;
    while (budget > 0 && u->uio_iovcnt > 0) {
        struct iovec *v = u->uio_iov;
        size_t n = v->iov_len < budget ? v->iov_len : budget;
        ssize_t r = is_write ? pwrite(f->real_fd, v->iov_base, n, off + total)
                             : pread(f->real_fd, v->iov_base, n, off + total);
        if (r < 0) return errno;
        if (r == 0) break;                                  /* EOF */
        v->iov_base = (char *)v->iov_base + r; v->iov_len -= (size_t)r;
        total += (size_t)r; budget -= (size_t)r;
        if (v->iov_len == 0) { u->uio_iov++; u->uio_iovcnt--; }
        if ((size_t)r < n) break;
    }
    u->uio_resid -= (ssize_t)total; u->uio_offset = off + (off_t)total;
    if (is_write && atomic_load(&g_log_events)) {
        long e = atomic_fetch_add(&g_event_seq, 1);
        int n = t_write_slot;
        if (n >= 0 && n < 8) g_ev_write_end[n] = e;
    }
    return 0;
}
static int mock_kern_preadv(void *td, int fd, void *uio, long long off) { return mock_io(td, fd, uio, (off_t)off, 0); }
static int mock_kern_pwritev(void *td, int fd, void *uio, long long off) { return mock_io(td, fd, uio, (off_t)off, 1); }
static int mock_kern_fsync(void *td, int fd, _Bool full)
{
    struct mock_file *f = mock_lookup(td, fd); int err;
    (void)full; atomic_fetch_add(&g_fsync_calls, 1); bfs_check_ticket();
    if (f == NULL) return 9;
    if ((err = take_inject(&g_inj_fsync)) != 0) return err;
    atomic_fetch_add(&g_fsync_by_file[f - g_files], 1);
    if (atomic_load(&g_log_events)) {
        int n = atomic_fetch_add(&g_ev_n_fsync, 1);
        if (n < 8) { g_ev_fsync[n] = atomic_fetch_add(&g_event_seq, 1); g_ev_fsync_file[n] = (int)(f - g_files); }
    }
    {
        int active = atomic_fetch_add(&g_fsync_active, 1) + 1, peak = atomic_load(&g_fsync_peak);
        while (peak < active && !atomic_compare_exchange_weak(&g_fsync_peak, &peak, active))
            ;
        int d = atomic_load(&g_fsync_delay_us); if (d) usleep(d);
        atomic_fetch_sub(&g_fsync_active, 1);
    }
    return fsync(f->real_fd) == 0 ? 0 : errno;
}
static int mock_kern_close(void *td, int fd)
{
    struct mock_file *f = (fd >= KFD_BASE && fd < KFD_BASE + 32) ? g_kproc_table[fd - KFD_BASE] : NULL;
    atomic_fetch_add(&g_close_count, 1);
    if (td != (void *)t_td || !t_td->is_worker) atomic_fetch_add(&g_close_wrong_td, 1);   /* td == curthread (INVARIANTS) and a worker: the controller's own table is a different one */
    if (!f) return 9;
    g_kproc_table[fd - KFD_BASE] = NULL;
    if (--f->refs == 0) { close(f->real_fd); f->real_fd = -1; }
    return 0;
}
static void *mock_cap_rights_init(int version, void *rights, ...) { (void)version; memset(rights, 0, 16); return rights; }
static int mock_fget(void *td, int fd, const void *rights, void **fpp)
{
    (void)td; (void)rights;
    if (g_fget_err) return g_fget_err;
    if (fd < 0 || fd >= 36 || g_files[fd].real_fd < 0) return 9;
    g_files[fd].refs++; *fpp = &g_files[fd]; return 0;
}
static int mock_finstall(void *td, void *fp, int *fd, int flags, void *fcaps)
{
    (void)flags; (void)fcaps;
    if (td != (void *)t_td || !t_td->is_worker) atomic_fetch_add(&g_install_wrong_td, 1);   /* fdalloc: lim_cur asserts td == curthread */
    if (g_finstall_err) return g_finstall_err;
    for (int i = 0; i < 32; i++)
        if (!g_kproc_table[i]) { g_kproc_table[i] = fp; ((struct mock_file *)fp)->refs++; *fd = KFD_BASE + i; atomic_fetch_add(&g_finstall_count, 1); return 0; }
    return 24;
}
static int mock_fdrop(void *fp, void *td) { (void)td; atomic_fetch_add(&g_fdrop_count, 1); ((struct mock_file *)fp)->refs--; return 0; }

static struct lkl_kimports g_ki; static struct lkl_kabi g_kabi;
static void fill_tables(void)
{
    memset(&g_ki, 0, sizeof(g_ki)); memset(&g_kabi, 0, sizeof(g_kabi));
    g_ki.magic = LKL_KIMPORTS_MAGIC; g_ki.version = LKL_KIMPORTS_VERSION; g_ki.size = sizeof(g_ki);
    g_ki.kern_preadv = (void *)mock_kern_preadv; g_ki.kern_pwritev = (void *)mock_kern_pwritev;
    g_ki.kern_fsync = (void *)mock_kern_fsync; g_ki.kern_close = (void *)mock_kern_close;
    g_ki.fget = (void *)mock_fget; g_ki.finstall = (void *)mock_finstall; g_ki.fdrop = (void *)mock_fdrop;
    g_ki.cap_rights_init_ = (void *)mock_cap_rights_init;
    g_ki.bfs_fbc_sync = mock_bfs_sync;
    g_kabi.magic = LKL_KABI_MAGIC; g_kabi.version = LKL_KABI_VERSION; g_kabi.size = sizeof(g_kabi);
    g_kabi.uio_uio_iov = offsetof(struct mock_uio, uio_iov);
    g_kabi.uio_uio_iovcnt = offsetof(struct mock_uio, uio_iovcnt);
    g_kabi.uio_uio_offset = offsetof(struct mock_uio, uio_offset);
    g_kabi.uio_uio_resid = offsetof(struct mock_uio, uio_resid);
    g_kabi.uio_uio_segflg = offsetof(struct mock_uio, uio_segflg);
    g_kabi.uio_uio_rw = offsetof(struct mock_uio, uio_rw);
    g_kabi.uio_uio_td = offsetof(struct mock_uio, uio_td);
    g_kabi.sizeof_uio = sizeof(struct mock_uio);
    g_kabi.k_UIO_SYSSPACE = 1;
}

/* ---- guest virtio-mmio driver (the "Linux" side) --------------------------------------- */
struct vdesc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
struct vavail { uint16_t flags, idx, ring[]; };
struct vused_elem { uint32_t id, len; };
struct vused { uint16_t flags, idx; struct vused_elem ring[]; };

struct drv {
    uintptr_t base; int irq; int size;
    struct { struct vdesc *desc; struct vavail *avail; struct vused *used; uint16_t num, next_desc, avail_idx; } q[3];
    uint32_t id;
};

static uint32_t mmio_r(struct drv *d, int off)
{
    uint32_t v = 0;
    int rc = lkl_dev_iomem_access((void *)(d->base + off), &v, 4, 0);
    CHECK_EQ(rc, 0);
    return v;
}
static int mmio_w(struct drv *d, int off, uint32_t v)
{
    return lkl_dev_iomem_access((void *)(d->base + off), &v, 4, 1);
}

static int parse_cmdline_entry(int index, struct drv *d)
{
    const char *p = lkl_dev_virtio_devs;
    for (int i = 0; i <= index; i++) {
        p = strstr(p, " virtio_mmio.device=");
        if (!p) return -1;
        if (i < index) { p += 20; continue; }
        p += 20;
        char *e;
        d->size = (int)strtol(p, &e, 10);
        if (*e != '@') return -1;
        d->base = (uintptr_t)strtoull(e + 1, &e, 16);
        if (*e != ':') return -1;
        d->irq = (int)strtol(e + 1, &e, 10);
        return 0;
    }
    return -1;
}

static int drv_setup_queue(struct drv *d, int qi, int qnum)
{
    struct vdesc *desc = arena_alloc(qnum * 16);
    struct vavail *av = arena_alloc(6 + 2 * qnum);
    struct vused *us = arena_alloc(6 + 8 * qnum);
    memset(desc, 0, qnum * 16); memset(av, 0, 6 + 2 * qnum); memset(us, 0, 6 + 8 * qnum);
    d->q[qi].desc = desc; d->q[qi].avail = av; d->q[qi].used = us; d->q[qi].num = (uint16_t)qnum;
    mmio_w(d, 0x030, qi);
    mmio_w(d, 0x038, qnum);
    mmio_w(d, 0x080, (uint32_t)(uintptr_t)desc);  mmio_w(d, 0x084, (uint32_t)((uintptr_t)desc >> 32));
    mmio_w(d, 0x090, (uint32_t)(uintptr_t)av);    mmio_w(d, 0x094, (uint32_t)((uintptr_t)av >> 32));
    mmio_w(d, 0x0a0, (uint32_t)(uintptr_t)us);    mmio_w(d, 0x0a4, (uint32_t)((uintptr_t)us >> 32));
    mmio_w(d, 0x044, 1);
    return (int)mmio_r(d, 0x044);
}

/* Features the test driver declines, as a stock Linux virtio-blk declines the vendor FUA bit: every
 * existing test then also proves the device grants FEATURES_OK without it (pf69 refused it and no
 * writable disk probed).  The FUA test clears this to negotiate FUA. */
#define T_BLK_F_FUA 63          /* = DEV_BLK_F_FUA (core/dev/dev_internal.h); this file does not include it */
#define T_BLK_F_NONROT 62       /* = DEV_BLK_F_NONROT: the solid-state bit, also declined by a stock driver */
#define T_DECLINE_VENDOR ((1ull << T_BLK_F_FUA) | (1ull << T_BLK_F_NONROT) | (1ull << 61))    /* 61 = DEV_BLK_F_SWAPMAP */
static uint64_t g_drv_decline = T_DECLINE_VENDOR;
extern int dev_blk_file_test_no_cap;
extern unsigned dev_blk_file_test_cache_blocks;

static void drv_probe(struct drv *d, int index, int nqueues, int qnum)
{
    memset(d, 0, sizeof(*d));
    CHECK_EQ(parse_cmdline_entry(index, d), 0);
    CHECK(lkl_dev_ioremap((long)d->base, d->size) != NULL);
    CHECK_EQ(mmio_r(d, 0x000), 0x74726976);
    CHECK_EQ(mmio_r(d, 0x004), 2);
    d->id = mmio_r(d, 0x008);
    mmio_w(d, 0x070, 0);                                   /* reset */
    mmio_w(d, 0x070, 1 | 2);                               /* ACK | DRIVER */
    uint64_t f = 0;
    mmio_w(d, 0x014, 0); f |= mmio_r(d, 0x010);
    mmio_w(d, 0x014, 1); f |= (uint64_t)mmio_r(d, 0x010) << 32;
    CHECK(f & (1ull << 32));                               /* VERSION_1 */
    CHECK(f & (1ull << 29));                               /* EVENT_IDX */
    f &= ~g_drv_decline;
    mmio_w(d, 0x024, 0); mmio_w(d, 0x020, (uint32_t)f);
    mmio_w(d, 0x024, 1); mmio_w(d, 0x020, (uint32_t)(f >> 32));
    mmio_w(d, 0x070, 1 | 2 | 8);                           /* + FEATURES_OK */
    CHECK_EQ(mmio_r(d, 0x070) & 8, 8);
    for (int q = 0; q < nqueues; q++) {
        mmio_w(d, 0x030, q);
        CHECK(mmio_r(d, 0x034) >= (uint32_t)qnum);
        CHECK_EQ(drv_setup_queue(d, q, qnum), 1);
    }
    mmio_w(d, 0x070, 1 | 2 | 8 | 4);                       /* DRIVER_OK */
}

/* Submit a chain of buffers; flags: bit i set in `wr` = device-writable. Returns the head desc. */
static int drv_submit(struct drv *d, int qi, int nbuf, void **buf, uint32_t *len, unsigned wr)
{
    int q = qi; uint16_t num = d->q[q].num;
    uint16_t head = d->q[q].next_desc % num;
    for (int i = 0; i < nbuf; i++) {
        uint16_t idx = (uint16_t)((head + i) % num);
        d->q[q].desc[idx].addr = (uint64_t)(uintptr_t)buf[i];
        d->q[q].desc[idx].len = len[i];
        d->q[q].desc[idx].flags = (uint16_t)(((wr >> i) & 1 ? 2 : 0) | (i + 1 < nbuf ? 1 : 0));
        d->q[q].desc[idx].next = (uint16_t)((head + i + 1) % num);
    }
    d->q[q].next_desc = (uint16_t)(d->q[q].next_desc + nbuf);
    d->q[q].avail->ring[d->q[q].avail_idx % num] = head;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    d->q[q].avail_idx++;
    __atomic_store_n(&d->q[q].avail->idx, d->q[q].avail_idx, __ATOMIC_RELEASE);          /* publish: the device reads it with acquire */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return head;
}
static void drv_notify(struct drv *d, int qi) { CHECK_EQ(mmio_w(d, 0x050, qi), 0); }

static int wait_triggers(long n)
{
    for (int i = 0; i < 10000; i++) {
        if (atomic_load(&g_trigger_count) >= n) return 1;
        usleep(100);
    }
    return 0;
}

static int drv_wait_used(struct drv *d, int qi, int count, int timeout_ms)
{
    for (int i = 0; i < timeout_ms * 10; i++) {
        if (__atomic_load_n(&d->q[qi].used->idx, __ATOMIC_ACQUIRE) >= count) return 1;          /* the device publishes it with release */
        usleep(100);
    }
    return 0;
}

struct blkreq { struct { uint32_t type, prio; uint64_t sector; } *hdr; uint8_t *status; };
static struct blkreq blk_submit_q(struct drv *d, int q, uint32_t type, uint64_t sector, int ndata, void **data, uint32_t *dlen, int dev_writes_data)
{
    struct blkreq r;
    void *buf[18]; uint32_t len[18]; unsigned wr = 0; int n = 0;
    r.hdr = arena_alloc(16); r.status = arena_alloc(1);
    r.hdr->type = type; r.hdr->prio = 0; r.hdr->sector = sector; *r.status = 0xaa;
    buf[n] = r.hdr; len[n] = 16; n++;
    for (int i = 0; i < ndata; i++) { buf[n] = data[i]; len[n] = dlen[i]; if (dev_writes_data) wr |= 1u << n; n++; }
    buf[n] = r.status; len[n] = 1; wr |= 1u << n; n++;
    drv_submit(d, q, n, buf, len, wr);
    return r;
}

static struct blkreq blk_submit(struct drv *d, uint32_t type, uint64_t sector, int ndata, void **data, uint32_t *dlen, int dev_writes_data)
{
    return blk_submit_q(d, 0, type, sector, ndata, data, dlen, dev_writes_data);
}

/* ---- test fixture ------------------------------------------------------------------------ */
#define CAP_SECTORS 2048u                               /* 1 MiB disk */
static char g_path[] = "/tmp/lkl-dev-test-XXXXXX";
static int g_backing_fd;
static int g_booted;
extern int dev_blk_file_test_assume_allocated, dev_blk_file_test_no_read_cache;

static void reset_mocks(void)
{
    memset(&g_inj_read, 0, sizeof(g_inj_read)); memset(&g_inj_write, 0, sizeof(g_inj_write)); memset(&g_inj_fsync, 0, sizeof(g_inj_fsync));
    memset(g_rf, 0, sizeof(g_rf));
    atomic_store(&g_max_chunk, 0); atomic_store(&g_read_calls, 0); atomic_store(&g_write_calls, 0); atomic_store(&g_fsync_calls, 0);
    atomic_store(&g_max_write_iovs, 0);
    atomic_store(&g_fdrop_count, 0); atomic_store(&g_close_count, 0); atomic_store(&g_close_in_worker, 0); atomic_store(&g_close_wrong_td, 0); atomic_store(&g_install_wrong_td, 0); atomic_store(&g_finstall_count, 0);
    atomic_store(&g_host_writes_active, 0);
    atomic_store(&g_host_writes_peak, 0);
    atomic_store(&g_host_reads_active, 0);
    atomic_store(&g_host_reads_peak, 0);
    atomic_store(&g_write_gate_strict, 0);
    atomic_store(&g_write_gate_entered, 0);
    atomic_store(&g_bad_td, 0); atomic_store(&g_segflg_bad, 0); atomic_store(&g_write_delay_us, 0); atomic_store(&g_log_events, 0);
    atomic_store(&g_read_delay_all_us, 0);
    atomic_store(&g_write_gate_off, -1);
    atomic_store(&g_read_gate_off, -1);
    atomic_store(&g_burst_observe_off, -1);
    atomic_store(&g_burst_observe_file, -1); atomic_store(&g_wlog_n, 0); atomic_store(&g_bad_writes, 0); atomic_store(&g_write_gate_file, -1);
    atomic_store(&g_burst_reads_at_write, -1);
    atomic_store(&g_event_seq, 0); atomic_store(&g_ev_n_write, 0); atomic_store(&g_ev_n_fsync, 0); atomic_store(&g_trigger_count, 0);
    dev_blk_file_test_no_read_cache = 1;                    /* the read cache has its own tests (dev_blk_readcache_host.inc) */
    dev_blk_file_test_assume_allocated = 1;                 /* call-shape tests are not about BFS holes; the hole tests clear it */
    atomic_store(&g_bfs_model, 0); atomic_store(&g_bfs_sync_delay_us, 0); atomic_store(&g_bfs_sync_active, 0); atomic_store(&g_bfs_sync_peak, 0);
    for (int i = 0; i < 36; i++) atomic_store(&g_bfs_map[i], 0);
    atomic_store(&g_bfs_completed, 0); atomic_store(&g_bfs_cleared, 0); atomic_store(&g_bfs_viol, 0); atomic_store(&g_bfs_sync_calls, 0); atomic_store(&g_bfs_sync_bad, 0);
    memset(&g_inj_sync, 0, sizeof(g_inj_sync));
    memset((void *)g_fsync_by_file, 0, sizeof(g_fsync_by_file)); atomic_store(&g_fsync_delay_us, 0); atomic_store(&g_fsync_active, 0); atomic_store(&g_fsync_peak, 0);
    g_fget_err = g_finstall_err = 0; g_fail_thread_create = 0;
    memset(g_kproc_table, 0, sizeof(g_kproc_table));
    g_irq_free_next = 1; g_running = 0; g_arena_off = 0;
    memset(g_arena, 0, ARENA_BYTES);
}

static void fresh_backing(size_t bytes)
{
    if (g_backing_fd > 0) close(g_backing_fd);
    g_backing_fd = open(g_path, O_RDWR | O_TRUNC);
    assert(g_backing_fd >= 0);
    uint8_t *pat = malloc(bytes);
    for (size_t i = 0; i < bytes; i++) pat[i] = (uint8_t)((i * 131 + (i >> 9) * 7) & 0xff);
    assert(pwrite(g_backing_fd, pat, bytes, 0) == (ssize_t)bytes);
    free(pat);
    g_files[3].real_fd = g_backing_fd; g_files[3].refs = 1;
}

static int begin_queues(lkl_u32 flags, size_t backing_bytes, size_t capacity_bytes, struct drv *d, int queues)
{
    int id = -1, err;
    struct lkl_boot_disk disk = { .fd = 3, .flags = flags, .size = capacity_bytes };
    reset_mocks();
    fresh_backing(backing_bytes);
    g_files[3].refs = 1;
    g_ops.mem_alloc = mock_mem_alloc;
    err = lkl_dev_init(&g_ki, &g_kabi, &g_ops);
    CHECK_EQ(err, 0);
    err = lkl_dev_blk_add_file(&g_main_td, &disk, (lkl_u32)queues, &id);
    CHECK_EQ(err, 0);
    if (err) return err;
    drv_probe(d, 0, queues, 1024);
    g_booted = 1;
    return 0;
}

static int begin(lkl_u32 flags, size_t backing_bytes, struct drv *d)
{
    return begin_queues(flags, backing_bytes, (size_t)CAP_SECTORS * 512, d, 1);
}

static void end(void)
{
    lkl_dev_fini();
    CHECK_EQ(g_bad_writes, 0);                              /* every host write was whole aligned 64 KiB blocks */
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_threads_live, 0);
    CHECK_EQ(g_irq_numbers_used, 0);
    for (int i = 0; i < IRQ_SLOTS; i++) CHECK(!g_irq[i].inuse);
    g_booted = 0;
}

static uint8_t *file_bytes(size_t off, size_t n)
{
    uint8_t *b = malloc(n);
    assert(pread(g_backing_fd, b, n, off) == (ssize_t)n);
    return b;
}
static uint8_t pat(size_t i) { return (uint8_t)((i * 131 + (i >> 9) * 7) & 0xff); }

static int blk_do(struct drv *d, uint32_t type, uint64_t sector, int ndata, void **data, uint32_t *dlen, int dev_writes, int *used_len)
{
    int before = __atomic_load_n(&d->q[0].used->idx, __ATOMIC_ACQUIRE);
    struct blkreq r = blk_submit(d, type, sector, ndata, data, dlen, dev_writes);
    drv_notify(d, 0);
    CHECK(drv_wait_used(d, 0, before + 1, 5000));
    if (used_len) *used_len = (int)d->q[0].used->ring[before % d->q[0].num].len;
    return *r.status;
}

/* ---- tests ----------------------------------------------------------------------------------- */

static char g_log[16384];                                   /* what the device printed (lkl_printf below) */

static void t_negotiate_and_config(void)
{
    struct drv d;
    struct lkl_dev_file_counts fc0, fc1;
    lkl_dev_file_counts(&fc0);
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    lkl_dev_file_counts(&fc1);
    CHECK_EQ(fc1.part_open - fc0.part_open, 1);              /* one part descriptor installed ... */
    CHECK_EQ(fc1.part_close - fc0.part_close, 0);
    CHECK_EQ(fc1.part_ref - fc0.part_ref, 1);                /* ... from one fget reference, dropped after the install */
    CHECK_EQ(fc1.part_unref - fc0.part_unref, 1);
    CHECK_EQ(d.id, 2);
    CHECK(strstr(lkl_dev_virtio_devs, " virtio_mmio.device=") != NULL);
    uint64_t cap = 0;
    CHECK_EQ(lkl_dev_iomem_access((void *)(d.base + 0x100), &cap, 8, 0), 0);
    CHECK_EQ(cap, CAP_SECTORS);
    CHECK_EQ(mmio_r(&d, 0x034), 1024);
    CHECK_EQ(mmio_r(&d, 0x10c), 254);
    uint64_t f = 0;
    mmio_w(&d, 0x014, 0); f |= mmio_r(&d, 0x010);
    CHECK(f & (1u << 2));                                   /* SEG_MAX offered */
    CHECK(f & (1u << 28));                                  /* INDIRECT_DESC offered */
    CHECK(f & (1u << 9));                                   /* FLUSH offered */
    CHECK(!(f & (1u << 5)));                                /* RO not offered */
    struct lkl_dev_stats st; lkl_dev_stats(&st);
    CHECK_EQ(st.ndevices, 1); CHECK_EQ(st.nworkers, 5 + DEV_BLK_READ_LANES); CHECK_EQ(st.nirq_src, 1);   /* five legacy workers plus the read-only lanes */
    CHECK_EQ(g_finstall_count, 1);
    CHECK_EQ(g_install_wrong_td, 0);                        /* installed by a worker with td == curthread, never the BOOT caller's thread */
    CHECK_EQ(g_fdrop_count, 1);                             /* controller's fget reference dropped after install */
    end();
    CHECK_EQ(g_close_count, 1);                             /* kproc-table descriptor closed once ... */
    CHECK_EQ(g_close_wrong_td, 0);                          /* ... with a thread of the owning kproc, never the caller's */
    CHECK_EQ(g_bad_td, 0);
    lkl_dev_file_counts(&fc1);
    CHECK_EQ(fc1.part_open - fc0.part_open, fc1.part_close - fc0.part_close);   /* nothing left open ... */
    CHECK_EQ(fc1.part_close - fc0.part_close, 1);
    CHECK_EQ(fc1.part_ref - fc0.part_ref, fc1.part_unref - fc0.part_unref);     /* ... and no reference held */
    {   /* the periodic line prints the same four counters (the cumulative bfs-sync line may follow once a risky call ran) */
        char fields[160];
        g_log[0] = 0;
        lkl_dev_file_line();
        snprintf(fields, sizeof(fields), "ps5: stats: host-files part_open=%llu part_close=%llu part_ref=%llu part_unref=%llu\n",
                 (unsigned long long)fc1.part_open, (unsigned long long)fc1.part_close,
                 (unsigned long long)fc1.part_ref, (unsigned long long)fc1.part_unref);
        CHECK(strncmp(g_log, fields, strlen(fields)) == 0);
    }
}

static void t_queue_depth(void)
{
    struct drv d;
    struct blkreq reqs[32];
    void *buffers[32];
    uint32_t bytes = 4096;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    for (unsigned i = 0; i < 32; i++) {
        buffers[i] = arena_alloc(bytes);
        reqs[i] = blk_submit(&d, 0, 8 * i, 1, &buffers[i], &bytes, 1);
    }
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 32, 5000));
    for (unsigned i = 0; i < 32; i++) {
        CHECK_EQ(*reqs[i].status, 0);
        CHECK_EQ(((uint8_t *)buffers[i])[511], pat((size_t)i * bytes + 511));
    }
    CHECK_EQ(g_read_calls, 32);
    end();
}

static void t_block_event_idx(void)
{
    struct drv d;
    struct blkreq reqs[3];
    uint32_t bytes = 512;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    __atomic_store_n(&d.q[0].avail->ring[d.q[0].num], 2, __ATOMIC_RELEASE);
    for (int i = 0; i < 3; i++) {
        void *buffer = arena_alloc(bytes);

        reqs[i] = blk_submit(&d, 0, i, 1, &buffer, &bytes, 1);
        drv_notify(&d, 0);
        CHECK(drv_wait_used(&d, 0, i + 1, 5000));
        CHECK_EQ(*reqs[i].status, 0);
        if (i < 2)
            CHECK_EQ(mmio_r(&d, 0x060), 0);
    }
    CHECK(wait_triggers(1));
    CHECK_EQ(atomic_load(&g_trigger_count), 1);
    CHECK_EQ(mmio_r(&d, 0x060), 1);
    end();
}

static struct blkreq submit_wide(struct drv *d, void *data, int read, int indirect, unsigned segments, uint64_t sector)
{
    enum { UNIT = 4096 };
    const unsigned chain = segments + 2;
    struct blkreq r;
    const unsigned mask = d->q[0].num - 1;
    const unsigned head = d->q[0].next_desc & mask;
    struct vdesc *table = indirect ? arena_alloc(chain * sizeof(*table)) : d->q[0].desc;
    const unsigned start = indirect ? 0 : head;
    const unsigned chain_mask = indirect ? UINT16_MAX : mask;

    r.hdr = arena_alloc(sizeof(*r.hdr));
    r.status = arena_alloc(1);
    r.hdr->type = read ? 0 : 1;
    r.hdr->prio = 0;
    r.hdr->sector = sector;
    *r.status = 0xaa;
    table[start] = (struct vdesc){ (uintptr_t)r.hdr, sizeof(*r.hdr), 1, (start + 1) & chain_mask };
    for (unsigned i = 1; i <= segments; i++)
        table[(start + i) & chain_mask] = (struct vdesc){
            (uintptr_t)data + (i - 1) * UNIT, UNIT, read ? 3 : 1, (start + i + 1) & chain_mask
        };
    table[(start + chain - 1) & chain_mask] = (struct vdesc){ (uintptr_t)r.status, 1, 2, 0 };
    if (indirect)
        d->q[0].desc[head] = (struct vdesc){ (uintptr_t)table, chain * sizeof(*table), 4, 0 };
    d->q[0].next_desc += indirect ? 1 : chain;
    d->q[0].avail->ring[d->q[0].avail_idx & mask] = head;
    d->q[0].avail_idx++;
    __atomic_store_n(&d->q[0].avail->idx, d->q[0].avail_idx, __ATOMIC_RELEASE);
    return r;
}

static void t_wide_sg_io(void)
{
    enum { BYTES = 254 * 4096 };
    struct drv d;
    struct blkreq wr, rd;
    unsigned char *src, *dst;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    src = arena_alloc(BYTES);
    dst = arena_alloc(BYTES);
    for (unsigned i = 0; i < BYTES; i++)
        src[i] = pat(i + 18373);
    atomic_store(&g_max_chunk, 160 * 1024 + 512);
    wr = submit_wide(&d, src, 0, 1, 254, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 1, 5000));
    CHECK_EQ(*wr.status, 0);
    CHECK_EQ(d.q[0].used->ring[0].id, 0);
    CHECK_EQ(d.q[0].used->ring[0].len, 1);
    rd = submit_wide(&d, dst, 1, 0, 254, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 2, 5000));
    CHECK_EQ(*rd.status, 0);
    CHECK_EQ(d.q[0].used->ring[1].id, 1);
    CHECK_EQ(d.q[0].used->ring[1].len, BYTES + 1);
    CHECK(memcmp(src, dst, BYTES) == 0);
    end();
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void t_read_bypasses_queued_writes(void)
{
    enum { WRITES = 4, READ_SECTOR = 16, SWAP_SECTOR = 512, SWAP_READ = 128 << 10 };
    /* The 4 KiB read is in the same 64 KiB dirty bucket as write 0,
     * while the 128 KiB swap readahead is entirely disjoint. */
    struct drv d;
    struct blkreq writes[WRITES];
    uint32_t len = 4096, swap_len = SWAP_READ;
    void *write, *read, *swap_read;
    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    write = arena_alloc(len);
    read = arena_alloc(len);
    swap_read = arena_alloc(swap_len);
    memset(write, 0x93, len);
    atomic_store(&g_write_gate_off, -2);
    for (unsigned i = 0; i < WRITES; i++)
        writes[i] = blk_submit(&d, 1, 128 * i, 1, &write, &len, 0);
    drv_notify(&d, 0);
    long until = now_ms() + 1000;
    while (g_write_calls < WRITES - 1 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, WRITES - 1);
    struct blkreq rd = blk_submit(&d, 0, READ_SECTOR, 1, &read, &len, 1);
    drv_notify(&d, 0);
    until = now_ms() + 500;
    while (*rd.status == 0xaa && now_ms() < until)
        usleep(1000);
    CHECK_EQ(*rd.status, 0);
    CHECK_EQ(((unsigned char *)read)[0], pat(READ_SECTOR * 512));
    CHECK_EQ(g_write_calls, WRITES - 1);
#ifdef WB_TESTS
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), WRITES + 1);
#else
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), 1);
#endif
    struct blkreq swap_rd = blk_submit(&d, 0, SWAP_SECTOR, 1, &swap_read, &swap_len, 1);
    drv_notify(&d, 0);
    until = now_ms() + 500;
    while (*swap_rd.status == 0xaa && now_ms() < until)
        usleep(1000);
    CHECK_EQ(*swap_rd.status, 0);
    CHECK_EQ(((unsigned char *)swap_read)[0], pat(SWAP_SECTOR * 512));
    CHECK_EQ(g_write_calls, WRITES - 1);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, WRITES + 2, 5000));
    for (unsigned i = 0; i < WRITES; i++)
        CHECK_EQ(*writes[i].status, 0);
    end();
}

/* Four blocked bulk host calls retain the old sequential-read parallelism;
 * the fifth worker serves a 72 KiB executable refault before any bulk call returns. */
static void t_bulk_read_budget_preserves_refault(void)
{
    enum { BIG = 1 << 20, SMALL = 72 << 10, BULK = 4 };
    struct drv d;
    struct blkreq bulk[BULK], refault;
    uint32_t big = BIG, small = SMALL;
    void *data, *page;
    const size_t capacity = BULK * BIG + SMALL;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, capacity, capacity, &d, 1), 0);
    data = arena_alloc(BIG);
    page = arena_alloc(SMALL);
    atomic_store(&g_read_gate_min_bytes, BIG);
    atomic_store(&g_read_gate_off, -2);
    for (int i = 0; i < BULK; i++)
        bulk[i] = blk_submit(&d, 0, i * (BIG / 512), 1, &data, &big, 1);
    drv_notify(&d, 0);
    long until = now_ms() + 1000;
    while (g_read_calls < BULK && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_read_calls, BULK);
    refault = blk_submit(&d, 0, BULK * (BIG / 512), 1, &page, &small, 1);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 1, 1000));
    CHECK_EQ(*refault.status, 0);
    CHECK_EQ(((unsigned char *)page)[0], pat(BULK * BIG));
    CHECK_EQ(g_read_calls, BULK + 1);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, BULK + 1, 5000));
    for (int i = 0; i < BULK; i++)
        CHECK_EQ(*bulk[i].status, 0);
    atomic_store(&g_read_gate_min_bytes, 0);
    end();
}

/* Two 8 MiB reads consume the 16 MiB host budget; a third waits even though
 * two bulk workers are free, while the short-read lane remains available. */
static void t_bulk_read_bytes_are_bounded(void)
{
    enum { UNIT = 1 << 20, PARTS = 8, BIG = UNIT * PARTS, BULK = 4, SMALL = 72 << 10 };
    struct drv d;
    struct blkreq bulk[BULK], refault;
    uint32_t lengths[PARTS], small = SMALL;
    void *parts[PARTS], *page;
    const size_t capacity = BULK * BIG + SMALL;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, capacity, capacity, &d, 1), 0);
    void *span = arena_alloc(UNIT);
    page = arena_alloc(SMALL);
    for (int i = 0; i < PARTS; i++) {
        parts[i] = span;
        lengths[i] = UNIT;
    }
    atomic_store(&g_read_gate_min_bytes, BIG);
    atomic_store(&g_read_gate_off, -2);
    for (int i = 0; i < BULK; i++)
        bulk[i] = blk_submit(&d, 0, i * (BIG / 512), PARTS, parts, lengths, 1);
    drv_notify(&d, 0);
    long until = now_ms() + 1000;
    while (g_read_calls < 2 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_read_calls, 2);
    usleep(20000);
    CHECK_EQ(g_read_calls, 2);
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), 0);
    refault = blk_submit(&d, 0, BULK * (BIG / 512), 1, &page, &small, 1);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 1, 1000));
    CHECK_EQ(*refault.status, 0);
    CHECK_EQ(((unsigned char *)page)[0], pat(BULK * BIG));
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, BULK + 1, 5000));
    for (int i = 0; i < BULK; i++)
        CHECK_EQ(*bulk[i].status, 0);
    atomic_store(&g_read_gate_min_bytes, 0);
    end();
}

/* A permanent short-read backlog must not monopolize every free worker:
 * write-through and FLUSH complete while many disjoint reads still wait. */
static void t_short_reads_yield_to_write_and_flush(void)
{
    enum { READS = 256, DISK = 32 << 20 };
    struct drv d;
    struct blkreq reads[READS], write, flush;
    uint32_t small = 4096;
    uint8_t *source;
    void *page;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, DISK, DISK, &d, 1), 0);
    source = arena_alloc(small);
    memset(source, 0x5a, small);
    atomic_store(&g_read_delay_all_us, 50000);              /* long enough that no call of the first batch ends before they are counted */
    for (int i = 0; i < READS; i++) {
        page = arena_alloc(small);
        reads[i] = blk_submit_q(&d, 0, 0, 24 * (1 << 20) / 512, 1, &page, &small, 1);
    }
    drv_notify(&d, 0);
    long until = now_ms() + 500;
    while (atomic_load(&g_read_calls) < 5 + DEV_BLK_READ_LANES && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_read_calls, 5 + DEV_BLK_READ_LANES);        /* the five workers and every read lane run a read; the 256 wait */
    page = source;
    write = blk_submit_q(&d, 0, 1, 12 * (1 << 20) / 512, 1, &page, &small, 0);
    flush = blk_submit_q(&d, 0, 4, 0, 0, NULL, NULL, 0);
    drv_notify(&d, 0);
    until = now_ms() + 3000;
    while ((*flush.status == 0xaa || *write.status == 0xaa) && now_ms() < until)     /* a FLUSH may finish before an unanswered write-through write (blk_pick_write): wait for both */
        usleep(1000);
    CHECK_EQ(*write.status, 0);
    CHECK_EQ(*flush.status, 0);
    CHECK(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE) < READS - 8);
    CHECK(drv_wait_used(&d, 0, READS + 2, 5000));
    for (int i = 0; i < READS; i++)
        CHECK_EQ(*reads[i].status, 0);
    atomic_store(&g_read_delay_all_us, 0);
    end();
}

static void t_active_read_caps_write_merge(void)
{
    enum { HOLD_SECTOR = 128, DATA_SECTOR = 256 };
    uint32_t big = 256 * 1024, mid = 128 * 1024, small = 4096;
    struct drv d;
    struct blkreq r[4], rd;
    void *p, *dst;

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    p = arena_alloc(big);
    dst = arena_alloc(small);
    memset(p, 0x34, big);
    atomic_store(&g_read_gate_off, 0);
    atomic_store(&g_write_gate_off, HOLD_SECTOR * 512);
    rd = blk_submit(&d, 0, 0, 1, &dst, &small, 1);
    r[0] = blk_submit(&d, 1, HOLD_SECTOR, 1, &p, &small, 0);
    r[1] = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    r[2] = blk_submit(&d, 1, DATA_SECTOR, 1, &p, &mid, 0);
    r[3] = blk_submit(&d, 1, DATA_SECTOR + mid / 512, 1, &p, &big, 0);
    drv_notify(&d, 0);
    long until = now_ms() + 1000;
    while ((g_read_calls == 0 || g_write_calls == 0) && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_read_calls, 2);      /* the held read, and the block read the held 4 KiB write needs to fill its 64 KiB block */
    CHECK_EQ(g_write_calls, 1);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 4, 500));
    CHECK_EQ(g_write_calls, 3);     /* 384 KiB total, so two calls while the read is active */
    CHECK_EQ(g_fsync_calls, 1);
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), 4);
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(*r[i].status, 0);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 5, 5000));
    CHECK_EQ(*rd.status, 0);
    end();
}

static void t_outstanding_write_bytes_are_bounded(void)
{
    enum { WRITES = 3, SPAN = 2 << 20, GAP = 64 << 10 };
    struct drv d;
    struct blkreq reqs[WRITES];
    const size_t capacity = WRITES * (SPAN + GAP);
    uint32_t len = SPAN;
    void *src;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, capacity, capacity, &d, 1), 0);
    src = arena_alloc(SPAN);
    memset(src, 0x29, len);
    atomic_store(&g_write_gate_off, -2);
    for (unsigned i = 0; i < WRITES; i++)
        reqs[i] = blk_submit(&d, 1, i * ((SPAN + GAP) / 512), 1, &src, &len, 0);
    drv_notify(&d, 0);
    long until = now_ms() + 500;
    while (g_write_calls < WRITES && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 2);     /* writer slots still available, byte budget exhausted */
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, WRITES, 5000));
    CHECK_EQ(g_write_calls, WRITES);
    for (unsigned i = 0; i < WRITES; i++)
        CHECK_EQ(*reqs[i].status, 0);
    end();
}

static void t_wide_swap_batch(void)
{
    enum { SEGMENTS = 95, BYTES = SEGMENTS * 4096, SECTOR = 8 };
    struct drv d;
    uint32_t first_len = 512;
    void *first, *data;

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    first = arena_alloc(first_len);
    data = arena_alloc(2 * BYTES);
    memset(data, 0x42, BYTES);
    memset((char *)data + BYTES, 0x45, BYTES);
    atomic_store(&g_write_gate_off, 0);
    struct blkreq held = blk_submit(&d, 1, 0, 1, &first, &first_len, 0);
    struct blkreq barrier = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    struct blkreq wr0 = submit_wide(&d, data, 0, 1, SEGMENTS, SECTOR);
    struct blkreq wr1 = submit_wide(&d, (char *)data + BYTES, 0, 0, SEGMENTS, SECTOR + BYTES / 512);
    drv_notify(&d, 0);
    long until = now_ms() + 1500;
    while (g_write_calls == 0 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 1);
#ifdef WB_TESTS
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), 1); /* held write acknowledged */
#else
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), 0);
#endif
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 4, 5000));
    CHECK_EQ(*held.status, 0);
    CHECK_EQ(*barrier.status, 0);
    CHECK_EQ(*wr0.status, 0);
    CHECK_EQ(*wr1.status, 0);
    CHECK_EQ(g_write_calls, 2);
    CHECK_EQ(g_max_write_iovs, 2 * SEGMENTS - 2 * 15 + 2);    /* the two whole-block runs stay direct; the first and last block (15 segments each) are one image each */
    uint8_t *got = file_bytes(SECTOR * 512, 2 * BYTES);
    CHECK(memcmp(got, data, 2 * BYTES) == 0);
    free(got);
    end();
}

#ifdef LKL_SMP
struct queue_kick { struct drv *d; int q, rc; };
static void *kick_queue(void *arg)
{
    struct queue_kick *k = arg;

    k->rc = mmio_w(k->d, 0x050, k->q);
    return NULL;
}

static void t_multiple_queues(void)
{
    struct drv d;
    struct queue_kick kicks[] = {{ &d, 0, -1 }, { &d, 1, -1 }};
    pthread_t notifier;
    struct blkreq wr[2], flush;
    void *buffers[2];
    uint32_t bytes = 16384;
    int used;

    CHECK_EQ(begin_queues(0, (size_t)CAP_SECTORS * 512, (size_t)CAP_SECTORS * 512, &d, 2), 0);
    mmio_w(&d, 0x014, 0);
    CHECK(mmio_r(&d, 0x010) & (1u << 12));
    {
        uint16_t nqueues = 0;

        CHECK_EQ(lkl_dev_iomem_access((void *)(d.base + 0x122), &nqueues, 2, 0), 0);
        CHECK_EQ(nqueues, 2);
    }
    atomic_store(&g_write_delay_all_us, 30000);
    for (int q = 0; q < 2; q++) {
        buffers[q] = arena_alloc(bytes);
        memset(buffers[q], 0x29 + q, bytes);
        wr[q] = blk_submit_q(&d, q, 1, (uint64_t)q * 128, 1, &buffers[q], &bytes, 0);
    }
    assert(pthread_create(&notifier, NULL, kick_queue, &kicks[0]) == 0);
    kick_queue(&kicks[1]);
    assert(pthread_join(notifier, NULL) == 0);
    CHECK_EQ(kicks[0].rc, 0);
    CHECK_EQ(kicks[1].rc, 0);
    flush = blk_submit_q(&d, 1, 4, 0, 0, NULL, NULL, 0);
    drv_notify(&d, 1);
    CHECK(drv_wait_used(&d, 1, 2, 5000));
    CHECK(drv_wait_used(&d, 0, 1, 5000));
    CHECK_EQ(*flush.status, 0);
    for (int q = 0; q < 2; q++) {
        uint8_t *got = file_bytes((size_t)q * 65536, bytes);

        CHECK_EQ(*wr[q].status, 0);
        CHECK(memcmp(got, buffers[q], bytes) == 0);
        free(got);
    }
    memset(buffers[1], 0, bytes);
    CHECK_EQ(blk_do(&d, 0, 128, 1, &buffers[1], &bytes, 1, &used), 0);
    CHECK_EQ(((uint8_t *)buffers[1])[bytes - 1], 0x2a);
    atomic_store(&g_write_delay_all_us, 0);
    end();
}

/* Parked heads keep their transport descriptors but cannot consume write
 * budget or hide a later short read on the same virtqueue. A flush on another
 * queue waits for both the parked older writes and the host calls. */
static void t_parked_write_credit_and_flush(void)
{
    enum { SPAN = 64 << 10, WRITES = 129, DISK = 16 << 20 };
    struct drv d;
    struct blkreq writes[WRITES], other, flush, read, overlap;
    uint32_t len = SPAN, short_len = 4096;
    void *src, *page, *same;
    int base0, base1, before_overlap;

    CHECK_EQ(begin_queues(0, DISK, DISK, &d, 2), 0);
    src = arena_alloc(SPAN);
    page = arena_alloc(short_len);
    same = arena_alloc(short_len);
    memset(src, 0x5c, SPAN);
    atomic_store(&g_write_gate_off, -2);
    base0 = __atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE);
    base1 = __atomic_load_n(&d.q[1].used->idx, __ATOMIC_ACQUIRE);
    for (int i = 0; i < WRITES; i++)
        writes[i] = blk_submit_q(&d, 0, 1, (uint64_t)i * (SPAN / 512), 1, &src, &len, 0);
    drv_notify(&d, 0);
    other = blk_submit_q(&d, 1, 1, 12 * (1 << 20) / 512, 1, &src, &len, 0);
    flush = blk_submit_q(&d, 1, 4, 0, 0, NULL, NULL, 0);
    drv_notify(&d, 1);
    read = blk_submit_q(&d, 0, 0, 15 * (1 << 20) / 512, 1, &page, &short_len, 1);
    drv_notify(&d, 0);
    long until = now_ms() + 1000;
    while (*read.status == 0xaa && now_ms() < until)
        usleep(1000);
    CHECK_EQ(*read.status, 0);
    CHECK_EQ(((uint8_t *)page)[0], pat(15 * (1 << 20)));
    CHECK_EQ(__atomic_load_n(&d.q[1].used->idx, __ATOMIC_ACQUIRE), base1);
    before_overlap = __atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE);
    overlap = blk_submit_q(&d, 0, 0, (WRITES - 1) * (SPAN / 512), 1, &same, &short_len, 1);
    drv_notify(&d, 0);
    usleep(20000);
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), before_overlap);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, base0 + WRITES + 2, 5000));
    CHECK(drv_wait_used(&d, 1, base1 + 2, 5000));
    for (int i = 0; i < WRITES; i++)
        CHECK_EQ(*writes[i].status, 0);
    CHECK_EQ(*other.status, 0);
    CHECK_EQ(*flush.status, 0);
    CHECK_EQ(*overlap.status, 0);
    CHECK_EQ(((uint8_t *)same)[0], 0x5c);
    uint8_t *got = file_bytes(12 * (1 << 20), SPAN);
    CHECK_EQ(got[0], 0x5c);
    CHECK_EQ(got[SPAN - 1], 0x5c);
    free(got);
    end();
}

/* A saturated producer cannot make a second virtqueue wait for its entire
 * admitted backlog of unrelated write-through calls. No merge is possible:
 * each 64 KiB write has a 64 KiB gap. */
static void t_busy_write_queue_yields(void)
{
    enum { WRITES = 129, SPAN = 64 << 10, STRIDE = 128 << 10, DISK = 32 << 20 };
    struct drv d;
    struct blkreq busy[WRITES], other;
    uint32_t len = SPAN;
    void *src;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, DISK, DISK, &d, 2), 0);
    src = arena_alloc(SPAN);
    memset(src, 0x62, SPAN);
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < WRITES; i++)
        busy[i] = blk_submit_q(&d, 0, 1, (uint64_t)i * (STRIDE / 512), 1, &src, &len, 0);
    drv_notify(&d, 0);
    long until = now_ms() + 500;
    while (g_write_calls < 3 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 3);
    other = blk_submit_q(&d, 1, 1, 24 * (1 << 20) / 512, 1, &src, &len, 0);
    drv_notify(&d, 1);
    CHECK_EQ(*other.status, 0xaa);
    atomic_store(&g_write_delay_all_us, 3000);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 1, 1, 5000));
    CHECK_EQ(*other.status, 0);
    CHECK(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE) < WRITES - 8);
    CHECK(drv_wait_used(&d, 0, WRITES, 5000));
    for (int i = 0; i < WRITES; i++)
        CHECK_EQ(*busy[i].status, 0);
    uint8_t *got = file_bytes(24 * (1 << 20), SPAN);
    CHECK_EQ(got[0], 0x62);
    CHECK_EQ(got[SPAN - 1], 0x62);
    free(got);
    atomic_store(&g_write_delay_all_us, 0);
    end();
}

/* A later overlapping write cannot clobber the snapshot of an accepted read
 * that is still inside the host preadv, even when it came from another vq. */
static void t_read_snapshot_precedes_later_write(void)
{
    struct drv d;
    struct blkreq read, write;
    uint32_t len = 4096;
    void *page, *src;
    const uint64_t sector = 256;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512,
                          (size_t)CAP_SECTORS * 512, &d, 2), 0);
    page = arena_alloc(len);
    src = arena_alloc(len);
    memset(src, 0x7d, len);
    atomic_store(&g_read_gate_off, (long)sector * 512);
    read = blk_submit_q(&d, 0, 0, sector, 1, &page, &len, 1);
    drv_notify(&d, 0);
    long until = now_ms() + 500;
    while (g_read_calls == 0 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_read_calls, 1);
    write = blk_submit_q(&d, 1, 1, sector, 1, &src, &len, 0);
    drv_notify(&d, 1);
    usleep(20000);
    CHECK_EQ(g_write_calls, 0);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 1, 5000));
    CHECK(drv_wait_used(&d, 1, 1, 5000));
    CHECK_EQ(*read.status, 0);
    CHECK_EQ(*write.status, 0);
    CHECK_EQ(((uint8_t *)page)[0], pat(sector * 512));
    uint8_t *got = file_bytes(sector * 512, len);
    CHECK_EQ(got[0], 0x7d);
    free(got);
    end();
}

/* A single oversize request may borrow the whole disk byte budget. Its
 * successor stays parked and reports its own later host I/O error. */
static void t_parked_oversize_and_error(void)
{
    enum { UNIT = 1 << 20, PARTS = 9, DISK = 16 << 20 };
    struct drv d;
    struct blkreq large, later, flush;
    uint32_t sizes[PARTS], small_len = 4096;
    void *parts[PARTS], *src;

    CHECK_EQ(begin_queues(0, DISK, DISK, &d, 2), 0);
    src = arena_alloc(UNIT);
    memset(src, 0x28, UNIT);
    for (int i = 0; i < PARTS; i++) {
        parts[i] = src;
        sizes[i] = UNIT;
    }
    atomic_store(&g_write_gate_off, -2);
    large = blk_submit_q(&d, 0, 1, 0, PARTS, parts, sizes, 0);
    drv_notify(&d, 0);
    long until = now_ms() + 500;
    while (g_write_calls == 0 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 1);
    later = blk_submit_q(&d, 1, 1, 12 * UNIT / 512, 1, &src, &small_len, 0);
    flush = blk_submit_q(&d, 1, 4, 0, 0, NULL, NULL, 0);
    drv_notify(&d, 1);
    CHECK_EQ(__atomic_load_n(&d.q[1].used->idx, __ATOMIC_ACQUIRE), 0);
    CHECK_EQ(*later.status, 0xaa);
    g_inj_write.err = 5; g_inj_write.skip = 0; g_inj_write.count = 1;
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 1, 5000));
    CHECK(drv_wait_used(&d, 1, 2, 5000));
    CHECK_EQ(*large.status, 0);
    CHECK_EQ(*later.status, 1);
    CHECK_EQ(*flush.status, 0);
    uint8_t *got = file_bytes(0, 4096);
    CHECK_EQ(got[0], 0x28);
    free(got);
    end();
}

/* A full 8 MiB of older admitted writes leaves no credit for an 8 MiB
 * parked write. Admitting a younger overlapping 4 KiB write instead would
 * trap the latter behind the former forever after the older writes drain. */
static void t_parked_oldest_credit_inversion(void)
{
    enum { FIRST = 128, SPAN = 64 << 10, STRIDE = 128 << 10, UNIT = 1 << 20,
           DISK = 32 << 20, LARGE_SECTOR = 20 * UNIT / 512 };
    struct drv d;
    struct blkreq initial[FIRST], large, younger, flush;
    uint32_t small = SPAN, tiny = 4096, lengths[8];
    void *src, *big, *pieces[8];
    long until;

    CHECK_EQ(begin_queues(0, DISK, DISK, &d, 2), 0);
    src = arena_alloc(SPAN);
    big = arena_alloc(UNIT);
    memset(src, 0x3b, SPAN);
    memset(big, 0x7b, UNIT);
    for (int i = 0; i < 8; i++) {
        pieces[i] = big;
        lengths[i] = UNIT;
    }
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < FIRST; i++)
        initial[i] = blk_submit_q(&d, 0, 1, (uint64_t)i * STRIDE / 512,
                                  1, &src, &small, 0);
    large = blk_submit_q(&d, 0, 1, LARGE_SECTOR, 8, pieces, lengths, 0);
    drv_notify(&d, 0);
    younger = blk_submit_q(&d, 1, 1, LARGE_SECTOR, 1, &src, &tiny, 0);
    flush = blk_submit_q(&d, 1, 4, 0, 0, NULL, NULL, 0);
    drv_notify(&d, 1);
    until = now_ms() + 500;
    while (atomic_load(&g_write_calls) < 3 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 3);
    CHECK_EQ(*large.status, 0xaa);
    CHECK_EQ(*younger.status, 0xaa);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, FIRST + 1, 5000));
    CHECK(drv_wait_used(&d, 1, 2, 5000));
    for (int i = 0; i < FIRST; i++)
        CHECK_EQ(*initial[i].status, 0);
    CHECK_EQ(*large.status, 0);
    CHECK_EQ(*younger.status, 0);
    CHECK_EQ(*flush.status, 0);
    uint8_t *got = file_bytes(LARGE_SECTOR * 512, tiny);
    CHECK_EQ(got[0], 0x3b);       /* younger overlapping write won in issue order */
    free(got);
    end();
}

/* A guest request larger than the admission byte budget must run alone.
 * Its younger overlapping write in another VQ cannot steal its credit. */
static void t_parked_oversize_overlap(void)
{
    enum { UNIT = 1 << 20, DISK = 16 << 20, SECTOR = 2 * UNIT / 512 };
    struct drv d;
    struct blkreq first, large, younger;
    uint32_t first_len = UNIT, short_len = 4096, sizes[9];
    void *src, *parts[9];

    CHECK_EQ(begin_queues(0, DISK, DISK, &d, 2), 0);
    src = arena_alloc(UNIT);
    memset(src, 0x31, UNIT);
    for (int i = 0; i < 9; i++) {
        parts[i] = src;
        sizes[i] = UNIT;
    }
    atomic_store(&g_write_gate_off, -2);
    first = blk_submit_q(&d, 0, 1, 0, 1, &src, &first_len, 0);
    large = blk_submit_q(&d, 0, 1, SECTOR, 9, parts, sizes, 0);
    drv_notify(&d, 0);
    younger = blk_submit_q(&d, 1, 1, SECTOR, 1, &src, &short_len, 0);
    drv_notify(&d, 1);
    CHECK_EQ(*large.status, 0xaa);
    CHECK_EQ(*younger.status, 0xaa);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 2, 5000));
    CHECK(drv_wait_used(&d, 1, 1, 5000));
    CHECK_EQ(*first.status, 0);
    CHECK_EQ(*large.status, 0);
    CHECK_EQ(*younger.status, 0);
    end();
}

/* Deterministic cross-VQ write churn: parked credit, repeated overlap and
 * disjoint ranges all make progress without an extra guest notification. */
static void t_cross_vq_overlap_credit_stress(void)
{
    enum { WRITES = 220, DISK = 32 << 20, UNIT = 1 << 20 };
    struct drv d;
    struct blkreq jobs[WRITES];
    int count[2] = { 0, 0 };
    uint32_t seed = 0x6e5a1207, len;
    uint64_t last = 0;
    void *src;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, DISK, DISK, &d, 2), 0);
    src = arena_alloc(UNIT);
    memset(src, 0x9a, UNIT);
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < WRITES; i++) {
        int q = i & 1;
        uint64_t sector;

        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
        len = (seed & 7u) == 0 ? UNIT : 65536;
        sector = i % 7 == 0 ? last : (uint64_t)((seed >> 7) % 192u) * (UNIT / 512 / 8);
        jobs[i] = blk_submit_q(&d, q, 1, sector, 1, &src, &len, 0);
        count[q]++;
        last = sector;
    }
    drv_notify(&d, 0);
    drv_notify(&d, 1);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, count[0], 5000));
    CHECK(drv_wait_used(&d, 1, count[1], 5000));
    for (int i = 0; i < WRITES; i++)
        CHECK_EQ(*jobs[i].status, 0);
    end();
}

#endif

/* HALT with processes raises DEAD before the devices are torn down.  DEAD wakes every thread asleep in a host semaphore and unwinds it, so a worker
 * parked there for its next job exited WITHOUT closing the backend descriptor (which lives in the kproc's table: only a worker can close it), and
 * teardown skipped the close request under DEAD.  The descriptor must still be closed, by a worker, exactly once; no guest request may run. */
static void t_dead_before_fini(void)
{
    struct drv d;
    int jobs_before;

    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    CHECK_EQ(g_finstall_count, 1);
    CHECK_EQ(g_close_count, 0);
    jobs_before = atomic_load(&g_bad_td);
    usleep(150000);                                          /* every worker is parked waiting for work */
    atomic_store(&g_dead, 1);
    usleep(100000);                                          /* DEAD raised: whatever was asleep in a semaphore has been unwound */
    lkl_dev_fini();                                          /* devices go after DEAD, as in lkl_core_teardown */
    CHECK_EQ(g_close_count, 1);                              /* the descriptor was closed ... */
    CHECK_EQ(g_close_wrong_td, 0);                           /* ... by a thread of the owning kproc */
    CHECK_EQ(atomic_load(&g_unwound), 0);                    /* no worker was unwound before its cleanup */
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_threads_live, 0);
    CHECK_EQ(atomic_load(&g_bad_td), jobs_before);
    atomic_store(&g_dead, 0);
    g_booted = 0;
}

static void t_write_read_multi_iov(void)
{
    struct drv d; int used;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    void *wb[16], *rb[16];
    uint32_t lens[16];

    for (unsigned i = 0; i < 16; i++) {
        lens[i] = 512 * (1 + (i & 1));
        wb[i] = arena_alloc(lens[i]);
        rb[i] = arena_alloc(lens[i]);
        memset(wb[i], (int)i + 1, lens[i]);
    }
    CHECK_EQ(blk_do(&d, 1, 8, 16, wb, lens, 0, &used), 0);
    CHECK_EQ(used, 1);                                      /* write: only the status byte is device-written */
    uint8_t *got = file_bytes(8 * 512, 24 * 512);
    CHECK_EQ(blk_do(&d, 0, 8, 16, rb, lens, 1, &used), 0);
    CHECK_EQ(used, 24 * 512 + 1);                           /* data bytes + status */
    for (size_t i = 0, off = 0; i < 16; off += lens[i++]) {
        CHECK(memcmp(got + off, wb[i], lens[i]) == 0);
        CHECK(memcmp(rb[i], wb[i], lens[i]) == 0);
    }
    free(got);
    CHECK_EQ(g_segflg_bad, 0);
    struct lkl_dev_stats st; lkl_dev_stats(&st);
    CHECK_EQ(st.blk_read_ops, 1); CHECK_EQ(st.blk_read_bytes, 24 * 512);
    CHECK_EQ(st.blk_write_ops, 1); CHECK_EQ(st.blk_write_bytes, 24 * 512);
    CHECK_EQ(st.blk_errors, 0);
    CHECK(wait_triggers(1));                             /* interrupts went through the irq source */
    CHECK(mmio_r(&d, 0x060) & 1);                           /* INT_STATUS pending until ack */
    {   /* completion posted -> guest handler ran (lkl_mw.h latency site irq.ack.blk): pending until the ack, then measured; a guest that takes 120 ms to acknowledge is a lost-class latency */
        struct lkl_mw_stat ms[LKL_MW_SITES]; unsigned mn = lkl_mw_snapshot(ms, LKL_MW_SITES), mi, found = 0;

        for (mi = 0; mi < mn; mi++) if (!strcmp(ms[mi].name, "irq.ack.blk")) { found = 1; CHECK(ms[mi].pending_since_ns != 0); }
        CHECK(found);
        usleep(120000);
        mmio_w(&d, 0x064, 1);
        mn = lkl_mw_snapshot(ms, LKL_MW_SITES);
        for (mi = 0; mi < mn; mi++) if (!strcmp(ms[mi].name, "irq.ack.blk")) {
            CHECK(ms[mi].pending_since_ns == 0 && ms[mi].waits >= 1 && ms[mi].timeouts >= 1 && ms[mi].missed >= 1 && ms[mi].missed_max_ns >= 100000000ull);
        }
    }
    CHECK_EQ(mmio_r(&d, 0x060) & 1, 0);
    end();
}

static void t_partial_and_eintr(void)
{
    struct drv d; int used;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    uint8_t *buf = arena_alloc(4096);
    for (int i = 0; i < 4096; i++) buf[i] = (uint8_t)(i * 5 + 1);
    void *wb[2] = { buf, buf + 1500 }; uint32_t wl[2] = { 1500, 2596 };
    atomic_store(&g_max_chunk, 700);                        /* every call moves at most 700 bytes */
    CHECK_EQ(blk_do(&d, 1, 16, 2, wb, wl, 0, &used), 0);
    CHECK(g_write_calls >= 6);                              /* ceil(4096/700) */
    uint8_t *got = file_bytes(16 * 512, 4096);
    CHECK(memcmp(got, buf, 4096) == 0);
    free(got);
    struct lkl_dev_stats st; lkl_dev_stats(&st);
    CHECK(st.blk_partial >= 5);
    /* partial read with chunks too */
    uint8_t *rd = arena_alloc(4096); void *rb[1] = { rd }; uint32_t rl[1] = { 4096 };
    atomic_store(&g_read_calls, 0);
    CHECK_EQ(blk_do(&d, 0, 16, 1, rb, rl, 1, &used), 0);
    CHECK(g_read_calls >= 6); CHECK(memcmp(rd, buf, 4096) == 0);
    /* EINTR with no progress is retried; ERESTART (-1) likewise */
    atomic_store(&g_max_chunk, 0);
    g_inj_read.err = 4; g_inj_read.count = 2; g_inj_read.skip = 0;
    atomic_store(&g_read_calls, 0);
    memset(rd, 0, 4096);
    CHECK_EQ(blk_do(&d, 0, 16, 1, rb, rl, 1, &used), 0);
    CHECK_EQ(g_read_calls, 3); CHECK(memcmp(rd, buf, 4096) == 0);
    g_inj_read.err = -1; g_inj_read.count = 1;
    atomic_store(&g_read_calls, 0);
    CHECK_EQ(blk_do(&d, 0, 16, 1, rb, rl, 1, &used), 0);
    CHECK_EQ(g_read_calls, 2);
    end();
}

static void expect_err(struct drv *d, uint32_t type, uint64_t sector, int bsd_err, int want_status, int want_linux, int is_flush)
{
    uint8_t *buf = arena_alloc(512); void *bb[1] = { buf }; uint32_t bl[1] = { 512 };
    struct lkl_dev_stats before, after; int used;
    lkl_dev_stats(&before);
    if (type == 1) { g_inj_write.err = bsd_err; g_inj_write.count = 1; g_inj_write.skip = 0; }
    else if (type == 0) { g_inj_read.err = bsd_err; g_inj_read.count = 1; g_inj_read.skip = 0; }
    else { g_inj_fsync.err = bsd_err; g_inj_fsync.count = 1; g_inj_fsync.skip = 0; }
    int st = is_flush ? blk_do(d, type, 0, 0, NULL, NULL, 0, &used) : blk_do(d, type, sector, 1, bb, bl, type == 0, &used);
    CHECK_EQ(st, want_status);
    lkl_dev_stats(&after);
    CHECK_EQ(after.blk_last_errno, want_linux);
    CHECK_EQ(after.blk_errors, before.blk_errors + 1);
    CHECK_EQ(used, 1);                                      /* failed request reports only the status byte */
}

static void t_error_mapping(void)
{
    struct drv d;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    expect_err(&d, 0, 4, 5,  1, 5,   0);                    /* EIO */
    expect_err(&d, 1, 4, 28, 1, 28,  0);                    /* ENOSPC */
    expect_err(&d, 1, 4, 30, 1, 30,  0);                    /* EROFS */
    expect_err(&d, 0, 4, 35, 1, 11,  0);                    /* EAGAIN: 35 on FreeBSD, 11 on Linux */
    expect_err(&d, 1, 4, 69, 1, 122, 0);                    /* EDQUOT */
    expect_err(&d, 1, 4, 27, 1, 27,  0);                    /* EFBIG */
    expect_err(&d, 0, 4, 9,  1, 9,   0);                    /* EBADF */
    expect_err(&d, 0, 4, 999, 1, 5,  0);                    /* unknown -> EIO */
    expect_err(&d, 4, 0, 5,  1, 5,   1);                    /* flush EIO */
    expect_err(&d, 4, 0, 45, 2, 95,  1);                    /* flush EOPNOTSUPP -> UNSUP, Linux 95 */
    /* mapping table */
    CHECK_EQ(lkl_dev_errno_bsd_to_linux(11), 35);           /* EDEADLK */
    CHECK_EQ(lkl_dev_errno_bsd_to_linux(60), 110);          /* ETIMEDOUT */
    CHECK_EQ(lkl_dev_errno_bsd_to_linux(63), 36);           /* ENAMETOOLONG */
    CHECK_EQ(lkl_dev_errno_bsd_to_linux(-2), 4);            /* EJUSTRETURN */
    CHECK_EQ(lkl_dev_errno_bsd_to_linux(78), 38);           /* ENOSYS */
    CHECK_EQ(lkl_dev_errno_bsd_to_linux(0x7fffffff), 5);
    end();
}

static void t_eof_and_range(void)
{
    struct drv d; int used;
    /* backing file shorter than the declared capacity: reads past the end see EOF -> EIO */
    CHECK_EQ(begin(0, 512 * 100, &d), 0);
    uint8_t *buf = arena_alloc(512); void *bb[1] = { buf }; uint32_t bl[1] = { 512 };
    CHECK_EQ(blk_do(&d, 0, 99, 1, bb, bl, 1, &used), 0);
    { uint8_t *e = file_bytes(99 * 512, 512); CHECK(memcmp(buf, e, 512) == 0); free(e); }
    CHECK_EQ(blk_do(&d, 0, 100, 1, bb, bl, 1, &used), 1);   /* zero-length transfer: EOF */
    struct lkl_dev_stats st; lkl_dev_stats(&st);
    CHECK_EQ(st.blk_last_errno, 5);
    /* beyond declared capacity: rejected without touching the backend */
    long calls = g_read_calls;
    CHECK_EQ(blk_do(&d, 0, CAP_SECTORS, 1, bb, bl, 1, &used), 1);
    CHECK_EQ(g_read_calls, calls);
    lkl_dev_stats(&st); CHECK_EQ(st.blk_last_errno, 22);
    uint8_t *big = arena_alloc(1024); void *bb2[1] = { big }; uint32_t bl2[1] = { 1024 };
    CHECK_EQ(blk_do(&d, 0, CAP_SECTORS - 1, 1, bb2, bl2, 1, &used), 1);   /* straddles the end */
    CHECK_EQ(g_read_calls, calls);
    CHECK_EQ(blk_do(&d, 0, ~0ull / 512 + 1, 1, bb, bl, 1, &used), 1);     /* sector * 512 overflows */
    CHECK_EQ(g_read_calls, calls);
    /* WRITES past the declared capacity are refused loudly too (never dropped silently, never extending the file): a guest whose filesystem is larger than a short backing image gets
     * IOERR for those blocks (found when a restored root image was shorter than its ext4) */
    {
        long wcalls = g_write_calls;
        void *wbb[1] = { big }; uint32_t wbl[1] = { 1024 };
        CHECK_EQ(blk_do(&d, 1, CAP_SECTORS, 1, wbb, wbl, 0, &used), 1);          /* first sector past the end */
        CHECK_EQ(blk_do(&d, 1, CAP_SECTORS - 1, 1, wbb, wbl, 0, &used), 1);      /* straddles the end */
        CHECK_EQ(g_write_calls, wcalls);                                         /* the backend was never touched */
        lkl_dev_stats(&st); CHECK_EQ(st.blk_last_errno, 22);
    }
    /* unsupported request type (GET_ID = 8) */
    uint8_t *idb = arena_alloc(20); void *ib[1] = { idb }; uint32_t il[1] = { 20 };
    CHECK_EQ(blk_do(&d, 8, 0, 1, ib, il, 1, &used), 2);
    end();
}

static void t_flush_and_order(void)
{
    struct drv d; int used;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 0);
    CHECK_EQ(blk_do(&d, 5, 0, 0, NULL, NULL, 0, &used), 0);
    CHECK_EQ(g_fsync_calls, 1);                 /* the first flush syncs the never-synced part; the second finds it clean */
    /* write A (slow), flush F, write B submitted back to back: A end < F < B start */
    atomic_store(&g_log_events, 1);
    atomic_store(&g_ev_n_write, 0); atomic_store(&g_ev_n_fsync, 0); atomic_store(&g_event_seq, 0);
    uint8_t *w1 = arena_alloc(512), *w2 = arena_alloc(512);
    memset(w1, 0x11, 512); memset(w2, 0x22, 512);
    void *b1[1] = { w1 }, *b2[1] = { w2 }; uint32_t l1[1] = { 512 };
    atomic_store(&g_write_delay_us, 80000);
    int base_used = *(volatile uint16_t *)&d.q[0].used->idx;
    struct blkreq ra = blk_submit(&d, 1, 100, 1, b1, l1, 0);
    struct blkreq rf = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    struct blkreq rb = blk_submit(&d, 1, 101, 1, b2, l1, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base_used + 3, 5000));
    CHECK_EQ(*ra.status, 0); CHECK_EQ(*rf.status, 0); CHECK_EQ(*rb.status, 0);
    CHECK_EQ(g_ev_n_write, 2); CHECK(g_ev_n_fsync <= 1);    /* the FLUSH may run before unanswered write A: then its part is still clean */
    if (g_ev_n_fsync == 1)
        CHECK(g_ev_fsync[0] < g_ev_write_start[1]);         /* later write did not pass the flush */
    uint8_t *got = file_bytes(100 * 512, 1024);
    CHECK(got[0] == 0x11 && got[512] == 0x22);
    free(got);
    atomic_store(&g_log_events, 0);
    end();
}

/* core/host/host_str.c's formatter, which dev_gpu.c's live line calls (host_str.c is not linked into this test) */
int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int r;

    va_start(ap, fmt);
    r = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return r;
}

/* the core log ring (g_log, declared with the tests): kept so a test can read what the device printed */
static char g_hl[1 << 20];                                  /* the `ps5: blk wlog` lines (kept apart: a long run would fill g_log) */
static size_t g_hl_n;
static unsigned g_hl_lines, g_hl_bytes, g_pr_trunc;         /* wlog lines and characters printed; lines the real ring (199 characters) would truncate */
static pthread_mutex_t g_pr_m = PTHREAD_MUTEX_INITIALIZER;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char tmp[512];
    int len;

    va_start(ap, fmt);
    len = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_pr_m);
    if (len >= 200)
        g_pr_trunc++;
    if (strncmp(tmp, "ps5: blk wlog ", 14) == 0) {
        if (g_hl_n + (size_t)len + 1 < sizeof(g_hl)) {
            memcpy(g_hl + g_hl_n, tmp, (size_t)len + 1);
            g_hl_n += (size_t)len;
        }
        g_hl_lines++;
        g_hl_bytes += (unsigned)len;
    } else {
        size_t n = strlen(g_log);

        snprintf(g_log + n, sizeof(g_log) - n, "%s", tmp);
    }
    pthread_mutex_unlock(&g_pr_m);
    return 0;
}

#include "dev_blk_block_host.inc"                              /* whole-block host writes: merging, block reads, image cache, ordering, errors */
#include "dev_blk_stripe_batch_host.inc"                        /* multi-block host writes on striped disks: one pwritev per run of file-adjacent blocks of a part */
#include "dev_blk_lanes_host.inc"                               /* striped swap: ring write split at stripes, linger, read-only lanes */

/* W1 W2 F W3 W4: both early writes complete before the flush starts, both late writes start after it. */
static void t_barrier_both_ways(void)
{
    struct drv d; uint8_t *w[4]; void *bb[4][1]; uint32_t l[1] = { 512 };
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_log_events, 1);
    atomic_store(&g_ev_n_write, 0); atomic_store(&g_ev_n_fsync, 0); atomic_store(&g_event_seq, 0);
    atomic_store(&g_write_delay_all_us, 50000);
    for (int i = 0; i < 4; i++) { w[i] = arena_alloc(512); memset(w[i], 0x40 + i, 512); bb[i][0] = w[i]; }
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    struct blkreq r0 = blk_submit(&d, 1, 100, 1, bb[0], l, 0);       /* four different blocks: two early writes and two late ones run side by side */
    struct blkreq r1 = blk_submit(&d, 1, 300, 1, bb[1], l, 0);
    struct blkreq rf = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    struct blkreq r2 = blk_submit(&d, 1, 500, 1, bb[2], l, 0);
    struct blkreq r3 = blk_submit(&d, 1, 700, 1, bb[3], l, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 5, 5000));
    atomic_store(&g_write_delay_all_us, 0);
    CHECK_EQ(*r0.status, 0); CHECK_EQ(*r1.status, 0); CHECK_EQ(*rf.status, 0); CHECK_EQ(*r2.status, 0); CHECK_EQ(*r3.status, 0);
    CHECK_EQ(g_ev_n_write, 4); CHECK(g_ev_n_fsync <= 1);    /* unanswered early writes need not precede the FLUSH */
    if (g_ev_n_fsync == 1)
        CHECK(g_ev_fsync[0] < g_ev_write_start[2] && g_ev_fsync[0] < g_ev_write_start[3]);
    atomic_store(&g_log_events, 0);
    end();
}

/* Random mixes of writes (overlapping on purpose), reads and flushes in batches of the ring size: the final file equals the issue-order model. */
static void t_random_batches(void)
{
    struct drv d; enum { SPAN = 64, BATCH = 10, ROUNDS = 120 };
    static uint8_t model[SPAN * 512];
    unsigned seed = 12345;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    uint8_t *init = file_bytes(600 * 512, SPAN * 512);
    memcpy(model, init, sizeof(model)); free(init);
    atomic_store(&g_write_delay_all_us, 300);
    for (int round = 0; round < ROUNDS; round++) {
        struct blkreq r[BATCH]; int base = *(volatile uint16_t *)&d.q[0].used->idx;
        for (int i = 0; i < BATCH; i++) {
            unsigned x = rand_r(&seed) % 10;
            unsigned sec = rand_r(&seed) % (SPAN - 4), cnt = 1 + rand_r(&seed) % 4;
            if (x == 0) { r[i] = blk_submit(&d, 4, 0, 0, NULL, NULL, 0); continue; }
            uint8_t *buf = arena_alloc(cnt * 512); void *bb[1] = { buf }; uint32_t bl[1] = { cnt * 512 };
            if (x < 3) { r[i] = blk_submit(&d, 0, 600 + sec, 1, bb, bl, 1); continue; }
            memset(buf, (int)(rand_r(&seed) & 0xff), cnt * 512);
            memcpy(model + sec * 512, buf, cnt * 512);
            r[i] = blk_submit(&d, 1, 600 + sec, 1, bb, bl, 0);
        }
        drv_notify(&d, 0);
        CHECK(drv_wait_used(&d, 0, base + BATCH, 10000));
        for (int i = 0; i < BATCH; i++) CHECK_EQ(*r[i].status, 0);
        uint8_t *got = file_bytes(600 * 512, SPAN * 512);
        CHECK(memcmp(got, model, sizeof(model)) == 0);
        free(got);
    }
    atomic_store(&g_write_delay_all_us, 0);
    end();
}

/* ---- host I/O error log ------------------------------------------------------------------------ */
#define T_FUA_WRITE (1u | (1u << 30))

static int count_str(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += strlen(needle)) n++;
    return n;
}

/* A plain disk with FUA negotiated (a FUA write is write-through in every build). */
static int begin_fua(struct drv *d, size_t backing_bytes)
{
    int err;
    g_drv_decline = 0;
    err = begin(0, backing_bytes, d);
    g_drv_decline = T_DECLINE_VENDOR;
    return err;
}

/* One 4 KiB request at `sector` (a read when type is 0). */
static int io_one(struct drv *d, uint32_t type, uint64_t sector)
{
    uint8_t *buf = arena_alloc(4096); void *bb[1] = { buf }; uint32_t bl[1] = { 4096 };
    memset(buf, 0x3c, 4096);
    return blk_do(d, type, sector, 1, bb, bl, type == 0, NULL);
}

#ifdef WB_TESTS
static void put_write(struct drv *d, struct blkreq *r, uint64_t sector, uint32_t bytes, int fill)
{
    uint8_t *buf = arena_alloc(bytes); memset(buf, fill, bytes);
    void *bb[1] = { buf }; uint32_t bl[1] = { bytes };
    *r = blk_submit(d, 1, sector, 1, bb, bl, 0);
}

/* A write is answered from the ring long before the (slow) host write; the FLUSH waits for it and the file then holds the data. */
static void t_wb_acks_before_host(void)
{
    struct drv d; struct blkreq r;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_delay_all_us, 150000);
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    put_write(&d, &r, 700, 4096, 0x5a);
    long t0 = now_ms();
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 1, 5000));
    CHECK(now_ms() - t0 < 100);                              /* acknowledged without the 150 ms host write */
    CHECK_EQ(*r.status, 0);
    uint8_t *early = file_bytes(700 * 512, 16);
    CHECK(early[0] != 0x5a);                                 /* not in the file yet */
    free(early);
    int used;
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 0);  /* FLUSH: drained + fsync */
    uint8_t *got = file_bytes(700 * 512, 4096);
    CHECK(got[0] == 0x5a && got[4095] == 0x5a);
    free(got);
    CHECK_EQ(g_fsync_calls, 1);
    atomic_store(&g_write_delay_all_us, 0);
    end();
}

static void t_swap_write_back(void)
{
    struct drv d;
    uint32_t len = 4096;
    void *data = NULL;

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    data = arena_alloc(len);
    memset(data, 0x52, len);
    atomic_store(&g_write_gate_off, BLK_OFF(700));
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    struct blkreq wr = blk_submit(&d, 1, 700, 1, &data, &len, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 1, 1000));
    CHECK_EQ(*wr.status, 0);           /* no need to wait for host pwritev */
    atomic_store(&g_write_gate_off, -1);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    uint8_t *got = file_bytes(700 * 512, len);
    CHECK(memcmp(data, got, len) == 0);
    free(got);
    end();
}
/* A full swap cluster stays early-ack eligible even though the host keeps
 * its write blocked. The returned guest buffer may be reused immediately. */
static void t_swap_cluster_write_back(void)
{
    enum { SECTOR = 512, PAGES = 32, BYTES = PAGES * 4096 };
    struct drv d;
    uint32_t len = BYTES;
    void *src, *readback;

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    src = arena_alloc(len);
    readback = arena_alloc(len);
    for (uint32_t i = 0; i < len; i++)
        ((uint8_t *)src)[i] = pat(i);
    atomic_store(&g_write_gate_off, SECTOR * 512);
    struct blkreq wr = submit_wide(&d, src, 0, 1, PAGES, SECTOR);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 1, 1000));
    CHECK_EQ(*wr.status, 0);
    memset(src, 0x11, len);
    CHECK_EQ(blk_do(&d, 0, SECTOR, 1, &readback, &len, 1, NULL), 0);
    for (uint32_t i = 0; i < len; i++)
        CHECK_EQ(((uint8_t *)readback)[i], pat(i));
    atomic_store(&g_write_gate_off, -1);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    uint8_t *got = file_bytes(SECTOR * 512, len);
    CHECK(memcmp(readback, got, len) == 0);
    free(got);
    end();
}


/* Swap still merges adjacent writes and a FLUSH waits for all acknowledged writes. */
static void t_swap_coalesce(void)
{
    struct drv d;
    struct blkreq held, r[8];

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_gate_off, BLK_OFF(700));
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    put_write(&d, &held, 700, 512, 0x31);
    struct blkreq barrier = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    for (int i = 0; i < 8; i++)
        put_write(&d, &r[i], 720 + (uint64_t)i * 8, 4096, 0x10 + i);
    drv_notify(&d, 0);
    long until = now_ms() + 1500;
    while (g_write_calls == 0 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 1);
    CHECK(*(volatile uint16_t *)&d.q[0].used->idx >= base + 1);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, base + 10, 5000));
    CHECK_EQ(*held.status, 0);
    CHECK_EQ(*barrier.status, 0);
    CHECK_EQ(g_fsync_calls, 1);
    /* The first barrier preceded r[]. Their early ACK and the host's call
     * entering pwritev do not prove those bytes are in the backing yet. */
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    CHECK_EQ(g_write_calls, 2);
    CHECK_EQ(g_fsync_calls, 2);
    uint8_t *got = file_bytes(720 * 512, 8 * 4096);
    for (int i = 0; i < 8; i++) {
        CHECK_EQ(*r[i].status, 0);
        CHECK(got[i * 4096] == 0x10 + i && got[i * 4096 + 4095] == 0x10 + i);
    }
    free(got);
    end();
}

/* Eight adjacent 4 KiB writes become one or two host calls. */
static void t_wb_coalesce(void)
{
    struct drv d; struct blkreq r[8];
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_gate_off, BLK_OFF(700));
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    struct blkreq held;
    put_write(&d, &held, 700, 512, 0x31);
    struct blkreq barrier = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    for (int i = 0; i < 8; i++) put_write(&d, &r[i], 720 + (uint64_t)i * 8, 4096, 0x10 + i);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 9, 5000));              /* the held write and all eight queued writes were acknowledged */
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, base + 10, 5000));
    CHECK_EQ(*held.status, 0); CHECK_EQ(*barrier.status, 0);
    int used;
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 0);
    CHECK_EQ(g_write_calls, 2);                               /* one held call, then one batch of eight */
    CHECK_EQ(g_max_write_iovs, 2);                            /* one image for each of the two blocks (5 and 6) the eight writes touch */
    uint8_t *got = file_bytes(720 * 512, 8 * 4096);
    for (int i = 0; i < 8; i++) CHECK(got[i * 4096] == 0x10 + i && got[i * 4096 + 4095] == 0x10 + i);
    free(got);
    end();
}

/* A read of a sector with a cached write returns the new data. */
static void t_wb_read_after_write(void)
{
    struct drv d; struct blkreq r;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_delay_all_us, 80000);
    put_write(&d, &r, 800, 4096, 0x77);
    drv_notify(&d, 0);
    uint8_t *buf = arena_alloc(4096); memset(buf, 0, 4096);
    void *bb[1] = { buf }; uint32_t bl[1] = { 4096 }; int used;
    CHECK_EQ(blk_do(&d, 0, 800, 1, bb, bl, 1, &used), 0);
    CHECK(buf[0] == 0x77 && buf[4095] == 0x77);
    atomic_store(&g_write_delay_all_us, 0);
    end();
}

/* A page fault after early ACK must not wait for the host write; a partly
 * cached read overlays dirty data over the older host-file contents. */
static void t_swap_cached_read_overlay(void)
{
    struct drv d;
    uint32_t len = 4096, whole = 8192;
    void *data, *read, *partial;
    int used;

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    data = arena_alloc(len); read = arena_alloc(len); partial = arena_alloc(whole);
    memset(data, 0xc7, len);
    atomic_store(&g_write_gate_off, BLK_OFF(600));
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    struct blkreq w = blk_submit(&d, 1, 600, 1, &data, &len, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 1, 1000));
    for (int i = 0; i < 2000 && atomic_load(&g_write_gate_entered) == 0; i++)
        usleep(1000);
    CHECK_EQ(g_write_gate_entered, 1);                       /* the host call, and with it the block read it needs, is under way */
    long host_reads = atomic_load(&g_read_calls);
    void *rbuf[1] = { read };
    CHECK_EQ(blk_do(&d, 0, 600, 1, rbuf, &len, 1, &used), 0);
    CHECK_EQ(g_read_calls, host_reads);
    CHECK(memcmp(read, data, len) == 0);
    rbuf[0] = partial;
    CHECK_EQ(blk_do(&d, 0, 600, 1, rbuf, &whole, 1, &used), 0);
    CHECK_EQ(g_read_calls, host_reads + 1);
    CHECK(memcmp(partial, data, len) == 0);
    uint8_t *disk = file_bytes(608 * 512, 4096);
    CHECK(memcmp((uint8_t *)partial + len, disk, len) == 0);
    free(disk);
    atomic_store(&g_write_gate_off, -1);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 0);
    CHECK_EQ(*w.status, 0);
    end();
}

/* An acknowledged swap write with a deferred error must never expose stale
 * backing data on a later read, even after a FLUSH reported its error. */
static void t_swap_deferred_error_fails_read(void)
{
    struct drv d;
    uint32_t len = 4096;
    void *data, *read;
    int used;

    CHECK_EQ(begin(LKL_BOOT_F_DISK_SWAP, (size_t)CAP_SECTORS * 512, &d), 0);
    data = arena_alloc(len); read = arena_alloc(len);
    memset(data, 0x56, len);
    g_inj_write.err = 5; g_inj_write.skip = 0; g_inj_write.count = 1;
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    struct blkreq w = blk_submit(&d, 1, 650, 1, &data, &len, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 1, 1000));
    CHECK_EQ(*w.status, 0);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 1);
    void *rbuf[1] = { read };
    CHECK_EQ(blk_do(&d, 0, 650, 1, rbuf, &len, 1, &used), 1);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 1);     /* the flush error is sticky too */
    CHECK_EQ(blk_do(&d, 0, 650, 1, rbuf, &len, 1, &used), 1);
    end();
}

/* The swap ring uses 2x the configured root ring, but neither its bytes nor
 * detached-job pool can grow while host writes are blocked. Full-ring heads
 * retain write-through semantics, and all bytes reach the file at FLUSH. */
static void t_swap_cache_bounded(void)
{
    enum { WRITES = 20, DISK = 4 << 20, BYTES = 65536 };
    struct drv d;
    struct blkreq req[WRITES];
    uint32_t len = BYTES;
    void *src;

    CHECK_EQ(begin_queues(LKL_BOOT_F_DISK_SWAP, DISK, DISK, &d, 1), 0);
    src = arena_alloc(len);
    memset(src, 0x59, len);
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < WRITES; i++)
        req[i] = blk_submit(&d, 1, (uint64_t)i * (BYTES / 512), 1, &src, &len, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 4, 1000));
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE),
             (LKL_TARGET_BLK_WB_BYTES * 2) / BYTES);
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, WRITES, 10000));
    for (int i = 0; i < WRITES; i++)
        CHECK_EQ(*req[i].status, 0);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    uint8_t *got = file_bytes((WRITES - 1) * BYTES, BYTES);
    CHECK_EQ(got[0], 0x59);
    free(got);
    end();
}

/* W1 W2 W3 F: all three were acknowledged early, the flush completes only after every write ended and fsync ran. */
static void t_wb_flush_barrier(void)
{
    struct drv d; struct blkreq r[3], rf;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_log_events, 1);
    atomic_store(&g_ev_n_write, 0); atomic_store(&g_ev_n_fsync, 0); atomic_store(&g_event_seq, 0);
    atomic_store(&g_write_delay_all_us, 40000);
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    for (int i = 0; i < 3; i++) put_write(&d, &r[i], 900 + (uint64_t)i * 200, 512, 0x20 + i);      /* three different blocks: three host calls */
    rf = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 4, 5000));
    atomic_store(&g_write_delay_all_us, 0);
    for (int i = 0; i < 3; i++) CHECK_EQ(*r[i].status, 0);
    CHECK_EQ(*rf.status, 0);
    CHECK_EQ(g_ev_n_write, 3); CHECK_EQ(g_ev_n_fsync, 1);
    CHECK(g_ev_write_end[0] < g_ev_fsync[0] && g_ev_write_end[1] < g_ev_fsync[0] && g_ev_write_end[2] < g_ev_fsync[0]);
    atomic_store(&g_log_events, 0);
    end();
}

/* A deferred write that fails turns every later FLUSH into an I/O error (the guest was told "written"): the latch is sticky, even after a clean write. */
static void t_wb_error_fails_flush(void)
{
    struct drv d; struct blkreq r; int used;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    g_inj_write.err = 5; g_inj_write.skip = 0; g_inj_write.count = 1;
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    put_write(&d, &r, 1000, 4096, 0x31);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 1, 5000));
    CHECK_EQ(*r.status, 0);                                  /* acknowledged */
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 1);  /* IOERR on the flush */
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 1);  /* and on the next: the lost write is not forgotten */
    base = *(volatile uint16_t *)&d.q[0].used->idx;
    put_write(&d, &r, 2000, 4096, 0x32);                     /* later writes succeed ... */
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 1, 5000));
    CHECK_EQ(*r.status, 0);
    for (int i = 0; i < 3; i++)                              /* ... but no flush ever claims durability again */
        CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 1);
    end();
}

extern lkl_u32 dev_blk_test_drain_ms;

/* Shutdown with the host stalled: with a drain bound longer than the stall every ACKed write is in the file and fsynced after the last write. */
static void t_wb_shutdown_stall_synced(void)
{
    enum { N = 3 };
    struct drv d; struct blkreq r[N];
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_log_events, 1);
    atomic_store(&g_ev_n_write, 0); atomic_store(&g_ev_n_fsync, 0); atomic_store(&g_event_seq, 0);
    atomic_store(&g_write_delay_all_us, 300000);
    g_log[0] = 0;
    dev_blk_test_drain_ms = 5000;
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    for (int i = 0; i < N; i++) put_write(&d, &r[i], 1500 + (uint64_t)i * 200, 4096, 0x70 + i);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + N, 5000));
    lkl_dev_fini();
    for (int i = 0; i < N; i++) {
        uint8_t *got = file_bytes((1500 + (size_t)i * 200) * 512, 4096);
        CHECK(got[0] == 0x70 + i && got[4095] == 0x70 + i);
        free(got);
    }
    CHECK_EQ(g_ev_n_write, N);
    CHECK(g_ev_n_fsync >= 1);
    for (int i = 0; i < N; i++) CHECK(g_ev_write_end[i] < g_ev_fsync[0]);   /* fsynced after the last write ended */
    CHECK(strstr(g_log, "DATA LOSS") == NULL);
    CHECK(strstr(g_log, "ps5: blk shutdown synced: fsync_failed_parts=0") != NULL);
    dev_blk_test_drain_ms = 0;
    atomic_store(&g_write_delay_all_us, 0);
    atomic_store(&g_log_events, 0);
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_threads_live, 0);
    g_booted = 0;
}

/* Shutdown whose drain bound expires while the host is stalled: ACKed writes still queued are dropped and reported with counts and bytes; every ACKed write is either in
 * the file or counted in that line. */
static void t_wb_shutdown_stall_reports_loss(void)
{
    enum { N = 8 };
    struct drv d; struct blkreq r[N];
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_delay_all_us, 400000);
    g_log[0] = 0;
    dev_blk_test_drain_ms = 100;
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    for (int i = 0; i < N; i++) put_write(&d, &r[i], 1024 + (uint64_t)i * 128, 4096, 0x70 + i);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + N, 5000));
    for (int i = 0; i < N; i++) CHECK_EQ(*r[i].status, 0);
    lkl_dev_fini();
    int present = 0;
    for (int i = 0; i < N; i++) {
        uint8_t *got = file_bytes((1024 + (size_t)i * 128) * 512, 4096);
        present += got[0] == 0x70 + i && got[4095] == 0x70 + i;
        free(got);
    }
    const char *line = strstr(g_log, "ps5: blk DATA LOSS at shutdown: dropped_acked_writes=");
    CHECK(line != NULL);
    unsigned dropped = 0; unsigned long long dbytes = 0;
    if (line) CHECK_EQ(sscanf(line, "ps5: blk DATA LOSS at shutdown: dropped_acked_writes=%u dropped_bytes=%llu", &dropped, &dbytes), 2);
    CHECK(dropped > 0);
    CHECK_EQ(dbytes, (unsigned long long)dropped * 4096);
    CHECK_EQ(present + (int)dropped, N);
    CHECK(strstr(g_log, "-> INCOMPLETE") != NULL);
    dev_blk_test_drain_ms = 0;
    atomic_store(&g_write_delay_all_us, 0);
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_threads_live, 0);
    g_booted = 0;
}

/* 16 KiB writes far beyond the (128 KiB) ring while the host is slow: every one completes, none is lost, the final file is the issue-order model. */
static void t_wb_ring_full(void)
{
    struct drv d; enum { ROUNDS = 12, PER = 8, SPAN = 128 };
    static uint8_t model[SPAN * 512];
    unsigned seed = 4242;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    uint8_t *init = file_bytes(1200 * 512, SPAN * 512);
    memcpy(model, init, sizeof(model)); free(init);
    atomic_store(&g_write_delay_all_us, 8000);
    for (int round = 0; round < ROUNDS; round++) {
        struct blkreq r[PER]; int base = *(volatile uint16_t *)&d.q[0].used->idx;
        for (int i = 0; i < PER; i++) {
            unsigned sec = (rand_r(&seed) % (SPAN / 32)) * 32;       /* 16 KiB aligned 32-sector slots: overlaps happen */
            const int fill = (int)(rand_r(&seed) & 0xff);

            put_write(&d, &r[i], 1200 + sec, 16384, fill);
            memset(model + sec * 512, fill, 16384);
        }
        drv_notify(&d, 0);
        CHECK(drv_wait_used(&d, 0, base + PER, 10000));
        for (int i = 0; i < PER; i++) CHECK_EQ(*r[i].status, 0);
    }
    atomic_store(&g_write_delay_all_us, 0);
    int used;
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 0);
    CHECK(g_write_calls > 0);
    uint8_t *got = file_bytes(1200 * 512, SPAN * 512);
    CHECK(memcmp(got, model, sizeof(model)) == 0);
    free(got);
    end();
}

#ifdef LKL_SMP
/* An early WB ACK is an admitted write obligation, not a returned write
 * budget slot. A later head parks without copying or status until it can run. */
static void t_wb_deferred_head_retains_guest_credit(void)
{
    enum { SPAN = 64 << 10, WRITES = 129, DISK = 16 << 20 };
    struct drv d;
    struct blkreq q0[WRITES], q1, flush;
    uint32_t len = SPAN;
    void *src;

    CHECK_EQ(begin_queues(0, DISK, DISK, &d, 2), 0);
    src = arena_alloc(SPAN);
    memset(src, 0x4e, SPAN);
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < WRITES; i++)
        q0[i] = blk_submit_q(&d, 0, 1, (uint64_t)i * (SPAN / 512), 1, &src, &len, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 2, 1000));     /* the two WB ring slots acknowledge early */
    q1 = blk_submit_q(&d, 1, 1, 12 * (1 << 20) / 512, 1, &src, &len, 0);
    flush = blk_submit_q(&d, 1, 4, 0, 0, NULL, NULL, 0);
    drv_notify(&d, 1);
    CHECK_EQ(__atomic_load_n(&d.q[1].used->idx, __ATOMIC_ACQUIRE), 0);
    CHECK_EQ(*q1.status, 0xaa);               /* parked: neither success nor error published */
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, WRITES, 5000));
    CHECK(drv_wait_used(&d, 1, 2, 5000));
    for (int i = 0; i < WRITES; i++)
        CHECK_EQ(*q0[i].status, 0);
    CHECK_EQ(*q1.status, 0);
    CHECK_EQ(*flush.status, 0);
    uint8_t *got = file_bytes(12 * (1 << 20), SPAN);
    CHECK_EQ(got[0], 0x4e);
    CHECK_EQ(got[SPAN - 1], 0x4e);
    free(got);
    end();
}

/* DEAD/RESET must retire acknowledged cache obligations but must never
 * publish a parked write-through descriptor to the defunct guest. */
static void t_wb_halt_drops_parked_head(void)
{
    enum { SPAN = 64 << 10, WRITES = 129, DISK = 16 << 20 };
    struct drv d;
    struct blkreq q0[WRITES], parked;
    uint32_t len = SPAN;
    void *src;

    CHECK_EQ(begin_queues(0, DISK, DISK, &d, 2), 0);
    src = arena_alloc(SPAN);
    memset(src, 0x39, SPAN);
    atomic_store(&g_write_gate_off, -2);
    for (int i = 0; i < WRITES; i++)
        q0[i] = blk_submit_q(&d, 0, 1, (uint64_t)i * (SPAN / 512), 1, &src, &len, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 2, 1000));
    parked = blk_submit_q(&d, 1, 1, 12 * (1 << 20) / 512, 1, &src, &len, 0);
    drv_notify(&d, 1);
    CHECK_EQ(*parked.status, 0xaa);
    CHECK_EQ(__atomic_load_n(&d.q[1].used->idx, __ATOMIC_ACQUIRE), 0);
    CHECK_EQ(*q0[0].status, 0);
    CHECK_EQ(*q0[1].status, 0);
    atomic_store(&g_dead, 1);
    atomic_store(&g_write_gate_off, -1);
    lkl_dev_fini();
    CHECK_EQ(*parked.status, 0xaa);
    uint8_t *got = file_bytes(0, 2 * SPAN);
    CHECK_EQ(got[0], 0x39);
    CHECK_EQ(got[2 * SPAN - 1], 0x39);
    free(got);
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_threads_live, 0);
    atomic_store(&g_dead, 0);
    g_booted = 0;
}
#endif

/* The device torn down (guest halted) with cached writes still dirty: they are in the file afterwards, also after DEAD. */
static void t_wb_drain_on_shutdown(int dead, int swap)
{
    struct drv d; struct blkreq r, r2;
    CHECK_EQ(begin(swap ? LKL_BOOT_F_DISK_SWAP : 0, (size_t)CAP_SECTORS * 512, &d), 0);
    atomic_store(&g_write_delay_all_us, 120000);
    g_log[0] = 0;
    int base = *(volatile uint16_t *)&d.q[0].used->idx;
    put_write(&d, &r, 1500, 4096, 0x6c);
    put_write(&d, &r2, 1600, 4096, 0x6d);                    /* behind the first (one write at a time, 120 ms each): still queued at the teardown */
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, base + 2, 5000));
    CHECK_EQ(*r.status, 0); CHECK_EQ(*r2.status, 0);
    if (dead) { atomic_store(&g_dead, 1); usleep(50000); }
    lkl_dev_fini();
    uint8_t *got = file_bytes(1500 * 512, 4096);
    CHECK(got[0] == 0x6c && got[4095] == 0x6c);
    free(got);
    got = file_bytes(1600 * 512, 4096);
    CHECK(got[0] == 0x6d && got[4095] == 0x6d);
    free(got);
    /* the ring line that proves the drain (the bench image's integrity rests on it) */
    CHECK(strstr(g_log, "ps5: blk wb drain begin: live=") != NULL);
    CHECK(strstr(g_log, "ps5: blk wb drained: live_left=0 written_bytes=8192 of cached_bytes=8192 ") != NULL && strstr(g_log, "deferred_write_errors=0") != NULL && strstr(g_log, "-> OK") != NULL);
    CHECK(dead ? strstr(g_log, "dead=1") != NULL : strstr(g_log, "dead=0") != NULL);
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_threads_live, 0);
    atomic_store(&g_dead, 0);
    atomic_store(&g_write_delay_all_us, 0);
    g_booted = 0;
}
#endif /* WB_TESTS */


/* ---- BFS hole safety: no host write call allocates more than one 64 KiB block ------------------------------------------------------------------------------------------ */

static int hole_write(struct drv *d, uint64_t block, unsigned nblocks, int fill, int *used)
{
    uint8_t *buf = arena_alloc((size_t)nblocks * 65536);
    void *bb[1] = { buf }; uint32_t bl[1] = { nblocks * 65536 };

    memset(buf, fill, (size_t)nblocks * 65536);
    return blk_do(d, 1, block * 128, 1, bb, bl, 0, used);
}

static void hole_reset_log(void)
{
    atomic_store(&g_write_calls, 0); atomic_store(&g_wlog_n, 0); atomic_store(&g_max_write_iovs, 0);
}

extern void dev_blk_wlog_tick(void);
#include "dev_blk_hostlog_host.inc"                           /* the host write log and `blkdiag dur` */

#include "dev_blk_bfs_sync_host.inc"                        /* BFS batch writes: coalesced holes, the bitmap sync, group commit, failure */
#include "dev_blk_readcache_host.inc"                       /* the sub-block read cache */
#include "dev_blk_diskpath_host.inc"                        /* joined reads, the gate, the swap page map */
#include "dev_blk_trim_host.inc"                           /* the swap disk's host-dirty bound (trim) */

static void t_concurrent_reads(void)
{
    struct drv d;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    enum { N = 8 };
    for (int round = 0; round < 6; round++) {
        struct blkreq r[N]; uint8_t *buf[N];
        int base = *(volatile uint16_t *)&d.q[0].used->idx;
        for (int i = 0; i < N; i++) {
            buf[i] = arena_alloc(4096); void *bb[1] = { buf[i] }; uint32_t bl[1] = { 4096 };
            r[i] = blk_submit(&d, 0, (uint64_t)(round * N + i) * 8, 1, bb, bl, 1);
        }
        drv_notify(&d, 0);
        CHECK(drv_wait_used(&d, 0, base + N, 5000));
        for (int i = 0; i < N; i++) {
            CHECK_EQ(*r[i].status, 0);
            size_t off = (size_t)(round * N + i) * 8 * 512;
            int ok = 1;
            for (int k = 0; k < 4096; k += 509) ok &= buf[i][k] == pat(off + k);
            CHECK(ok);
        }
    }
    struct lkl_dev_stats st; lkl_dev_stats(&st);
    CHECK_EQ(st.blk_read_ops, 6 * N);
    end();
}

static void t_read_only(void)
{
    struct drv d; int used;
    CHECK_EQ(begin(LKL_BOOT_F_DISK_RO, (size_t)CAP_SECTORS * 512, &d), 0);
    uint64_t f = 0; mmio_w(&d, 0x014, 0); f = mmio_r(&d, 0x010);
    CHECK(f & (1u << 5));                                   /* RO offered */
    uint8_t *buf = arena_alloc(512); void *bb[1] = { buf }; uint32_t bl[1] = { 512 };
    memset(buf, 0x77, 512);
    long wc = g_write_calls;
    CHECK_EQ(blk_do(&d, 1, 10, 1, bb, bl, 0, &used), 1);    /* write -> IOERR, backend untouched */
    CHECK_EQ(g_write_calls, wc);
    struct lkl_dev_stats st; lkl_dev_stats(&st); CHECK_EQ(st.blk_last_errno, 30);
    CHECK_EQ(blk_do(&d, 0, 10, 1, bb, bl, 1, &used), 0);    /* reads work */
    end();
}

static void t_bad_rings(void)
{
    struct drv d; memset(&d, 0, sizeof(d));
    int id; struct lkl_boot_disk disk = { .fd = 3, .flags = 0, .size = (uint64_t)CAP_SECTORS * 512 };
    reset_mocks(); fresh_backing(512 * CAP_SECTORS);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    CHECK_EQ(parse_cmdline_entry(0, &d), 0);
    mmio_w(&d, 0x070, 1 | 2);
    uint64_t f = 0; mmio_w(&d, 0x014, 0); f |= mmio_r(&d, 0x010); mmio_w(&d, 0x014, 1); f |= (uint64_t)mmio_r(&d, 0x010) << 32;
    mmio_w(&d, 0x024, 0); mmio_w(&d, 0x020, (uint32_t)f); mmio_w(&d, 0x024, 1); mmio_w(&d, 0x020, (uint32_t)(f >> 32));
    mmio_w(&d, 0x070, 1 | 2 | 8);
    mmio_w(&d, 0x030, 0);
    /* descriptor table outside the LKL RAM window */
    mmio_w(&d, 0x038, 32);
    mmio_w(&d, 0x080, 0x1000); mmio_w(&d, 0x084, 0);
    mmio_w(&d, 0x090, (uint32_t)(uintptr_t)g_arena); mmio_w(&d, 0x094, (uint32_t)((uintptr_t)g_arena >> 32));
    mmio_w(&d, 0x0a0, (uint32_t)(uintptr_t)g_arena); mmio_w(&d, 0x0a4, (uint32_t)((uintptr_t)g_arena >> 32));
    mmio_w(&d, 0x044, 1);
    CHECK_EQ(mmio_r(&d, 0x044), 0);                         /* rejected: stays not ready */
    /* queue size not a power of two, and larger than num_max */
    CHECK_EQ(drv_setup_queue(&d, 0, 24) , 0);
    mmio_w(&d, 0x030, 0); mmio_w(&d, 0x038, 2048);
    mmio_w(&d, 0x044, 1); CHECK_EQ(mmio_r(&d, 0x044), 0);
    /* selecting a queue that does not exist */
    mmio_w(&d, 0x030, 5); CHECK(mmio_w(&d, 0x044, 1) != 0);
    CHECK(mmio_w(&d, 0x050, 7) != 0);                       /* notify on a missing queue */
    /* a sane queue after the failures still works */
    CHECK_EQ(drv_setup_queue(&d, 0, 32), 1);
    end();
}

static void t_net_router(void)
{
    struct drv n; int id = -1;
    reset_mocks(); fresh_backing(512);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_net_add_nat(NULL, &id), 0);
    CHECK_EQ(id, 0);
    drv_probe(&n, 0, 2, 64);
    CHECK_EQ(n.id, 1);
    uint8_t mac[6]; CHECK_EQ(lkl_dev_iomem_access((void *)(n.base + 0x100), mac, 6, 0), 0);
    CHECK_EQ(mac[0], 0x02);
    /* The RX buffer is held until the virtual router has a reply. */
    void *rb[1] = { arena_alloc(2048) }; uint32_t rl[1] = { 2048 };
    drv_submit(&n, 0, 1, rb, rl, 1);
    drv_notify(&n, 0);
    usleep(20000);
    CHECK_EQ(*(volatile uint16_t *)&n.q[0].used->idx, 0);
    /* Unknown TX frames complete without generating a reply. */
    for (int i = 0; i < 5; i++) {
        uint8_t *frame = arena_alloc(12 + 60); memset(frame, i, 72);
        void *tb[1] = { frame }; uint32_t tl[1] = { 72 };
        drv_submit(&n, 1, 1, tb, tl, 0);
        drv_notify(&n, 1);
        CHECK(drv_wait_used(&n, 1, i + 1, 2000));
    }
    struct lkl_dev_stats st; lkl_dev_stats(&st);
    CHECK_EQ(st.net_tx_packets, 5); CHECK_EQ(st.net_tx_bytes, 5 * 60);
    CHECK_EQ(*(volatile uint16_t *)&n.q[0].used->idx, 0);
    const uint8_t arp[] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x4c, 0x4b, 0x4c, 0, 1, 8, 6,
        0, 1, 8, 0, 6, 4, 0, 1, 0x02, 0x4c, 0x4b, 0x4c, 0, 1, 10, 0, 2, 15,
        0, 0, 0, 0, 0, 0, 10, 0, 2, 2,
    };
    uint8_t *frame = arena_alloc(12 + sizeof(arp));
    memset(frame, 0, 12);
    memcpy(frame + 12, arp, sizeof(arp));
    void *tb[] = { frame }; uint32_t tl[] = { 12 + sizeof(arp) };
    drv_submit(&n, 1, 1, tb, tl, 0);
    drv_notify(&n, 1);
    CHECK(drv_wait_used(&n, 1, 6, 2000));
    CHECK(drv_wait_used(&n, 0, 1, 2000));
    const uint8_t *reply = rb[0];
    CHECK_EQ(reply[10], 1);
    CHECK(memcmp(reply + 12, mac, sizeof(mac)) == 0);
    CHECK_EQ(reply[12 + 21], 2);    /* ARP reply opcode */
    CHECK(memcmp(reply + 12 + 28, arp + 38, 4) == 0);   /* sender IP = gateway */
    CHECK(wait_triggers(1));
    end();
}

static void t_add_failures(void)
{
    struct drv d; int id = -1;
    struct lkl_boot_disk disk = { .fd = 3, .flags = 0, .size = (uint64_t)CAP_SECTORS * 512 };
    reset_mocks(); fresh_backing(512 * CAP_SECTORS);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), LKL_EALREADY);
    struct lkl_boot_disk bad = disk; bad.size = 1000;
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &bad, 1, &id), LKL_EINVAL);
    bad = disk; bad.size = 0; CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &bad, 1, &id), LKL_EINVAL);
    bad = disk; bad.fd = -1; CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &bad, 1, &id), LKL_EINVAL);
    bad = disk; bad.flags = 0x20; CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &bad, 1, &id), LKL_EINVAL);
    g_fget_err = 9;
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 9);
    g_fget_err = 0;
    CHECK_EQ(g_mem_outstanding, 0 + 0);                     /* nothing leaked (init allocates nothing) */
    {
        struct lkl_dev_file_counts a, b;
        g_finstall_err = 24;                                    /* EMFILE: device torn down, fp reference dropped */
        lkl_dev_file_counts(&a);
        CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 24);
        lkl_dev_file_counts(&b);
        CHECK_EQ(b.part_open - a.part_open, 0);                 /* no descriptor was installed, so none was counted ... */
        CHECK_EQ(b.part_close - a.part_close, 0);
        CHECK_EQ(b.part_ref - a.part_ref, 1);                   /* ... and the fget reference taken was released exactly once */
        CHECK_EQ(b.part_unref - a.part_unref, 1);
    }
    g_finstall_err = 0;
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_threads_live, 0);
    CHECK_EQ(g_files[3].refs, 1);                           /* the fget reference came back */
    g_fail_thread_create = 3;                               /* third worker fails to start */
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), LKL_ENOMEM);
    g_fail_thread_create = 0;
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_threads_live, 0);
    CHECK_EQ(g_files[3].refs, 1);
    g_running = 1;                                          /* hot-add after the kernel runs: refused */
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), LKL_EBUSY);
    g_running = 0;
    CHECK_EQ(g_mem_outstanding, 0);
    CHECK_EQ(g_files[3].refs, 1);
    /* a healthy add after all the failures */
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(&d, 0, 1, 32);
    end();
    /* second init/fini cycle: tables reusable (RESET + new BOOT) */
    reset_mocks(); fresh_backing(512 * CAP_SECTORS);
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    CHECK_EQ(id, 0);
    end();
}

/* ---- flush by dirty part, concurrent part fsyncs, reads during a flush, FUA ------------------- */
#define FL_PARTS 8
static void begin_flush_striped(struct drv *d)
{
    lkl_s32 fds[FL_PARTS];
    static struct lkl_boot_stripe_set set;
    static struct lkl_boot_disk disk;
    char path[] = "/tmp/lkl-stripe-flush-XXXXXX";
    int id = -1;

    reset_mocks();
    for (int i = 0; i < FL_PARTS; i++) {
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, 128u << 10), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        memcpy(path, "/tmp/lkl-stripe-flush-XXXXXX", sizeof(path));
    }
    set = (struct lkl_boot_stripe_set){ .size = 1u << 20, .part_count = FL_PARTS, .stripe_bytes = 65536, .fds = fds };
    disk = (struct lkl_boot_disk){ .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED, .size = 1u << 20,
                                   .stripe_sets = &set, .stripe_set_count = 1 };
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(d, 0, 1, 1024);
}

static int fl_total_fsyncs(void) { int n = 0; for (int i = 0; i < 36; i++) n += atomic_load(&g_fsync_by_file[i]); return n; }

static void fl_write_part(struct drv *d, int part, int type_flags)
{
    struct blkreq r; uint8_t *buf = arena_alloc(4096); void *bb[1] = { buf }; uint32_t bl[1] = { 4096 };
    const int before = __atomic_load_n(&d->q[0].used->idx, __ATOMIC_ACQUIRE);
    memset(buf, 0x55 + part, 4096);
    r = blk_submit(d, 1 | (uint32_t)type_flags, (uint64_t)part * 128, 1, bb, bl, 0);
    drv_notify(d, 0);
    CHECK(drv_wait_used(d, 0, before + 1, 5000));            /* the used ring, not the status byte: blk_complete writes the status first and publishes the used entry later, so the blk_do that follows would take this completion for its own */
    CHECK_EQ(*r.status, 0);
}

/* A FLUSH syncs only the parts written since their last sync: the first one syncs every part once (nothing is known about earlier
 * writers), then only the written parts, then nothing at all. */
static void t_flush_syncs_only_dirty_parts(void)
{
    struct drv d;
    begin_flush_striped(&d);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    CHECK_EQ(fl_total_fsyncs(), FL_PARTS);
    for (int i = 0; i < FL_PARTS; i++) CHECK_EQ(g_fsync_by_file[4 + i], 1);
    fl_write_part(&d, 1, 0);
    fl_write_part(&d, 5, 0);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    CHECK_EQ(fl_total_fsyncs(), FL_PARTS + 2);
    CHECK_EQ(g_fsync_by_file[4 + 1], 2);
    CHECK_EQ(g_fsync_by_file[4 + 5], 2);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);          /* clean: no host call */
    CHECK_EQ(fl_total_fsyncs(), FL_PARTS + 2);
    atomic_store(&g_inj_fsync.err, 5); g_inj_fsync.count = 1;       /* a failed sync leaves the part dirty and is reported */
    fl_write_part(&d, 2, 0);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 1);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    CHECK_EQ(g_fsync_by_file[4 + 2], 2);                              /* the failed call did not count; the retry synced it */
    end();
}

/* The dirty parts of one FLUSH are synced concurrently on the writer pool. */
static void t_flush_syncs_parts_concurrently(void)
{
    struct drv d; long t0, ms;
    begin_flush_striped(&d);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    for (int i = 0; i < FL_PARTS; i++) fl_write_part(&d, i, 0);
    atomic_store(&g_fsync_delay_us, 60000);
    atomic_store(&g_fsync_peak, 0);
    t0 = now_ms();
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    ms = now_ms() - t0;
    atomic_store(&g_fsync_delay_us, 0);
    CHECK(atomic_load(&g_fsync_peak) >= 2);
    CHECK(ms < FL_PARTS * 60 - 60);                                   /* serial would be 480 ms */
    CHECK_EQ(fl_total_fsyncs(), 2 * FL_PARTS);
    end();
}

/* A read is not held up by a FLUSH in progress (a flush orders writes only). */
static void t_read_not_blocked_by_flush(void)
{
    struct drv d; struct blkreq f, r; uint8_t *buf; void *bb[1]; uint32_t bl[1] = { 4096 };
    begin_flush_striped(&d);
    fl_write_part(&d, 3, 0);
    atomic_store(&g_fsync_delay_us, 400000);
    f = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    drv_notify(&d, 0);
    usleep(30000);                                                    /* the flush is inside its fsyncs */
    CHECK_EQ(*f.status, 0xaa);
    buf = arena_alloc(4096); bb[0] = buf;
    r = blk_submit(&d, 0, 6 * 128, 1, bb, bl, 1);
    drv_notify(&d, 0);
    for (int i = 0; i < 200 && *r.status == 0xaa; i++) usleep(1000);
    CHECK_EQ(*r.status, 0);                                           /* answered within 200 ms ... */
    CHECK_EQ(*f.status, 0xaa);                                        /* ... while the flush still runs */
    atomic_store(&g_fsync_delay_us, 0);
    CHECK(drv_wait_used(&d, 0, 3, 5000));
    CHECK_EQ(*f.status, 0);
    end();
}

/* The first host error of a disk logs the one line; every distinct error also gets a detail line with its guest sector, and a failed read a probe line.  A repeat of an error
 * already reported (same part, op, block, errno) is counted and summarised, not logged again. */
static void t_host_error_log_once(void)
{
    struct drv d;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    g_log[0] = 0;
    g_inj_read = (struct inject){ .err = 5, .count = 1 };
    CHECK_EQ(io_one(&d, 0, 16), 1);
    CHECK(strstr(g_log, "ps5: blk host-error disk=vda part=0 op=read off=0x2000 len=0x1000 errno=5\n") != NULL);
    CHECK(strstr(g_log, "ps5: blk hosterr disk=vda n=1 part=0 op=read off=0x2000 len=0x1000 errno=5 blk=0 sector=16 bsector=0\n") != NULL);
    CHECK(strstr(g_log, "ps5: blk hostprobe disk=vda n=1 part=0 blk=0 off=0x0 retry=ok nb=-,-,ok,ok row=0/0 rowerr=0 failparts=-\n") != NULL);
    g_inj_read = (struct inject){ .err = 5, .count = 1 };
    CHECK_EQ(io_one(&d, 0, 24), 1);                          /* counted, not logged again */
    CHECK_EQ(count_str(g_log, "blk host-error"), 1);
    CHECK_EQ(count_str(g_log, "blk hosterr disk=vda n="), 1);
    CHECK_EQ(count_str(g_log, "blk hostprobe"), 1);
    CHECK(strstr(g_log, "ps5: blk hosterr disk=vda summary n=2 lines=1 suppressed=1\n") != NULL);
    CHECK_EQ(io_one(&d, 0, 16), 0);
    end();
}

/* Write and fsync failures name their op; a fsync has no offset or length. */
static void t_host_error_log_write_and_fsync(void)
{
    struct drv d;
    CHECK_EQ(begin_fua(&d, (size_t)CAP_SECTORS * 512), 0);
    g_log[0] = 0;
    g_inj_write = (struct inject){ .err = 28, .count = 1 };
    CHECK_EQ(io_one(&d, T_FUA_WRITE, 20), 1);
    CHECK(strstr(g_log, "ps5: blk host-error disk=vda part=0 op=write off=0x0 len=0x10000 errno=28\n") != NULL);
    CHECK(strstr(g_log, "ps5: blk hosterr disk=vda n=1 part=0 op=write off=0x0 len=0x10000 errno=28 blk=0 sector=0 bsector=0\n") != NULL);
    CHECK_EQ(count_str(g_log, "blk hostprobe"), 0);          /* only a failed read is probed */
    end();
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    g_log[0] = 0;
    g_inj_fsync = (struct inject){ .err = 5, .count = 1 };
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 1);
    CHECK(strstr(g_log, "ps5: blk host-error disk=vda part=0 op=fsync off=0x0 len=0x0 errno=5\n") != NULL);
    CHECK(strstr(g_log, "ps5: blk hosterr disk=vda n=1 part=0 op=fsync off=- len=- errno=5 blk=- sector=- bsector=-\n") != NULL);
    end();
}

/* On a striped disk a failed read names the guest sector of its (part, offset) by the stripe formula and the probe says which of the neighbouring blocks of the part and which
 * parts of the same row fail too.  8 parts of 2 blocks, stripe 64 KiB: logical block 8*row + part. */
static void t_host_error_probe_stripe(void)
{
    struct drv d;
    begin_flush_striped(&d);
    g_log[0] = 0;
    g_rf[4 + 3] = (struct rfail){ 5, 0, 128 << 10 };                               /* part 3: both of its blocks */
    g_rf[4 + 5] = (struct rfail){ 5, 0, 65536 };                                   /* part 5: its first block */
    CHECK_EQ(io_one(&d, 0, 3 * 128 + 8), 1);                                       /* part 3, row 0, +4 KiB */
    CHECK(strstr(g_log, "ps5: blk hosterr disk=vda n=1 part=3 op=read off=0x1000 len=0x1000 errno=5 blk=0 sector=392 bsector=384\n") != NULL);
    CHECK(strstr(g_log, "ps5: blk hostprobe disk=vda n=1 part=3 blk=0 off=0x0 retry=e5 nb=-,-,e5,- row=1/7 rowerr=5 failparts=5\n") != NULL);
    CHECK_EQ(io_one(&d, 0, 11 * 128 + 16), 1);                                     /* part 3, row 1 (logical block 11), +8 KiB */
    CHECK(strstr(g_log, "ps5: blk hosterr disk=vda n=2 part=3 op=read off=0x12000 len=0x1000 errno=5 blk=1 sector=1424 bsector=1408\n") != NULL);
    CHECK(strstr(g_log, "ps5: blk hostprobe disk=vda n=2 part=3 blk=1 off=0x10000 retry=e5 nb=-,e5,-,- row=0/7 rowerr=0 failparts=-\n") != NULL);
    CHECK_EQ(io_one(&d, 0, 5 * 128), 1);                                           /* part 5, row 0: part 3 fails in its row */
    CHECK(strstr(g_log, "ps5: blk hostprobe disk=vda n=3 part=5 blk=0 off=0x0 retry=e5 nb=-,-,ok,- row=1/7 rowerr=5 failparts=3\n") != NULL);
    end();
}

/* Lines per disk are bounded: a repeat of a reported error only counts, and the suppressed count prints at powers of two. */
static void t_host_error_budget(void)
{
    struct drv d;
    begin_flush_striped(&d);
    g_log[0] = 0;
    g_rf[4 + 1] = (struct rfail){ 5, 0, 128 << 10 };
    CHECK_EQ(io_one(&d, 0, 128 + 8), 1);                                           /* part 1, block 0 */
    CHECK_EQ(io_one(&d, 0, 9 * 128 + 8), 1);                                       /* part 1, block 1 */
    for (int i = 0; i < 20; i++)
        CHECK_EQ(io_one(&d, 0, 128 + 8 + (i % 2) * 8 * 128), 1);                   /* repeats of the two */
    CHECK_EQ(count_str(g_log, "blk hosterr disk=vda n="), 2);
    CHECK_EQ(count_str(g_log, "blk hostprobe"), 2);
    CHECK(strstr(g_log, "summary n=3 lines=2 suppressed=1\n") != NULL);
    CHECK(strstr(g_log, "summary n=4 lines=2 suppressed=2\n") != NULL);
    CHECK(strstr(g_log, "summary n=6 lines=2 suppressed=4\n") != NULL);
    CHECK(strstr(g_log, "summary n=10 lines=2 suppressed=8\n") != NULL);
    CHECK(strstr(g_log, "summary n=18 lines=2 suppressed=16\n") != NULL);
    CHECK(strstr(g_log, "suppressed=32\n") == NULL);
    end();
}

/* A whole row failing names every failing part, in order, joined by '+'. */
static void t_host_error_probe_row_all(void)
{
    struct drv d;
    begin_flush_striped(&d);
    g_log[0] = 0;
    for (int p = 0; p < FL_PARTS; p++)
        g_rf[4 + p] = (struct rfail){ 5, 0, 65536 };
    CHECK_EQ(io_one(&d, 0, 8), 1);                                                 /* part 0, row 0 */
    CHECK(strstr(g_log, "ps5: blk hostprobe disk=vda n=1 part=0 blk=0 off=0x0 retry=e5 nb=-,-,ok,- row=7/7 rowerr=5 failparts=1+2+3+4+5+6+7\n") != NULL);
    end();
}

/* At most FILE_PROBE_RUNS (16) probes per disk and boot, however many distinct errors there are; every distinct error still gets its detail line (here the same block fails
 * with 20 different errnos). */
static void t_host_error_probe_cap(void)
{
    struct drv d;
    CHECK_EQ(begin(0, (size_t)CAP_SECTORS * 512, &d), 0);
    g_log[0] = 0;
    for (int i = 0; i < 20; i++) {
        g_inj_read = (struct inject){ .err = 10 + i, .count = 1000000 };
        CHECK_EQ(io_one(&d, 0, 16), 1);
    }
    CHECK_EQ(count_str(g_log, "blk hosterr disk=vda n="), 20);
    CHECK_EQ(count_str(g_log, "blk hostprobe"), 16);
    end();
}

/* A short transfer that cannot complete (end of file) is logged with the offset of the failing call. */
static void t_host_error_log_eof(void)
{
    struct drv d;
    CHECK_EQ(begin(0, 512 * 100, &d), 0);
    g_log[0] = 0;
    CHECK_EQ(io_one(&d, 0, 100), 1);
    CHECK(strstr(g_log, "ps5: blk host-error disk=vda part=0 op=read off=0xc800 len=0x1000 errno=5\n") != NULL);
    end();
}

/* The log line names the part of a striped disk and the part-relative offset. */
static void t_host_error_log_names_part(void)
{
    struct drv d;
    g_drv_decline = 0;
    begin_flush_striped(&d);
    g_drv_decline = T_DECLINE_VENDOR;
    g_log[0] = 0;
    g_inj_write = (struct inject){ .err = 5, .count = 1 };
    CHECK_EQ(io_one(&d, T_FUA_WRITE, 3 * 128 + 8), 1);       /* part 3, 4 KiB into the stripe */
    CHECK(strstr(g_log, "ps5: blk host-error disk=vda part=3 op=write off=0x0 len=0x10000 errno=5\n") != NULL);
    end();
    g_drv_decline = 0;
    begin_flush_striped(&d);
    g_drv_decline = T_DECLINE_VENDOR;
    g_log[0] = 0;
    g_inj_fsync = (struct inject){ .err = 5, .count = 1 };
    CHECK_EQ(io_one(&d, T_FUA_WRITE, 5 * 128), 1);           /* FUA: the write lands, its fsync fails */
    CHECK(strstr(g_log, "ps5: blk host-error disk=vda part=5 op=fsync off=0x0 len=0x0 errno=5\n") != NULL);
    end();
}

/* The device says its backing store is solid state (DEV_BLK_F_NONROT) so the guest's disks are non-rotational; the bit is optional (a stock driver declines it and still gets FEATURES_OK). */
static void t_nonrot_offered_and_optional(void)
{
    struct drv d; uint64_t f = 0;
    g_drv_decline = 0;
    CHECK_EQ(begin(0, 1 << 20, &d), 0);
    mmio_w(&d, 0x014, 1); f = (uint64_t)mmio_r(&d, 0x010) << 32; mmio_w(&d, 0x014, 0); f |= mmio_r(&d, 0x010);
    CHECK(f & (1ull << T_BLK_F_NONROT));                              /* offered: the file backend is on SSD in every target (LKL_TARGET_BLK_SOLID_STATE) */
    CHECK(f & (1ull << T_BLK_F_FUA));
    end();
    g_drv_decline = T_DECLINE_VENDOR;                                 /* a driver without the overlay: FEATURES_OK all the same (drv_probe checks it) */
    CHECK_EQ(begin(0, 1 << 20, &d), 0);
    end();
}

/* FUA: the write is durable when acknowledged (pwritev, then fsync of that part only); no flush, no other part touched. */
static void t_fua_write_is_durable_when_acked(void)
{
    struct drv d; struct blkreq r; uint8_t *buf; void *bb[1]; uint32_t bl[1] = { 4096 }; uint64_t f = 0;
    g_drv_decline = 0;
    begin_flush_striped(&d);
    g_drv_decline = T_DECLINE_VENDOR;
    mmio_w(&d, 0x014, 1); f = (uint64_t)mmio_r(&d, 0x010) << 32; mmio_w(&d, 0x014, 0); f |= mmio_r(&d, 0x010);
    CHECK(f & (1ull << T_BLK_F_FUA));                                 /* FUA offered */
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);            /* every part clean */
    fl_write_part(&d, 5, 0);                                          /* dirty, deliberately not synced */
    for (int i = 0; i < 2000 && atomic_load(&g_write_calls) < 1; i++) usleep(1000);   /* a write-back build answers early */
    usleep(20000);
    int base = fl_total_fsyncs();
    atomic_store(&g_log_events, 1);
    atomic_store(&g_ev_n_write, 0); atomic_store(&g_ev_n_fsync, 0); atomic_store(&g_event_seq, 0);
    atomic_store(&g_fsync_delay_us, 150000);
    buf = arena_alloc(4096); memset(buf, 0x77, 4096); bb[0] = buf;
    r = blk_submit(&d, 1 | (1u << 30), 2 * 128, 1, bb, bl, 0);
    drv_notify(&d, 0);
    usleep(60000);
    CHECK_EQ(*r.status, 0xaa);                                        /* not acknowledged before its fsync finished */
    CHECK(drv_wait_used(&d, 0, 3, 5000));
    CHECK_EQ(*r.status, 0);
    atomic_store(&g_fsync_delay_us, 0);
    CHECK_EQ(fl_total_fsyncs(), base + 1);                            /* one fsync, of part 2 only */
    CHECK_EQ(g_fsync_by_file[4 + 2], 2);
    CHECK_EQ(g_ev_n_write, 1); CHECK_EQ(g_ev_n_fsync, 1);
    CHECK(g_ev_write_end[0] < g_ev_fsync[0]);                         /* pwritev, then fsync */
    CHECK_EQ(g_ev_fsync_file[0], 4 + 2);
    atomic_store(&g_log_events, 0);
    CHECK_EQ(pread(g_files[4 + 2].real_fd, bl, 1, 0), 1);
    CHECK_EQ(*(uint8_t *)bl, 0x77);
    end();
}


static void t_striped_sets(void)
{
    struct drv d;
    lkl_s32 fds[16];
    struct lkl_boot_stripe_set sets[2] = {
        { .size = 1u << 20, .part_count = 8, .stripe_bytes = 65536, .fds = fds },
        { .size = 2u << 20, .part_count = 8, .stripe_bytes = 262144, .fds = fds + 8 },
    };
    struct lkl_boot_disk disk = {
        .fd = 4, .flags = LKL_BOOT_F_DISK_SWAP | LKL_BOOT_F_DISK_STRIPED,
        .size = 3u << 20, .stripe_sets = sets, .stripe_set_count = 2,
    };
    int id = -1, used;
    char path[] = "/tmp/lkl-stripe-part-XXXXXX";

    reset_mocks();
    for (int i = 0; i < 16; i++) {
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, i < 8 ? 128u << 10 : 256u << 10), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        memcpy(path, "/tmp/lkl-stripe-part-XXXXXX", sizeof(path));
    }
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    struct lkl_boot_disk bad = disk;
    bad.size--;
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &bad, 1, &id), LKL_EINVAL);
    sets[0].stripe_bytes = 12345;
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), LKL_EINVAL);
    sets[0].stripe_bytes = 65536;
    sets[1].part_count = 7;
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), LKL_EINVAL);
    sets[1].part_count = 8;
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(&d, 0, 1, 1024);
    uint32_t len = 65536;
    uint8_t *source = arena_alloc(len), *dest = arena_alloc(len), check[65536];
    for (unsigned i = 0; i < len; i++)
        source[i] = (uint8_t)(i * 79u + 11u);
    CHECK_EQ(blk_do(&d, 1, ((1u << 20) - 32768) / 512, 1,
                    (void *[]){ source }, &len, 0, &used), 0);
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, &used), 0); /* early ACK does not imply persistence */
    CHECK_EQ(pread(g_files[11].real_fd, check, 32768, 65536 + 32768), 32768);
    CHECK(memcmp(check, source, 32768) == 0);
    CHECK_EQ(pread(g_files[12].real_fd, check, 32768, 0), 32768);
    CHECK(memcmp(check, source + 32768, 32768) == 0);
    CHECK_EQ(blk_do(&d, 0, ((1u << 20) - 32768) / 512, 1,
                    (void *[]){ dest }, &len, 1, &used), 0);
    CHECK(memcmp(dest, source, len) == 0);
    CHECK_EQ(g_fsync_calls, 16);
    end();
    for (int i = 0; i < 16; i++) {
        CHECK_EQ(g_files[4 + i].refs, 1);
        close(g_files[4 + i].real_fd);
        g_files[4 + i].real_fd = -1;
    }
}

/* A stripe set takes any part count from that of the 8 GiB layout to that of the 2 GiB layout (disk_stripe_v2), never beyond, and never more than LKL_BOOT_STRIPE_MAX_FILES files. */
static void t_striped_part_layouts(void)
{
    static const struct { uint64_t gib; unsigned parts; int ok; } cases[] = {
        { 17, 8, 1 }, { 17, 9, 1 }, { 17, 7, 0 }, { 17, 10, 0 }, { 17, 20, 0 },
        { 40, 8, 1 }, { 40, 12, 1 }, { 40, 20, 1 }, { 40, 19, 1 }, { 40, 21, 0 }, { 40, 7, 0 },
        { 4, 8, 1 }, { 4, 9, 0 },
        { 232, 116, 1 }, { 240, 120, 1 },       /* 320 GiB-class disks at the file budget: 2 GiB parts, up to the limit */
        { 242, 121, 0 }, { 400, 200, 0 },       /* a valid part count, but over LKL_BOOT_STRIPE_MAX_FILES: refused, not stalled later */
    };

    CHECK(lkl_boot_stripe_parts_ok(17ull << 30, 9) && lkl_boot_stripe_parts_ok(17ull << 30, 8) && !lkl_boot_stripe_parts_ok(17ull << 30, 10));
    CHECK(!lkl_boot_stripe_parts_ok(0, 8));
    for (unsigned c = 0; c < sizeof(cases) / sizeof(*cases); c++) {
        const uint64_t size = cases[c].gib << 30;
        lkl_s32 fds[256];
        const unsigned nfiles = cases[c].parts < 24 ? cases[c].parts : 24;      /* the mock descriptor table has 36 entries: bigger sets are refused before any is read */
        struct lkl_boot_stripe_set set = { .size = size, .part_count = cases[c].parts, .stripe_bytes = 1048576, .fds = fds };
        struct lkl_boot_disk disk = {
            .fd = 4, .flags = LKL_BOOT_F_DISK_SWAP | LKL_BOOT_F_DISK_STRIPED,
            .size = size, .stripe_sets = &set, .stripe_set_count = 1,
        };
        char path[] = "/tmp/lkl-stripe-part-XXXXXX";
        int id = -1;

        if (cases[c].ok && cases[c].parts > nfiles) {           /* accepted, but more files than the mock descriptor table holds: the predicate alone */
            CHECK(lkl_boot_stripe_parts_ok(size, cases[c].parts) && cases[c].parts <= LKL_BOOT_STRIPE_MAX_FILES);
            continue;
        }
        reset_mocks();
        for (unsigned i = 0; i < cases[c].parts && i < sizeof(fds) / sizeof(*fds); i++)
            fds[i] = 4;
        for (unsigned i = 0; i < nfiles; i++) {
            int fd = mkstemp(path);
            CHECK(fd >= 0);
            CHECK_EQ(unlink(path), 0);
            CHECK_EQ(ftruncate(fd, (off_t)(size / cases[c].parts + (1u << 20))), 0);       /* sparse */
            g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
            fds[i] = 4 + (int)i;
            memcpy(path, "/tmp/lkl-stripe-part-XXXXXX", sizeof(path));
        }
        CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
        CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), cases[c].ok ? 0 : LKL_EINVAL);
        end();
        for (unsigned i = 0; i < nfiles; i++) {
            close(g_files[4 + i].real_fd);
            g_files[4 + i].real_fd = -1;
        }
    }
}

/* Eight distinct part files admit eight blocked host writes, while a ninth
 * write to file 0 waits. The reserved worker still completes a short read;
 * queued adjacent writes coalesce inside a stripe, never across its edge. */
static void t_striped_part_writers_and_short_read(void)
{
    struct drv d;
    lkl_s32 fds[8];
    struct lkl_boot_stripe_set set = {
        .size = 1u << 20, .part_count = 8, .stripe_bytes = 65536, .fds = fds,
    };
    struct lkl_boot_disk disk = {
        .fd = 4, .flags = LKL_BOOT_F_DISK_SWAP | LKL_BOOT_F_DISK_STRIPED,
        .size = 1u << 20, .stripe_sets = &set, .stripe_set_count = 1,
    };
    struct blkreq writes[9], read, guard, pair[3];
    char path[] = "/tmp/lkl-stripe-part-XXXXXX";
    uint32_t len = 4096, half = 32768;
    uint8_t *payload, *returned, *a, *b, *c, check[32768];
    void *data;
    int id = -1;
    long until;

    reset_mocks();
    for (int i = 0; i < 8; i++) {
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, 128u << 10), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        memcpy(path, "/tmp/lkl-stripe-part-XXXXXX", sizeof(path));
    }
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 2, &id), 0);
    drv_probe(&d, 0, 2, 1024);
    payload = arena_alloc(len);
    returned = arena_alloc(len);
    memset(payload, 0x71, len);
    atomic_store(&g_write_gate_off, 0);
    for (int i = 0; i < 8; i++) {
        data = payload;
        writes[i] = blk_submit(&d, 1, i * 128, 1, &data, &len, 0);
    }
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_write_calls) < 7 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 7);    /* 8 host calls per striped disk: 7 writers + the short-read lane */
    data = payload;
    writes[8] = blk_submit(&d, 1, 8 * 128, 1, &data, &len, 0);
    data = returned;
    read = blk_submit(&d, 0, 9 * 128 + 8, 1, &data, &len, 1);
    drv_notify(&d, 0);
    until = now_ms() + 1000;
    while (*read.status == 0xaa && now_ms() < until)
        usleep(1000);
    CHECK_EQ(*read.status, 0);
    CHECK_EQ(returned[0], 0);
    CHECK_EQ(g_write_calls, 7);    /* the writer cap and file 0's busy part hold the rest */
    atomic_store(&g_write_gate_off, -1);
#ifdef WB_TESTS
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
#else
    CHECK(drv_wait_used(&d, 0, 10, 5000));
#endif
    for (int i = 0; i < 9; i++)
        CHECK_EQ(*writes[i].status, 0);
    CHECK_EQ(g_write_calls, 9);

    /* Keep this part busy until both halves of the next stripe are queued.
     * Otherwise a fast worker can dispatch the first half before its mate
     * arrives, making the coalescing assertion depend on host scheduling. */
    atomic_store(&g_write_gate_off, 0);
    data = payload;
    guard = blk_submit(&d, 1, 2 * 128, 1, &data, &len, 0);
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_write_calls) < 10 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_calls, 10);
    a = arena_alloc(half); b = arena_alloc(half); c = arena_alloc(half);
    memset(a, 0x4a, half); memset(b, 0x4b, half); memset(c, 0x4c, half);
    data = a; pair[0] = blk_submit(&d, 1, 10 * 128, 1, &data, &half, 0);
    data = b; pair[1] = blk_submit(&d, 1, 10 * 128 + 64, 1, &data, &half, 0);
    data = c; pair[2] = blk_submit(&d, 1, 11 * 128, 1, &data, &half, 0);
    drv_notify(&d, 0);
    atomic_store(&g_write_gate_off, -1);
#ifdef WB_TESTS
    CHECK(drv_wait_used(&d, 0, 15, 5000));
#else
    CHECK(drv_wait_used(&d, 0, 14, 5000));
#endif
    CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    CHECK_EQ(*guard.status, 0);
    for (int i = 0; i < 3; i++)
        CHECK_EQ(*pair[i].status, 0);
    CHECK_EQ(g_write_calls, 12);
    CHECK_EQ(g_max_write_iovs, 1);  /* the two halves of a block are one image: one host vector */
    CHECK_EQ(pread(g_files[6].real_fd, check, half, 65536), half);
    CHECK(memcmp(check, a, half) == 0);
    CHECK_EQ(pread(g_files[6].real_fd, check, half, 65536 + half), half);
    CHECK(memcmp(check, b, half) == 0);
    CHECK_EQ(pread(g_files[7].real_fd, check, half, 65536), half);
    CHECK(memcmp(check, c, half) == 0);
#ifdef WB_TESTS
    CHECK_EQ(g_fsync_calls, 10);          /* first flush: all 8 parts; second: only the two written since (files 6 and 7) */
#else
    CHECK_EQ(g_fsync_calls, 8);
#endif
    /* A deep FIFO for file 0 must not make seven idle file workers scan
     * those heads before taking the heads of files 1..7. No second kick. */
    {
        enum { HOT = 96, OTHER = 7 };
        struct blkreq hot[HOT], other[OTHER];
        long before = atomic_load(&g_write_calls);
        unsigned used_before = __atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE);
        unsigned other_used_before = __atomic_load_n(&d.q[1].used->idx, __ATOMIC_ACQUIRE);

        atomic_store(&g_write_gate_off, 0);
        for (int i = 0; i < HOT; i++) {
            data = payload;
            hot[i] = blk_submit(&d, 1, 0, 1, &data, &len, 0);
        }
        for (int i = 0; i < OTHER; i++) {
            data = payload;
            other[i] = blk_submit_q(&d, 1, 1, (i + 1) * 128, 1, &data, &len, 0);
        }
        drv_notify(&d, 0);
        drv_notify(&d, 1);
        until = now_ms() + 1500;
        while (atomic_load(&g_write_calls) < before + 7 && now_ms() < until)
            usleep(1000);
        CHECK_EQ(g_write_calls, before + 7);
        atomic_store(&g_write_gate_off, -1);
        CHECK(drv_wait_used(&d, 0, used_before + HOT, 5000));
        CHECK(drv_wait_used(&d, 1, other_used_before + OTHER, 5000));
        for (int i = 0; i < HOT; i++)
            CHECK_EQ(*hot[i].status, 0);
        for (int i = 0; i < OTHER; i++)
            CHECK_EQ(*other[i].status, 0);
        CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    }
    /* A two-file head starts both host calls together. A younger write
     * overlapping its second part and the following FLUSH must still wait. */
    {
        struct blkreq first, later, flush;
        uint8_t *newer = arena_alloc(len);
        unsigned used0 = __atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE);
        unsigned used1 = __atomic_load_n(&d.q[1].used->idx, __ATOMIC_ACQUIRE);
        long calls = atomic_load(&g_write_calls);
        uint8_t got;

        memset(newer, 0x82, len);
        atomic_store(&g_write_gate_entered, 0);
        atomic_store(&g_write_gate_strict, 1);
        atomic_store(&g_write_gate_off, 65536);          /* the second block of file 0 (the first piece goes to file 7, block 0, ungated) */
        data = payload;
        first = blk_submit_q(&d, 0, 1, (8 * 65536 - 2048) / 512, 1, &data, &len, 0);
        drv_notify(&d, 0);
        until = now_ms() + 1500;
        while (atomic_load(&g_write_gate_entered) == 0 && now_ms() < until)
            usleep(1000);
        CHECK_EQ(g_write_gate_entered, 1);
        data = newer;
        later = blk_submit_q(&d, 1, 1, 8 * 65536 / 512, 1, &data, &len, 0);
        flush = blk_submit_q(&d, 1, 4, 0, 0, NULL, NULL, 0);
        drv_notify(&d, 1);
        usleep(20000);
        CHECK(atomic_load(&g_write_calls) <= calls + 2);
#ifndef WB_TESTS
        CHECK_EQ(*later.status, 0xaa);
#endif
#ifdef WB_TESTS
        CHECK_EQ(*flush.status, 0xaa);                      /* an ACKed (cached) earlier write still holds the FLUSH */
#endif
#ifndef WB_TESTS
        CHECK_EQ(*first.status, 0xaa);
#endif
        atomic_store(&g_write_gate_off, -1);
        atomic_store(&g_write_gate_strict, 0);
        CHECK(drv_wait_used(&d, 0, used0 + 1, 5000));
        CHECK(drv_wait_used(&d, 1, used1 + 2, 5000));
        CHECK_EQ(*first.status, 0);
        CHECK_EQ(*later.status, 0);
        CHECK_EQ(*flush.status, 0);
        CHECK_EQ(pread(g_files[4].real_fd, &got, 1, 65536), 1);
        CHECK_EQ(got, 0x82);
    }
    /* Completion of an older in-flight read must wake the parked writer for
     * its part immediately; the worker's idle timeout is 250 ms. */
    {
        struct blkreq older, waiting;
        unsigned used0 = __atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE);
        unsigned used1 = __atomic_load_n(&d.q[1].used->idx, __ATOMIC_ACQUIRE);
        long reads = atomic_load(&g_read_calls), writes = atomic_load(&g_write_calls);

        atomic_store(&g_read_gate_off, 0);
        data = returned;
        older = blk_submit_q(&d, 0, 0, 3 * 128, 1, &data, &len, 1);
        drv_notify(&d, 0);
        until = now_ms() + 1500;
        while (atomic_load(&g_read_calls) < reads + 1 && now_ms() < until)
            usleep(1000);
        CHECK_EQ(g_read_calls, reads + 1);
        data = payload;
        waiting = blk_submit_q(&d, 1, 1, 3 * 128, 1, &data, &len, 0);
        drv_notify(&d, 1);
        usleep(15000);
        CHECK_EQ(g_write_calls, writes);
        atomic_store(&g_read_gate_off, -1);
        until = now_ms() + 100;
        while (atomic_load(&g_write_calls) < writes + 1 && now_ms() < until)
            usleep(1000);
        CHECK_EQ(g_write_calls, writes + 1);
        CHECK(drv_wait_used(&d, 0, used0 + 1, 5000));
        CHECK(drv_wait_used(&d, 1, used1 + 1, 5000));
        CHECK_EQ(*older.status, 0);
        CHECK_EQ(*waiting.status, 0);
        CHECK_EQ(blk_do(&d, 4, 0, 0, NULL, NULL, 0, NULL), 0);
    }
    end();
    for (int i = 0; i < 8; i++) {
        CHECK_EQ(g_files[4 + i].refs, 1);
        close(g_files[4 + i].real_fd);
        g_files[4 + i].real_fd = -1;
    }
}

/* Keep a fanned-out read in kern_preadv while HALT tears down the device.
 * Closing the part descriptors before its pieces finish causes EBADF and can
 * race guest DMA with the backend's destruction. */
static void *release_halted_read(void *unused)
{
    (void)unused;
    usleep(100000);
    CHECK_EQ(g_close_count, 0);
    CHECK(atomic_load(&g_host_reads_active) > 0);
    atomic_store(&g_read_gate_off, -1);
    return NULL;
}

static void t_halt_during_fanned_read(void)
{
    enum { PARTS = 8, STRIPE = 65536, SPAN = PARTS * STRIPE };
    struct drv d;
    lkl_s32 fds[PARTS];
    struct lkl_boot_stripe_set set = {
        .size = SPAN, .part_count = PARTS, .stripe_bytes = STRIPE, .fds = fds,
    };
    struct lkl_boot_disk disk = {
        .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED,
        .size = SPAN, .stripe_sets = &set, .stripe_set_count = 1,
    };
    char path[] = "/tmp/lkl-stripe-halt-XXXXXX";
    pthread_t release;
    struct blkreq r;
    uint32_t bytes = SPAN;
    void *dst;
    int id = -1;
    long until;

    reset_mocks();
    for (int i = 0; i < PARTS; i++) {
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, STRIPE), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        memcpy(path, "/tmp/lkl-stripe-halt-XXXXXX", sizeof(path));
    }
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(&d, 0, 1, 1024);
    dst = arena_alloc(SPAN);
    atomic_store(&g_read_gate_off, -2);
    r = blk_submit(&d, 0, 0, 1, &dst, &bytes, 1);
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_host_reads_active) < PARTS - 1 && now_ms() < until)
        usleep(1000);
    usleep(50000);
    CHECK_EQ(g_host_reads_active, PARTS - 1);                /* the last lane stays free for short reads */
    CHECK_EQ(*r.status, 0xaa);
    /* The younger overlapping write is queued behind this read. Keep it
     * above the write-back max request so both harness builds leave its
     * transport head outstanding until DEAD cancels it. */
    void *cancel_src = arena_alloc(2 * STRIPE);
    uint32_t cancel_bytes = 2 * STRIPE;
    memset(cancel_src, 0x5d, cancel_bytes);
    struct blkreq cancelled = blk_submit(&d, 1, 0, 1, &cancel_src, &cancel_bytes, 0);
    drv_notify(&d, 0);
    CHECK_EQ(*cancelled.status, 0xaa);
    CHECK_EQ(g_write_calls, 0);
    atomic_store(&g_dead, 1);
    CHECK_EQ(pthread_create(&release, NULL, release_halted_read, NULL), 0);
    end();
    CHECK_EQ(pthread_join(release, NULL), 0);
    CHECK_EQ(g_host_reads_active, 0);
    CHECK_EQ(g_close_count, PARTS);
    CHECK_EQ(*r.status, 0);
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), 1);
    CHECK_EQ(*cancelled.status, 0xaa);
    CHECK_EQ(g_write_calls, 0);
    uint8_t original[4096];
    CHECK_EQ(pread(g_files[4].real_fd, original, sizeof(original), 0), sizeof(original));
    for (size_t j = 0; j < sizeof(original); j++)
        CHECK_EQ(original[j], 0);
    atomic_store(&g_dead, 0);
    for (int i = 0; i < PARTS; i++) {
        CHECK_EQ(g_files[4 + i].refs, 1);
        close(g_files[4 + i].real_fd);
        g_files[4 + i].real_fd = -1;
    }
}

/* Parallel reads of separate guest buffers share physical stripes. A failed
 * piece or EOF must not shift the next piece into the wrong guest offset. */
static void t_concurrent_fanned_reads(void)
{
    enum { PARTS = 8, STRIPE = 65536, SPAN = 2 * PARTS * STRIPE,
           READS = 24, BYTES = 2 * STRIPE };
    struct drv d;
    lkl_s32 fds[PARTS];
    struct lkl_boot_stripe_set set = {
        .size = SPAN, .part_count = PARTS, .stripe_bytes = STRIPE, .fds = fds,
    };
    struct lkl_boot_disk disk = {
        .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED,
        .size = SPAN, .stripe_sets = &set, .stripe_set_count = 1,
    };
    struct blkreq requests[READS], past_end, eof, failed;
    uint8_t *buffers[READS], *invalid, *tail, *bad;
    char path[] = "/tmp/lkl-stripe-read-XXXXXX";
    uint32_t lengths[2] = { 3 * STRIPE / 2, STRIPE / 2 }, bytes = BYTES;
    int id = -1;

    reset_mocks();
    for (int p = 0; p < PARTS; p++) {
        uint8_t stripe[STRIPE];
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        for (int block = 0; block < 2; block++) {
            for (int j = 0; j < STRIPE; j++)
                stripe[j] = pat((size_t)(block * PARTS + p) * STRIPE + j);
            CHECK_EQ(pwrite(fd, stripe, STRIPE, block * STRIPE), STRIPE);
        }
        g_files[4 + p] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[p] = 4 + p;
        memcpy(path, "/tmp/lkl-stripe-read-XXXXXX", sizeof(path));
    }
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(&d, 0, 1, 1024);
    atomic_store(&g_read_delay_all_us, 1500);
    for (int i = 0; i < READS; i++) {
        void *iov[2];
        buffers[i] = arena_alloc(BYTES + 64);
        memset(buffers[i], 0xa5, BYTES + 64);
        iov[0] = buffers[i] + 32;
        iov[1] = buffers[i] + 32 + lengths[0];
        requests[i] = blk_submit(&d, 0, (uint64_t)(i % 15) * STRIPE / 512,
                                 2, iov, lengths, 1);
    }
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, READS, 5000));
    CHECK(atomic_load(&g_host_reads_peak) >= 2);
    for (int i = 0; i < READS; i++) {
        size_t start = (size_t)(i % 15) * STRIPE;
        CHECK_EQ(*requests[i].status, 0);
        int match = 1;
        for (size_t j = 0; j < BYTES; j++)
            if (buffers[i][32 + j] != pat(start + j)) {
                match = 0;
                break;
            }
        CHECK(match);
        for (int j = 0; j < 32; j++) {
            CHECK_EQ(buffers[i][j], 0xa5);
            CHECK_EQ(buffers[i][32 + BYTES + j], 0xa5);
        }
    }
    /* Crossing the advertised end used to finish its first stripe, then
     * spin forever because part_at(capacity) returns no next piece. */
    invalid = arena_alloc(BYTES + 64);
    memset(invalid, 0xa5, BYTES + 64);
    void *dst = invalid + 32;
    past_end = blk_submit(&d, 0, (uint64_t)(SPAN - STRIPE) / 512,
                          1, &dst, &bytes, 1);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, READS + 1, 1000));
    CHECK_EQ(*past_end.status, 1);
    int unchanged = 1;
    for (size_t j = 0; j < BYTES + 64; j++)
        if (invalid[j] != 0xa5) {
            unchanged = 0;
            break;
        }
    CHECK(unchanged);

    /* EOF halfway into the later stripe: the two guest iovecs cross its
     * boundary, but only the first half of that stripe receives host data. */
    CHECK_EQ(ftruncate(g_files[4].real_fd, STRIPE + STRIPE / 2), 0);
    tail = arena_alloc(BYTES + 64);
    memset(tail, 0xa5, BYTES + 64);
    void *eof_iov[2] = { tail + 32, tail + 32 + lengths[0] };
    eof = blk_submit(&d, 0, (uint64_t)7 * STRIPE / 512,
                     2, eof_iov, lengths, 1);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, READS + 2, 5000));
    CHECK_EQ(*eof.status, 1);
    for (size_t j = 0; j < STRIPE; j++)
        CHECK_EQ(tail[32 + j], pat(7 * STRIPE + j));
    for (size_t j = 0; j < STRIPE / 2; j++)
        CHECK_EQ(tail[32 + STRIPE + j], pat(8 * STRIPE + j));
    for (size_t j = STRIPE + STRIPE / 2; j < BYTES + 32; j++)
        CHECK_EQ(tail[32 + j], 0xa5);

    bad = arena_alloc(BYTES + 64);
    memset(bad, 0xa5, BYTES + 64);
    dst = bad + 32;
    g_inj_read = (struct inject){ .err = EIO, .count = 1 };
    failed = blk_submit(&d, 0, 0, 1, &dst, &bytes, 1);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, READS + 3, 5000));
    CHECK_EQ(*failed.status, 1);
    CHECK_EQ(__atomic_load_n(&d.q[0].used->idx, __ATOMIC_ACQUIRE), READS + 3);
    for (int j = 0; j < 32; j++) {
        CHECK_EQ(bad[j], 0xa5);
        CHECK_EQ(bad[32 + BYTES + j], 0xa5);
    }
    atomic_store(&g_read_delay_all_us, 0);
    end();
    for (int p = 0; p < PARTS; p++) {
        CHECK_EQ(g_files[4 + p].refs, 1);
        close(g_files[4 + p].real_fd);
        g_files[4 + p].real_fd = -1;
    }
}


/* A wide parent holds all sixteen parts through the last host call.  A FLUSH waits only for older write-back writes and older FLUSHes (blk_flush_ready), never for a
 * write-through write ahead of it: it passes the held wide write.  Its younger write overlaps the wide write and waits for it; one failing piece fails the parent. */
static void t_wide_stripe_fanout(void)
{
    struct drv d;
    lkl_s32 fds[16];
    struct lkl_boot_stripe_set sets[2] = {
        { .size = 512u << 10, .part_count = 8, .stripe_bytes = 65536, .fds = fds },
        { .size = 512u << 10, .part_count = 8, .stripe_bytes = 65536, .fds = fds + 8 },
    };
    struct lkl_boot_disk disk = {
        .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED,
        .size = 1u << 20, .stripe_sets = sets, .stripe_set_count = 2,
    };
    struct blkreq wide, flush, younger, read, failed, many[24];
    char path[] = "/tmp/lkl-stripe-wide-XXXXXX";
    uint32_t meg = 1u << 20, small = 4096;
    uint8_t *payload, *tail, *readback;
    void *data;
    long until;
    int id = -1;

    reset_mocks();
    for (int i = 0; i < 16; ++i) {
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, 65536), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        memcpy(path, "/tmp/lkl-stripe-wide-XXXXXX", sizeof(path));
    }
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 2, &id), 0);
    drv_probe(&d, 0, 2, 1024);
    payload = arena_alloc(meg);
    tail = arena_alloc(small);
    readback = arena_alloc(meg);
    memset(payload, 0x6a, meg);
    memset(tail, 0x79, small);
    if (getenv("DEV_BLK_FANOUT_BENCH")) {
        long begin, elapsed;

        atomic_store(&g_write_delay_all_us, 5500);
        data = payload;
        wide = blk_submit(&d, 1, 0, 1, &data, &meg, 0);
        begin = now_ms();
        drv_notify(&d, 0);
        CHECK(drv_wait_used(&d, 0, 1, 5000));
        elapsed = now_ms() - begin;
        CHECK_EQ(*wide.status, 0);
        printf("wide-stripe 1MiB write 16 parts: %ld ms %.2f MiB/s, host_peak=%d\n",
               elapsed, elapsed ? 1000. / elapsed : 0., atomic_load(&g_host_writes_peak));
        atomic_store(&g_write_delay_all_us, 0);
        goto teardown;
    }
    atomic_store(&g_write_gate_off, -2);
    data = payload;
    wide = blk_submit(&d, 1, 0, 1, &data, &meg, 0);
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_write_calls) < 7 && now_ms() < until)
        usleep(1000);
    usleep(50000);                                           /* the cap holds: no eighth write starts */
    CHECK_EQ(g_write_calls, 7);                              /* DEV_BLK_STRIPE_HOST_CALLS less the read lane */
    CHECK_EQ(g_host_writes_active, 7);
    CHECK_EQ(g_host_writes_peak, 7);
    CHECK_EQ(*wide.status, 0xaa);
    flush = blk_submit(&d, 4, 0, 0, NULL, NULL, 0);
    data = tail;
    younger = blk_submit(&d, 1, 0, 1, &data, &small, 0);
    drv_notify(&d, 0);
    until = now_ms() + 3000;                                 /* the FLUSH does not wait for the held write-through wide write: its sixteen part syncs finish while it is held */
    while ((*flush.status == 0xaa || atomic_load(&g_fsync_calls) < 16) && now_ms() < until)
        usleep(1000);
    CHECK_EQ(*flush.status, 0);
    CHECK_EQ(g_fsync_calls, 16);
    CHECK_EQ(*wide.status, 0xaa);
    CHECK_EQ(g_write_calls, 7);                              /* the younger write overlaps the held wide write: no host call of it yet */
    atomic_store(&g_write_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 3, 5000));
    CHECK_EQ(*wide.status, 0);
    CHECK_EQ(*flush.status, 0);
    CHECK_EQ(*younger.status, 0);
    for (int i = 0; i < 2000 && (atomic_load(&g_write_calls) < 17 || atomic_load(&g_host_writes_active) != 0); i++)
        usleep(1000);                                        /* a write-back build acknowledged the younger write before its host call */
    CHECK_EQ(g_fsync_calls, 16);
    CHECK_EQ(g_write_calls, 17);                             /* all 16 pieces, then the younger write */
    CHECK_EQ(g_host_writes_peak, 7);
    CHECK_EQ(pread(g_files[4].real_fd, readback, small, 0), small);
    CHECK(memcmp(readback, tail, small) == 0);
    CHECK_EQ(pread(g_files[19].real_fd, readback, 65536, 0), 65536);
    CHECK(memcmp(readback, payload + 15 * 65536, 65536) == 0);

    atomic_store(&g_read_gate_off, -2);
    data = readback;
    read = blk_submit(&d, 0, 0, 1, &data, &meg, 1);
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_read_calls) < 7 && now_ms() < until)
        usleep(1000);
    usleep(50000);
    CHECK_EQ(g_host_reads_active, 7);
    CHECK_EQ(g_host_reads_peak, 7);
    CHECK_EQ(*read.status, 0xaa);
    atomic_store(&g_read_gate_off, -1);
    CHECK(drv_wait_used(&d, 0, 4, 5000));
    CHECK_EQ(*read.status, 0);
    CHECK(memcmp(readback, tail, small) == 0);
    CHECK(memcmp(readback + small, payload + small, meg - small) == 0);

    g_inj_write = (struct inject){ .err = EIO, .skip = 7, .count = 1 };
    data = payload;
    failed = blk_submit(&d, 1, 0, 1, &data, &meg, 0);
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 5, 5000));
    CHECK_EQ(*failed.status, 1);
    CHECK_EQ(g_inj_write.count, 0);

    atomic_store(&g_host_writes_peak, 0);
    atomic_store(&g_write_delay_all_us, 40000);
    for (int i = 0; i < 24; ++i) {
        data = payload + i * small;
        many[i] = blk_submit(&d, 1, (uint64_t)(i % 16) * 128 +
                             (uint64_t)(i / 16) * 8, 1, &data, &small, 0);
    }
    drv_notify(&d, 0);
    CHECK(drv_wait_used(&d, 0, 29, 5000));
    CHECK_EQ(flush_now(&d), 0);                              /* a write-back build acknowledged the 24 writes before their host calls; this FLUSH waits for those, so the peak is final */
    CHECK_EQ(atomic_load(&g_host_writes_peak), 7);
    for (int i = 0; i < 24; ++i)
        CHECK_EQ(*many[i].status, 0);
    atomic_store(&g_write_delay_all_us, 0);
teardown:
    end();
    for (int i = 0; i < 16; ++i) {
        CHECK_EQ(g_files[4 + i].refs, 1);
        close(g_files[4 + i].real_fd);
        g_files[4 + i].real_fd = -1;
    }
}

/* Even when all wide parents have more stripe pieces ready, an idle worker
 * must take a disjoint short read before another bulk host call. */
static void t_wide_stripes_preserve_short_read(void)
{
    struct drv d;
    lkl_s32 fds[32];
    struct lkl_boot_stripe_set sets[4];
    struct lkl_boot_disk disk = {
        .fd = 4, .flags = LKL_BOOT_F_DISK_STRIPED,
        .size = 8u << 20, .stripe_sets = sets, .stripe_set_count = 4,
    };
    struct blkreq writes[3], read, guard, next, burst_reads[64];
    char path[] = "/tmp/lkl-stripe-priority-XXXXXX";
    uint32_t lengths[3] = { 2u << 20, 2u << 20, 1u << 20 }, small = 4096;
    uint8_t *payload, *returned;
    void *data;
    int id = -1;
    long until;

    reset_mocks();
    for (int s = 0; s < 4; ++s)
        sets[s] = (struct lkl_boot_stripe_set){
            .size = 2u << 20, .part_count = 8,
            .stripe_bytes = 65536, .fds = fds + 8 * s,
        };
    for (int i = 0; i < 32; ++i) {
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        CHECK_EQ(unlink(path), 0);
        CHECK_EQ(ftruncate(fd, 256u << 10), 0);
        g_files[4 + i] = (struct mock_file){ .real_fd = fd, .refs = 1 };
        fds[i] = 4 + i;
        memcpy(path, "/tmp/lkl-stripe-priority-XXXXXX", sizeof(path));
    }
    CHECK_EQ(lkl_dev_init(&g_ki, &g_kabi, &g_ops), 0);
    CHECK_EQ(lkl_dev_blk_add_file(&g_main_td, &disk, 1, &id), 0);
    drv_probe(&d, 0, 1, 1024);
    payload = arena_alloc(2u << 20);
    returned = arena_alloc(small);
    memset(payload, 0x5c, 2u << 20);
    atomic_store(&g_write_delay_all_us, 100000);
    for (int i = 0; i < 3; ++i) {
        uint64_t sector = i == 0 ? (1u << 20) / 512 :
                          i == 1 ? (4u << 20) / 512 : (6u << 20) / 512;
        data = payload;
        writes[i] = blk_submit(&d, 1, sector, 1, &data, &lengths[i], 0);
    }
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_write_calls) < 24 && now_ms() < until)
        usleep(1000);
    CHECK(atomic_load(&g_write_calls) >= 24);
    data = returned;
    read = blk_submit(&d, 0, (7u << 20) / 512, 1, &data, &small, 1);
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (*read.status == 0xaa && now_ms() < until)
        usleep(1000);
    CHECK_EQ(*read.status, 0);
    CHECK_EQ(returned[0], 0);
    CHECK(*writes[0].status == 0xaa || *writes[1].status == 0xaa ||
          *writes[2].status == 0xaa);
    /* A same-part guard parks an eligible write while short reads build up
     * the original eight-read burst; release it while fanouts still run. */
    atomic_store(&g_write_gate_entered, 0);
    atomic_store(&g_write_gate_strict, 1);
    atomic_store(&g_write_gate_off, 131072);
    atomic_store(&g_write_gate_file, 4 + 24);                /* set 3, part 0: only the guard writes this block */
    data = payload;
    guard = blk_submit(&d, 1, ((7u << 20) + 8192) / 512, 1, &data, &small, 0);
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_write_gate_entered) == 0 && now_ms() < until)
        usleep(1000);
    CHECK_EQ(g_write_gate_entered, 1);
    long before_reads = atomic_load(&g_read_calls);
    atomic_store(&g_burst_observe_off, 131072);
    atomic_store(&g_burst_observe_file, 4 + 24);
    data = payload;
    next = blk_submit(&d, 1, ((7u << 20) + 16384) / 512, 1, &data, &small, 0);
    atomic_store(&g_read_delay_all_us, 5000);
    for (int i = 0; i < 64; ++i) {
        data = arena_alloc(small);
        burst_reads[i] = blk_submit(&d, 0, ((7u << 20) + 65536) / 512,
                                    1, &data, &small, 1);
    }
    drv_notify(&d, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_read_calls) < before_reads + 8 && now_ms() < until)
        usleep(1000);
    CHECK(atomic_load(&g_read_calls) >= before_reads + 8);
    atomic_store(&g_write_gate_off, -1);
    atomic_store(&g_write_gate_strict, 0);
    until = now_ms() + 1500;
    while (atomic_load(&g_burst_reads_at_write) < 0 && now_ms() < until)
        usleep(1000);
    CHECK(atomic_load(&g_burst_reads_at_write) >= before_reads + 8);
    CHECK(atomic_load(&g_burst_reads_at_write) < before_reads + 64);
    CHECK(drv_wait_used(&d, 0, 70, 5000));
    CHECK_EQ(*guard.status, 0);
    CHECK_EQ(*next.status, 0);
    for (int i = 0; i < 64; ++i)
        CHECK_EQ(*burst_reads[i].status, 0);
    atomic_store(&g_read_delay_all_us, 0);
    for (int i = 0; i < 3; ++i)
        CHECK_EQ(*writes[i].status, 0);
    atomic_store(&g_write_delay_all_us, 0);
    end();
    for (int i = 0; i < 32; ++i) {
        CHECK_EQ(g_files[4 + i].refs, 1);
        close(g_files[4 + i].real_fd);
        g_files[4 + i].real_fd = -1;
    }
}

#include "dev_vpci_host.inc"                                  /* the virtio-PCI transport (dev_vpci.c) tests */

static unsigned long long mock_time_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
}

int main(void)
{
    int fd = mkstemp(g_path); assert(fd >= 0); close(fd);
    g_arena = aligned_alloc(4096, ARENA_BYTES);
    for (int i = 0; i < 36; i++) g_files[i].real_fd = -1;
    fill_tables();
    g_ops.mem_alloc = mock_mem_alloc; g_ops.mem_free = mock_mem_free;
    g_ops.sem_alloc = mock_sem_alloc; g_ops.sem_free = mock_sem_free; g_ops.sem_up = mock_sem_up; g_ops.sem_down = mock_sem_down;
    g_ops.mutex_alloc = mock_mutex_alloc; g_ops.mutex_free = mock_mutex_free; g_ops.mutex_lock = mock_mutex_lock; g_ops.mutex_unlock = mock_mutex_unlock;
    g_ops.thread_create = mock_thread_create_maybe_fail; g_ops.thread_join = mock_thread_join; g_ops.panic = mock_panic;
    g_ops.time = mock_time_ns;
    dev_test_curthread = mock_curthread;
    dev_blk_file_test_no_cap = 1;           /* the tests below pin the scheduler's own concurrency; t_gate_* turn the gate on */
    dev_blk_file_test_cache_blocks = 64;    /* small enough for the eviction tests */
    g_irq_thread_run = 1;
    pthread_create(&g_irq_thread, NULL, irq_thread, NULL);
#ifdef PROF_TESTS
    t_blkdiag_block_counters();        /* the per-disk profile build: only the counters test (the rest runs in the other builds) */
    t_hostlog_roundtrip();
    t_blkdiag_dur();
    goto finish;
#endif
    if (getenv("DEV_BLK_READ_PARENT_ONLY")) {
        t_read_parents_never_run_write_pieces();
        goto finish;
    }
    if (getenv("DEV_BLK_STRIPE_GATE_ONLY")) {
        t_striped_part_writers_and_short_read();
        goto finish;
    }
    if (getenv("DEV_BLK_STRIPE_BENCH")) {
        t_stripe_call_shape_bench((unsigned)atoi(getenv("DEV_BLK_STRIPE_BENCH")));
        goto finish;
    }
    if (getenv("DEV_BLK_FANOUT_ONLY") || getenv("DEV_BLK_FANOUT_BENCH")) {
        t_wide_stripe_fanout();
        if (!getenv("DEV_BLK_FANOUT_BENCH"))
            t_wide_stripes_preserve_short_read();
        goto finish;
    }
    if (getenv("DEV_BLK_FANOUT_HALT_ONLY")) {
        t_halt_during_fanned_read();
        goto finish;
    }
    if (getenv("DEV_BLK_FANOUT_STRESS_ONLY")) {
        t_concurrent_fanned_reads();
        goto finish;
    }
    if (getenv("DEV_BLK_HOSTLOG_DUMP")) {                  /* ps5/pf/pfview tests: the lines of a run of known shape and the calls they must decode to */
        t_hostlog_dump(getenv("DEV_BLK_HOSTLOG_DUMP"));
        goto finish;
    }
#ifdef WB_TESTS
    if (getenv("DEV_BLK_WB_DRAIN_ONLY")) {
        t_wb_drain_on_shutdown(0, 0);
        t_wb_drain_on_shutdown(1, 0);
        t_wb_drain_on_shutdown(0, 1);
        t_wb_drain_on_shutdown(1, 1);
        goto finish;
    }
#endif
    t_striped_sets();
    t_striped_part_layouts();
    t_flush_syncs_only_dirty_parts();
    t_flush_syncs_parts_concurrently();
    t_read_not_blocked_by_flush();
    t_fua_write_is_durable_when_acked();
    t_nonrot_offered_and_optional();
#ifdef WB_TESTS
    t_hostlog_wb();
#else
    t_hostlog_roundtrip();
    t_hostlog_seq_gap();
    t_hostlog_flush_age();
    t_hostlog_rate();
#endif
    t_host_error_log_once();
    t_host_error_log_write_and_fsync();
    t_host_error_log_eof();
    t_host_error_log_names_part();
    t_host_error_probe_stripe();
    t_host_error_budget();
    t_host_error_probe_row_all();
    t_host_error_probe_cap();
    t_wide_stripe_fanout();
    t_wide_stripes_preserve_short_read();
    t_halt_during_fanned_read();
    t_concurrent_fanned_reads();
    t_striped_part_writers_and_short_read();
    t_read_lanes();
    t_read_lanes_plain_disk();
    t_read_parents_never_run_write_pieces();
    t_call_areas_wait_not_fail();
#ifdef WB_TESTS
    t_swap_ring_split();
    t_swap_linger();
#endif
    t_stripe_1m_blocks_share_a_call();
    t_stripe_1m_flush_splits_calls();
    t_stripe_64k_same_part_adjacent();
    t_stripe_64k_order_and_newest_wins();
    t_overlap_keeps_order();
    t_disjoint_blocks_run_together();
    t_same_block_writes_merge();
    t_partial_block_reads_once();
    t_short_last_block();
    t_wide_write_edges();
    t_block_cache_bounded();
    t_block_cache_not_stale();
    t_block_read_past_eof_is_zeros();
    t_flush_orders_block_writes();
    t_read_sees_merged_data();
    t_merged_write_error_fails_all();
    t_merged_read_error_fails_all();
    t_random_block_model();
#ifdef WB_TESTS
    t_wb_mixed_merge();
#endif
    t_block_event_idx();
    t_wide_sg_io();
    t_wide_swap_batch();
    t_read_bypasses_queued_writes();
    t_active_read_caps_write_merge();
    t_outstanding_write_bytes_are_bounded();
    t_bulk_read_budget_preserves_refault();
    t_bulk_read_bytes_are_bounded();
    t_short_reads_yield_to_write_and_flush();
#ifdef LKL_SMP
    t_multiple_queues();
    t_parked_write_credit_and_flush();
    t_busy_write_queue_yields();
    t_read_snapshot_precedes_later_write();
    t_parked_oversize_and_error();
    t_parked_oldest_credit_inversion();
    t_parked_oversize_overlap();
    t_cross_vq_overlap_credit_stress();
#endif
#ifdef WB_TESTS
    t_negotiate_and_config();
    t_eof_and_range();
    t_wb_acks_before_host();
    t_swap_write_back();
    t_swap_cluster_write_back();
    t_swap_coalesce();
    t_swap_cached_read_overlay();
    t_swap_deferred_error_fails_read();
    t_swap_cache_bounded();
    t_wb_coalesce();
    t_wb_read_after_write();
    t_wb_flush_barrier();
    t_wb_error_fails_flush();
    t_wb_shutdown_stall_synced();
    t_wb_shutdown_stall_reports_loss();
    t_wb_ring_full();
#ifdef LKL_SMP
    t_wb_deferred_head_retains_guest_credit();
    t_wb_halt_drops_parked_head();
#endif
    t_wb_drain_on_shutdown(0, 0);
    t_wb_drain_on_shutdown(1, 0);
    t_wb_drain_on_shutdown(0, 1);
    t_wb_drain_on_shutdown(1, 1);
#else
    t_negotiate_and_config();
    t_dead_before_fini();
    t_queue_depth();
    t_write_read_multi_iov();
    t_partial_and_eintr();
    t_error_mapping();
    t_eof_and_range();
    t_flush_and_order();
    t_barrier_both_ways();
    t_random_batches();
    t_bfs_batch_holes();
    t_bfs_partial_edges();
    t_bfs_sync_retry();
    t_bfs_sync_fails();
    t_bfs_no_import();
    t_swap_dirty_trim();
    t_swap_dirty_trim_error();
    t_root_trimmed();
    t_trim_ignores_host_free_pages();
    t_bfs_failed_batch();
    t_bfs_group_commit();
    t_read_cache();
    t_cache_join();
    t_gate();
    t_swapmap();
    t_concurrent_reads();
    t_read_only();
    t_bad_rings();
    t_net_router();
    t_add_failures();
    t_vpci_setup();
    t_vpci_no_region();
    t_vpci_dataflow();
    t_vpci_coexist();

#endif
finish:

    pthread_mutex_lock(&g_irq_m); g_irq_thread_run = 0; pthread_cond_signal(&g_irq_c); pthread_mutex_unlock(&g_irq_m);
    pthread_join(g_irq_thread, NULL);
    unlink(g_path);
    printf("core/dev host test: %d checks, %d failed, mem allocs %ld, outstanding %ld\n",
           g_checks, g_failed, (long)g_mem_allocs, (long)g_mem_outstanding);
    return g_failed ? 1 : 0;
}
