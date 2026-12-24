/*
 * host.c - host layer life cycle, import access, counters.
 */
#include "host_internal.h"

const struct lkl_kimports *host_ki;
const struct lkl_kabi *host_kabi;
struct lkl_host_cfg host_cfg;
#ifndef LKL_HOST_TEST
unsigned long host_pc_curthread_off;
#endif
int (*lkl_host_pri_hook)(void *td, int role);
unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid, lkl_s32 native_pid,
				   struct lkl_host_priority *priority);
unsigned int lkl_host_pri_remote;	/* a lkl_host_pri_apply on another thread's endpoint can succeed (FreeBSD); 0: only the caller's own (PS5) */
int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
int (*lkl_host_ram_exports_live)(void);
lkl_u64 lkl_host_gpu_guest_bytes;
lkl_u32 lkl_host_donor_exiting;
unsigned long long (*lkl_host_born_hook)(int path, void *creator_td, void *child_td, unsigned long long cookie);
int (*lkl_host_td_sched_read)(void *td, struct lkl_host_td_sched *out);
int (*lkl_host_rq_cpu_read)(unsigned cpu, unsigned pri, struct lkl_host_rq_cpu *out);
static u32 host_up;
static u32 audit_leaks_last;

/* Allocation audit.  Lock-free open-addressing table keyed by pointer: a slot is 0 (never used), TOMB (freed), BUSY (being
 * filled) or a live pointer.  Insert claims a 0/TOMB slot with a CAS, removal turns the pointer into TOMB; probes pass over TOMB
 * and BUSY.  The table itself is a raw malloc (never tracked); audit_tab == NULL means the audit is off. */
#define AUDIT_SLOTS 8192u
#define AUDIT_PROBE 64u
#define AUDIT_TOMB  ((void *)1)
#define AUDIT_BUSY  ((void *)2)
struct audit_rec {
    void *p;
    u32 size, kind;
    void *a, *b;
};
static struct audit_rec *audit_tab;
static u32 audit_overflow;

static u32
audit_hash(const void *p)
{
    return (u32)(((unsigned long)p >> 4) * 2654435761ul) & (AUDIT_SLOTS - 1);
}

static void
audit_add(struct audit_rec *tab, void *p, unsigned long size, u32 kind, void *a, void *b)
{
    u32 h = audit_hash(p), n;

    for (n = 0; n < AUDIT_PROBE; n++, h = (h + 1) & (AUDIT_SLOTS - 1)) {
        void *cur = __atomic_load_n(&tab[h].p, __ATOMIC_ACQUIRE);

        if ((cur == NULL || cur == AUDIT_TOMB) &&
            __atomic_compare_exchange_n(&tab[h].p, &cur, AUDIT_BUSY, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            tab[h].size = (u32)size;
            tab[h].kind = kind;
            tab[h].a = a;
            tab[h].b = b;
            __atomic_store_n(&tab[h].p, p, __ATOMIC_RELEASE);
            return;
        }
    }
    __atomic_add_fetch(&audit_overflow, 1, __ATOMIC_RELAXED);
}

static void
audit_del(struct audit_rec *tab, void *p)
{
    u32 h = audit_hash(p), n;

    for (n = 0; n < AUDIT_PROBE; n++, h = (h + 1) & (AUDIT_SLOTS - 1)) {
        void *cur = __atomic_load_n(&tab[h].p, __ATOMIC_ACQUIRE);

        if (cur == NULL)
            return;
        if (cur == p) {
            (void)__atomic_compare_exchange_n(&tab[h].p, &cur, AUDIT_TOMB, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            return;
        }
    }
}

int
host_alloc_audit_init(void)
{
    audit_overflow = 0;
    audit_leaks_last = 0;
    audit_tab = NULL;
    if (!(host_cfg.flags & LKL_HOST_CFG_ALLOC_AUDIT))
        return 0;
    audit_tab = HK(malloc)(AUDIT_SLOTS * sizeof(struct audit_rec), HK(m_lkl), HOST_M_WAITOK | HOST_M_ZERO);
    return audit_tab != NULL;
}

/* Called at the very end of lkl_host_fini (import pointers still valid, all host threads gone).  `ref` is the address of
 * host_kmalloc_at: the symbolizer subtracts it from nm's value for that symbol to undo relocation. */
void
host_alloc_audit_report(void)
{
    struct audit_rec *tab = audit_tab;
    u32 i, n = 0;

    if (tab == NULL)
        return;
    for (i = 0; i < AUDIT_SLOTS; i++) {
        void *p = __atomic_load_n(&tab[i].p, __ATOMIC_ACQUIRE);

        if (p == NULL || p == AUDIT_TOMB || p == AUDIT_BUSY)
            continue;
        n++;
        (void)host_log_printf("core: LEAK p=%p n=%u k=%u a=%p b=%p ref=%p", p, tab[i].size, tab[i].kind, tab[i].a,
                              tab[i].b, (void *)host_kmalloc_at);
    }
    if (n != 0 || audit_overflow != 0)
        (void)host_log_printf("core: LEAK total=%u untracked_overflow=%u", n, audit_overflow);
    audit_leaks_last = n;
    audit_tab = NULL;
    HK(free)(tab, HK(m_lkl));
}

extern _Bool lkl_host_control_owned(void) __attribute__((weak));     /* kernel: this thread holds the control lock (host_internal.h host_control_owner) */

int
host_control_owner(void)
{
    return lkl_host_control_owned != NULL && lkl_host_control_owned();
}

#if LKL_CORE_TEST
extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt);
__attribute__((weak)) unsigned long lkl_core_user_option(const char *key, unsigned long dflt) { (void)key; return dflt; }
unsigned long long host_op_time(void);

/* Test-only stall model of the host disk (dev_blk_file.c file_test_model documents the options).  `armed` is set by the doorbell, the windows are measured from the moment it was set.  Both
 * the disk workers (host_test_stall_remaining_ns(0)) and, with blk_stall_famine=1, every sleeping host allocation and kthread creation (host_test_famine_wait) ask the same clock, so the
 * page famine that goes with a stuck BFS write is reproduced without a PS5. */
static struct { u64 origin_ns; u32 armed; } stall_model;
static void famine_report(void);
#ifndef LKL_HOST_TEST
static void freeze_watch_main(void *arg);
static u32 fz_started;
#endif

void
host_test_stall_arm(int on)
{
    u32 zero = 0;

    if (!on) {
        if (__atomic_exchange_n(&stall_model.armed, 0, __ATOMIC_SEQ_CST) != 0)
            (void)host_log_printf("core: test stall model disarmed\n");
        famine_report();
        return;
    }
    if (__atomic_load_n(&stall_model.armed, __ATOMIC_SEQ_CST) != 0)
        return;
    __atomic_store_n(&stall_model.origin_ns, host_op_time(), __ATOMIC_SEQ_CST);
    if (__atomic_compare_exchange_n(&stall_model.armed, &zero, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
#ifndef LKL_HOST_TEST
        if (lkl_core_user_option("blk_freeze_watch", 0) != 0 && __atomic_exchange_n(&fz_started, 1, __ATOMIC_SEQ_CST) == 0)
            (void)host_thread_create_named(freeze_watch_main, NULL, "lkl-fzwatch");
#endif
        (void)host_log_printf("core: test stall model armed stall_ms=%lu after_ms=%lu period_ms=%lu famine=%lu", lkl_core_user_option("blk_stall_ms", 0),
                              lkl_core_user_option("blk_stall_after_ms", 0), lkl_core_user_option("blk_stall_period_ms", 0), lkl_core_user_option("blk_stall_famine", 0));
}

/* Test blobs, blk_freeze_watch=1: while the stall model is armed a kthread watches the guest's clockevent handler count; when it does not move for a second (the guest's timer interrupt is not
 * being delivered: a frozen guest, whatever its CPU tokens say) it writes every host thread of the core with its wait (kind, channel, object) and the timer state into the log ring, and again 3 s
 * and 6 s into the same freeze.  Nothing the harness does (no ctl op, no lease) is involved. */
#ifndef LKL_HOST_TEST
extern void lkl_host_timer_counts(u64 *set, u64 *callout, u64 *run);
extern void lkl_host_threads_dump(unsigned long base);
extern int lkl_host_thread_runstate(void *td);
extern void lkl_host_threads_each(void (*fn)(void *td, const char *name, int kthread, void *arg), void *arg);
extern struct lkl_blob_header lkl_blob_header;
struct fz_census { u32 n[6]; u32 listed; };

static void
fz_census_one(void *td, const char *name, int kthread, void *arg)
{
    struct fz_census *c = arg;
    int rs = lkl_host_thread_runstate(td);

    c->n[rs >= 1 && rs <= 4 ? (unsigned)rs : 0]++;
    if ((rs == 2 || rs == 3 || rs == 4) && c->listed < 24) {           /* runnable or on a CPU: the threads that could be starving the others */
        c->listed++;
        (void)host_log_printf("core: freezewatch thr td=%lx %s%s rs=%d\n", (unsigned long)td, name != NULL ? name : "?", kthread ? "" : " (ept)", rs);
    }
}

/* The host's run state of every thread of the core (1 asleep, 2/3 runnable, 4 on a CPU) and the runnable ones by name. */
static void
fz_census_dump(const char *why, u64 ms)
{
    struct fz_census c = { { 0 }, 0 };

    lkl_host_threads_each(fz_census_one, &c);
    (void)host_log_printf("core: freezewatch %s %llu ms: threads asleep=%u runnable=%u/%u on_cpu=%u other=%u\n", why, (unsigned long long)ms, c.n[1], c.n[2], c.n[3], c.n[4], c.n[0]);
}

static void
freeze_watch_main(void *arg)
{
    u64 set, cb, run, last_run = ~0ull, last_move = host_op_time(), now, prev = host_op_time();
    u32 dumps = 0;

    (void)arg;
    (void)host_log_printf("core: freezewatch started\n");
    while (host_ki != NULL && __atomic_load_n(&stall_model.armed, __ATOMIC_SEQ_CST) != 0 && !lkl_host_is_dead()) {
        (void)HK(pause_sbt)("lklfzw", (lkl_s64)((100000000ull << 32) / 1000000000ull), 0, 0);
        lkl_host_timer_counts(&set, &cb, &run);
        now = host_op_time();
        if (now - prev > 400000000ull)      /* this thread asked for 100 ms: the host's timer / scheduler gave it back late, whatever the guest is doing */
            fz_census_dump("watcher loop late", (now - prev) / 1000000ull);
        prev = now;
        if (run != last_run) {
            last_run = run;
            last_move = now;
            dumps = 0;
            continue;
        }
        if (now - last_move >= 1000000000ull * (dumps == 0 ? 1 : dumps == 1 ? 3 : 6) && dumps < 3) {
            (void)host_log_printf("core: freezewatch clockevent handler idle %llu ms (cb=%llu run=%llu): host threads follow\n", (unsigned long long)((now - last_move) / 1000000ull),
                                  (unsigned long long)cb, (unsigned long long)run);
            fz_census_dump("clockevent idle", (now - last_move) / 1000000ull);
            lkl_host_threads_dump(lkl_blob_header.relocated_base);
            dumps++;
        }
    }
    __atomic_store_n(&fz_started, 0, __ATOMIC_SEQ_CST);
}
#endif

/* Nanoseconds left of the window now open (0 = none; with `alloc` only while blk_stall_famine=1). */
u64
host_test_stall_remaining_ns(int alloc)
{
    u64 len, after, period, repeat, t, k, off;

    if (!__atomic_load_n(&stall_model.armed, __ATOMIC_SEQ_CST))
        return 0;
    len = (u64)lkl_core_user_option("blk_stall_ms", 0) * 1000000ull;
    if (len == 0 || (alloc && lkl_core_user_option("blk_stall_famine", 0) == 0))
        return 0;
    after = (u64)lkl_core_user_option("blk_stall_after_ms", 0) * 1000000ull;
    period = (u64)lkl_core_user_option("blk_stall_period_ms", 0) * 1000000ull;
    repeat = lkl_core_user_option("blk_stall_repeat", period != 0 ? 1000000ul : 1ul);
    t = host_op_time() - __atomic_load_n(&stall_model.origin_ns, __ATOMIC_SEQ_CST);
    if (t < after)
        return 0;
    t -= after;
    k = period != 0 ? t / period : 0;
    if (k >= repeat)
        return 0;
    off = t - k * period;
    return off < len ? len - off : 0;
}

/* Who the famine gate held: the call sites (offset into the blob text) of the sleeping allocations and thread creations that met an open window, and whether the caller held the kernel's control lock
 * (`ctl`: the one host thread that every lease acquisition of a thread without a bound task queues behind), printed when the model is disarmed. */
extern char __core_text_start[] __attribute__((weak));
extern _Bool lkl_cpu_held_by_self(void) __attribute__((weak));
#define FAM_SITES 32u
static struct { unsigned long key; u32 n; } fam_site[FAM_SITES];     /* key = offset << 3 | holds a CPU token << 2 | owns the control lock << 1 | 1 */

static void
famine_note(void *site)
{
    unsigned long off = (unsigned long)site - (unsigned long)__core_text_start;
    unsigned long key = off << 3 | (unsigned long)(lkl_cpu_held_by_self != NULL && lkl_cpu_held_by_self()) << 2 | (unsigned long)(host_control_owner() != 0) << 1 | 1ul;
    u32 i;

    for (i = 0; i < FAM_SITES; i++) {
        unsigned long cur = __atomic_load_n(&fam_site[i].key, __ATOMIC_ACQUIRE);
        unsigned long none = 0;

        if (cur == 0 && __atomic_compare_exchange_n(&fam_site[i].key, &none, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            cur = key;
        if (cur == key) {
            __atomic_add_fetch(&fam_site[i].n, 1, __ATOMIC_RELAXED);
            return;
        }
    }
}

void
host_test_famine_wait(void *site, unsigned long size)
{
    u64 rem;

    if (size < 4096 && lkl_core_user_option("blk_stall_famine", 0) == 2)      /* famine=2: only the page-granular allocations wait (a stack, a vmspace, a slab), not the small ones a warm zone serves */
        return;
    while (host_ki != NULL && (rem = host_test_stall_remaining_ns(1)) != 0) {
        famine_note(site);
        if (rem > 10000000ull)
            rem = 10000000ull;
        (void)HK(pause_sbt)("lklfam", (lkl_s64)((rem << 32) / 1000000000ull), 0, 0);
    }
}

static void
famine_report(void)
{
    u32 i;

    for (i = 0; i < FAM_SITES; i++)
        if (fam_site[i].key != 0) {
            (void)host_log_printf("core: famine gate site=%lx token=%u ctl=%u n=%u\n", fam_site[i].key >> 3, (unsigned)(fam_site[i].key >> 2 & 1), (unsigned)(fam_site[i].key >> 1 & 1), fam_site[i].n);
            fam_site[i].key = 0;
            fam_site[i].n = 0;
        }
}
#endif

/* The host pool that runs out bounds the dirty data the guest and the core hold (host op host_dirty_cap, called by the guest's balance_dirty_pages and by the disk trim).  Every dirty byte
 * written to a disk file sits in Sony's buffer cache until BFS writes it, and a console with no free pages sleeps every host call of the core in vm_wait (docs/PS5_DISK_STALL.md).  On the PS5
 * that pool is VM domain 0 (the other domains' free pages cannot serve it).  While it has pages above its reserve — the line the host's own allocator draws: a normal allocation fails, and
 * sleeps, at or below it — the limit is the caller's own; with none, an eighth of it (1 MiB at least).  No threshold of our own: the logged counts have to show first how the pool moves
 * before a famine.  A host that cannot tell (FreeBSD tier) changes nothing. */
unsigned long long host_op_time(void);

#define PRESS_MIN_BYTES (1ul << 20)
#define PRESS_REFRESH_NS 100000000ull
#define PRESS_NO_LOW 0x7fffffffffffffffll
/* d0: the last read (free, cached, reserve, system-class threshold; 16 KiB pages); lo: the lowest headroom read since the last stats line */
static struct { u64 at; u32 d0[4]; u32 known; long long lo; u64 tight; } press = { .lo = PRESS_NO_LOW };

#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
extern int lkl_target_host_d0(unsigned int v[4]);
#endif

#ifdef LKL_HOST_TEST
u32 host_test_d0[4];                                    /* host tests: the counters the host reports ... */
u32 host_test_d0_known;                                 /* ... 0 = it cannot tell */
void host_test_press_flush(void) { __atomic_store_n(&press.at, 0, __ATOMIC_RELAXED); }
#endif

static int
press_read_d0(u32 d0[4])
{
#ifdef LKL_HOST_TEST
    for (unsigned i = 0; i < 4; i++)
        d0[i] = host_test_d0[i];
    return host_test_d0_known != 0;
#else
#if LKL_CORE_TEST
    /* host_d0_short=1: the pool has nothing above its reserve; host_d0_stall_short=1: the same, inside the stall model's windows */
    if (lkl_core_user_option(host_test_stall_remaining_ns(1) != 0 ? "host_d0_stall_short" : "host_d0_short", 0) != 0) {
        d0[0] = d0[1] = d0[2] = d0[3] = 0;
        return 1;
    }
#endif
#if defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
    return lkl_target_host_d0(d0);
#else
    (void)d0;
    return 0;
#endif
#endif
}

/* Read the counters and keep them, and the lowest headroom they showed, for the limit and the stats line. */
static void
press_refresh(void)
{
    u32 d0[4], i;
    long long headroom;

    if (!press_read_d0(d0)) {
        __atomic_store_n(&press.known, 0, __ATOMIC_RELAXED);
        return;
    }
    headroom = (long long)d0[0] + d0[1] - d0[2];
    for (i = 0; i < 4; i++)
        __atomic_store_n(&press.d0[i], d0[i], __ATOMIC_RELAXED);
    __atomic_store_n(&press.known, 1, __ATOMIC_RELAXED);
    if (headroom < __atomic_load_n(&press.lo, __ATOMIC_RELAXED))
        __atomic_store_n(&press.lo, headroom, __ATOMIC_RELAXED);
}

unsigned long
host_op_dirty_cap(unsigned long bytes)
{
    u64 now = host_op_time();
    u64 at = __atomic_load_n(&press.at, __ATOMIC_RELAXED);
    unsigned long cap;

    if (at == 0 || now - at >= PRESS_REFRESH_NS) {
        __atomic_store_n(&press.at, now | 1u, __ATOMIC_RELAXED);
        press_refresh();
    }
    if (!__atomic_load_n(&press.known, __ATOMIC_RELAXED) ||
        (long long)__atomic_load_n(&press.d0[0], __ATOMIC_RELAXED) + __atomic_load_n(&press.d0[1], __ATOMIC_RELAXED) > __atomic_load_n(&press.d0[2], __ATOMIC_RELAXED))
        return bytes;
    cap = bytes / 8;
    if (cap < PRESS_MIN_BYTES)
        cap = bytes < PRESS_MIN_BYTES ? bytes : PRESS_MIN_BYTES;
    if (cap < bytes)
        (void)__atomic_fetch_add(&press.tight, 1, __ATOMIC_RELAXED);
    return cap;
}

/* The trail line's part: the pool read now, the lowest headroom since the last line and how many limits were tightened.  0 = the host cannot tell. */
int
host_pressure_stats(u32 d0[4], long long *lo, u64 *tight)
{
    u32 i;

    press_refresh();
    for (i = 0; i < 4; i++)
        d0[i] = __atomic_load_n(&press.d0[i], __ATOMIC_RELAXED);
    *lo = __atomic_exchange_n(&press.lo, PRESS_NO_LOW, __ATOMIC_RELAXED);
    *tight = __atomic_load_n(&press.tight, __ATOMIC_RELAXED);
    return __atomic_load_n(&press.known, __ATOMIC_RELAXED) != 0;
}

/* Zeroed kernel memory that is never freed and no teardown reclaims: for buffers the host kernel may still write after the core is gone
 * (ps5_bthid.c).  Outside the leak audit for that reason. */
void *
lkl_host_alloc_forever(unsigned long size)
{
    return host_ki == NULL ? NULL : HK(malloc)(size, HK(m_lkl), HOST_M_WAITOK | HOST_M_ZERO);
}

/* Never fails, like M_WAITOK, but does not sleep in the page allocator: that sleep ends only when the console's free pages pass the pagedaemon's target
 * (899), long after an allocation would succeed again (206).  M_NOWAIT and a pause of 1 ms, growing to 10, instead. */
static void *
host_malloc_retry(unsigned long size, int flags)
{
    lkl_u64 pause = 1000000ull;
    void *p;

    while ((p = HK(malloc)(size, HK(m_lkl), HOST_M_NOWAIT | flags)) == NULL) {
        (void)HK(pause_sbt)("lklalc", (lkl_s64)((pause << 32) / 1000000000ull), 0, 0);
        if (pause < 10000000ull)
            pause *= 2;
    }
    return p;
}

void *
host_kmalloc_at(unsigned long size, int zero, u32 kind, void *caller)
{
    struct audit_rec *tab;
    void *p;

    if (host_ki == NULL)
        return NULL;
#if LKL_CORE_TEST
    host_test_famine_wait(caller, size);  /* a stuck disk starves the host of pages: M_WAITOK sleeps until it recovers */
#endif
    p = host_malloc_retry(size, zero ? HOST_M_ZERO : 0);
    tab = __atomic_load_n(&audit_tab, __ATOMIC_RELAXED);
    if (p != NULL && tab != NULL)
        audit_add(tab, p, size, kind, __builtin_return_address(0), caller);
    return p;
}

void
host_kfree(void *p)
{
    struct audit_rec *tab;

    if (p != NULL && host_ki != NULL) {
        tab = __atomic_load_n(&audit_tab, __ATOMIC_RELAXED);
        if (tab != NULL)
            audit_del(tab, p);
        HK(free)(p, HK(m_lkl));
    }
}

static int
imports_ok(const struct lkl_kimports *ki)
{
    return ki->m_lkl && ki->malloc && ki->free && ki->_sleep && ki->wakeup && ki->wakeup_one &&
           ki->pause_sbt && ki->mtx_init && ki->mtx_destroy_ && ki->mtx_lock_flags_ &&
           ki->mtx_unlock_flags_ && ki->kproc_kthread_add && ki->kthread_exit &&
           ki->callout_init && ki->callout_reset_sbt_on && ki->callout_stop_safe &&
           ki->nanotime && ki->nanouptime && ki->page_block_alloc && ki->page_block_free && ki->PHYS_TO_VM_PAGE &&
           ki->kva_alloc && ki->kva_free && ki->pmap_qenter && ki->pmap_qremove;
}

/* A failed init whose launched thread had not even started (LKL_EBUSY from host_thread_init) leaves the host layer (wait buckets, imports, allocator audit) pinned:
 * that thread still has to run its exit path through them.  The next init or fini releases it once the thread count has drained (0), else LKL_EBUSY. */
static u32 host_pinned;

static int
host_unpin(void)
{
    if (!host_pinned)
        return 0;
    if (host_nkthread() != 0)
        return LKL_EBUSY;
    host_pinned = 0;
    host_obj_reclaim();
    host_wait_fini();
    host_alloc_audit_report();
    host_ki = NULL;
    host_kabi = NULL;
    return 0;
}

/* Native threads a FAILED init still has outstanding while it keeps the host layer pinned (host_up is 0 then, so lkl_host_stats must not be used): lifecycle accounting adds
 * them so HALT/RESET/unload cannot proceed - and RESET cannot restore the host layer's data - under a thread that has not run yet.  0 whenever nothing is pinned. */
lkl_u32
lkl_host_pinned_threads(void)
{
    return host_pinned ? host_nkthread() : 0;
}

int
lkl_host_init(const struct lkl_kimports *ki, const struct lkl_kabi *kabi,
              const struct lkl_host_cfg *cfg)
{
    int err;

    if (ki == NULL || kabi == NULL)
        return LKL_EINVAL;
    if (host_up)
        return LKL_EALREADY;
    err = host_unpin();
    if (err != 0)
        return err;
    if (!imports_ok(ki))
        return LKL_ENOSYS;
    if (kabi->sizeof_mtx == 0 || kabi->sizeof_callout == 0 ||
        kabi->thread_td_kstack == LKL_KABI_ABSENT ||
        kabi->thread_td_kstack_pages == LKL_KABI_ABSENT ||
        kabi->thread_td_tid == LKL_KABI_ABSENT ||
        kabi->vm_page_phys_addr == LKL_KABI_ABSENT || kabi->mtx_mtx_lock == LKL_KABI_ABSENT)
        return LKL_EINVAL;
#ifdef LKL_SMP
    if (kabi->pcpu_pc_curthread == LKL_KABI_ABSENT ||
        kabi->thread_td_emuldata == LKL_KABI_ABSENT)
        return LKL_EINVAL;
    if (kabi->target_major == 11 && !(kabi->target_flags & LKL_KABI_T_PS5) &&
        !ki->reserved[LKL_KIMPORTS_LEGACY_EMULDATA_EXIT])
        return LKL_ENOTSUP;
#endif
    if (cfg != NULL && cfg->one_cpu_plus1 != 0) {
        if (ki->cpuset_setthread == NULL)
            return LKL_ENOTSUP;                             /* an older loader, the PS5: no such import */
        if (ki->mp_ncpus == NULL || cfg->one_cpu_plus1 - 1 >= (u32)*ki->mp_ncpus)
            return LKL_EINVAL;                              /* not a CPU of this machine */
    }
    host_ki = ki;
    host_kabi = kabi;
    /* The loader's reserved slot is optional; older loaders cannot mirror
     * guest priorities.  The native thunk resolves the cached tid/pid. */
    if (ki->reserved[0] != 0) {
        lkl_host_pri_apply = (unsigned int (*)(void *, lkl_u32, lkl_s32, struct lkl_host_priority *))(unsigned long)ki->reserved[0];
        lkl_host_pri_remote = 1;        /* the FreeBSD thunk resolves any endpoint's td with tdfind and pins it */
    }
    host_cfg.kthread_pages = cfg != NULL ? cfg->kthread_pages : 0;
    host_cfg.flags = cfg != NULL ? cfg->flags : 0;
    host_cfg.task_stack_pages = cfg != NULL ? cfg->task_stack_pages : 0;
    host_cfg.one_cpu_plus1 = cfg != NULL ? cfg->one_cpu_plus1 : 0;
#ifndef LKL_HOST_TEST
    host_pc_curthread_off = kabi->pcpu_pc_curthread;
#endif
    host_stack_hw_reset();
    (void)host_alloc_audit_init();
    err = host_wait_init();
    if (err != 0)
        goto out;
    err = host_obj_init();
    if (err != 0)
        goto out_wait;
    host_dead_init();
    err = host_irq_init();
    if (err != 0)
        goto out_wait;
    err = host_stack_init();
    if (err != 0)
        goto out_wait;
    err = host_thread_init();
    if (err != 0) {
        host_stack_fini();
        if (err == LKL_EBUSY) {
            host_pinned = 1;                    /* the launched anchor has not run yet: keep the layer it will exit through */
            return err;
        }
        goto out_wait;
    }
    host_up = 1;
    return 0;
out_wait:
    host_obj_reclaim();
    host_wait_fini();
out:
    host_alloc_audit_report();
    host_ki = NULL;
    host_kabi = NULL;
    return err;
}

int
lkl_host_fini(void)
{
    int err;

    if (!host_up)
        return host_unpin();
    if (lkl_ram_present() || host_stack_live() != 0)
        return LKL_EBUSY;
    err = host_thread_fini();
    if (err != 0)
        return err;
    host_stack_fini();
    host_obj_reclaim();                 /* objects LKL abandoned (DEAD): free what is still registered */
    host_irq_fini();
    host_dead_fini();
    host_rec_free_all();
    host_wait_fini();
    lkl_host_dead_clear();
    host_alloc_audit_report();          /* test blobs: one "core: LEAK" log line per M_LKL allocation still outstanding */
    host_up = 0;
    lkl_host_pri_hook = NULL;           /* a target re-installs its policy at the next INIT */
    lkl_host_pri_apply = NULL;
    lkl_host_pri_remote = 0;
    lkl_host_cpu_hook = NULL;
    lkl_core_host_ops.sleep_pri = NULL;
    lkl_host_born_hook = NULL;
    lkl_host_td_sched_read = NULL;
    lkl_host_rq_cpu_read = NULL;
    lkl_host_ram_exports_live = NULL;
    host_ki = NULL;
    host_kabi = NULL;
    return 0;
}

lkl_u32
lkl_host_alloc_leaks(void)
{
    return audit_leaks_last;
}

void
lkl_host_stats(struct lkl_host_stats *out)
{
    out->nkthread = host_nkthread();
    out->ncallout = host_ncallout();
    out->nparked = host_nparked();
    out->nwaiters = host_nwaiters();
    out->ram_wired_bytes = (lkl_u64)lkl_ram_nframes * 4096ull;
    out->log_dropped = host_log_dropped();
    out->ntask_stack = host_stack_live();
    out->nobject = host_obj_live();
    out->reclaimed = host_obj_reclaimed_last();
}
