/*
 * host_thread.c - lkl_host_operations.thread_* and kproc "lkl".
 *
 * Plan 2.3: Linux kernel threads (and the external-task bring-up threads) are
 * FreeBSD kthreads created with kproc_kthread_add() into the one kproc "lkl",
 * with large kernel stacks (cfg.kthread_pages).  thread_self() is the thread
 * pointer (curthread), so it equals the handle thread_create() returns.
 *
 * Handle / join.  A joinable thread that finished fn lingers (asleep, with its
 * struct thread still valid) until thread_join() or thread_detach(); that
 * keeps the handle (== td address) unique for as long as it can be joined,
 * like a pthread zombie.  thread_create() returns only after the new thread
 * published its record, so join/detach/self-detach never race thread start.
 *
 * Every kthread runs fn inside an entry frame: lkl_bug()/DEAD and the
 * thread_exit op unwind to the trampoline, which runs tls destructors (not
 * after DEAD), lingers if joinable, releases the record and kthread_exit()s.
 *
 * kproc lifetime.  The first thread created (the anchor "lkl-irq", made by
 * lkl_host_init) creates the kproc; it is also the last to go (fini joins it
 * after everything else is gone), so the kproc exists exactly while the host
 * is initialized.  Native unload must wait for the kproc itself to vanish:
 * the anchor's final instruction sequence (decrement, kthread_exit call) runs
 * in blob text.
 */
#include "host_internal.h"
#include "lkl_mw.h"
#include "host_life.h"
#include "host_ops_decl.h"

#define LAUNCH_CANCELLED 3u
#ifdef LKL_HOST_TEST
void (*host_test_join_hook)(u32 *flags);
static void host_test_join_race(struct host_rec *r) { if (host_test_join_hook != NULL) host_test_join_hook(&r->flags); }
u32 host_test_create_bound_ms = 60000;      /* tests/core_host_ops_host.c shortens the creator's wait for a late thread */
#define CREATE_BOUND_MS host_test_create_bound_ms
#else
#define CREATE_BOUND_MS 60000u
#endif

struct host_launch {
    void (*fn)(void *);
    void *arg;
    const char *name;
    u32 started;                /* 0 pending, 1 ok, 2 failed, LAUNCH_CANCELLED creator gave up (thread must exit without running fn) */
    u32 refs;                   /* creator + the new thread; whoever drops the last one frees (the creator may give up on DEAD
                                 * while the thread has not run yet: it must not free, and must not leak either) */
    struct lkl_task_stack *stack;   /* what the new thread runs fn on (NULL: its native stack); the thread owns it */
};

static void
launch_put(struct host_launch *l)
{
    if (H_SUB(&l->refs, 1) == 1)
        host_kfree(l);
}

struct body_arg {
    void (*fn)(void *);
    void *arg;
    struct lkl_task_stack *stack;   /* NULL: the native stack */
};

static void *g_kproc;
static void *g_anchor_td;
static unsigned long g_anchor_tid;
static u32 g_nkthread;
static u64 g_thr_created, g_thr_exited, g_thr_failed, g_thr_retries;    /* HL1 (host_life.h): cumulative, never reset */
static unsigned long g_hw_max;          /* deepest stack use of exited kthreads */

/*
 * Leavers (LKL_TARGET_TRACK_LEAVERS; the PS5 finalizer).  A kthread's last instructions in blob text are "decrement g_nkthread, call kthread_exit": after the
 * decrement the host layer may be torn down and nothing else says the thread is gone from our code.  Where the image is overwritten right after the
 * finalizer returns (PS5 re-init) that window must be closed explicitly: each kthread publishes (td, tid) in this ring BEFORE its final decrement, and
 * lkl_host_leavers_gone() waits until every published thread is off the CPUs for good (td_state TDS_INACTIVE = 0, which thread_exit sets right before
 * cpu_throw) or its struct thread was recycled for another thread (td_tid changed; struct thread is UMA NOFREE, so the reads are always mapped).  The ring keeps the
 * last LEAVE_RING leavers of the host layer's life: a thread that left before that many others has had them all to finish three instructions.  The imports and
 * offsets the wait needs are copied here at host init, because the host layer (host_ki/host_kabi) is gone by the time the finalizer looks.
 */
#ifndef LKL_HOST_TRACK_LEAVERS
#define LKL_HOST_TRACK_LEAVERS LKL_TARGET_TRACK_LEAVERS     /* tests/core_host_ops_host.c forces 1 to exercise the ring on the FreeBSD target */
#endif
#define LEAVE_RING 256u
struct leaver {
    u64 td;
    u32 tid;
    u32 pad;
};
static struct leaver g_leave[LEAVE_RING];
static u32 g_nleave;
static int (*g_leave_pause)(const char *, lki_sbt, lki_sbt, int);
static unsigned g_leave_off_tid, g_leave_off_state, g_leave_off_name;
static struct lkl_host_leaver g_stuck;       /* a thread the last refused wait was still waiting for */

static void
leave_note(void)
{
    char *td;
    u32 slot;

    H_ADD(&g_thr_exited, 1);            /* every kthread exit path calls this just before its LAST decrement of g_nkthread */

    if (!LKL_HOST_TRACK_LEAVERS)
        return;
    td = (char *)host_curthread();
    slot = H_ADD(&g_nleave, 1) % LEAVE_RING;
    H_STORE(&g_leave[slot].tid, (u32)*(volatile int *)(td + g_leave_off_tid));
    H_STORE(&g_leave[slot].td, (u64)(unsigned long)td);
}

static void
leave_reset(void)
{
    u32 i;

    if (!LKL_HOST_TRACK_LEAVERS)
        return;
    for (i = 0; i < LEAVE_RING; i++)
        H_STORE(&g_leave[i].td, 0);
    H_STORE(&g_nleave, 0);
    g_leave_pause = host_ki->pause_sbt;
    g_leave_off_tid = (unsigned)host_kabi->thread_td_tid;
    g_leave_off_state = (unsigned)host_kabi->thread_td_state;
    g_leave_off_name = (unsigned)host_kabi->thread_td_name;
}

const struct lkl_host_leaver *
lkl_host_leaver_stuck(void)
{
    return &g_stuck;
}

int
lkl_host_leavers_gone(lkl_u32 timeout_ms)
{
    lkl_u32 waited = 0;

    if (!LKL_HOST_TRACK_LEAVERS || g_leave_pause == NULL)
        return 0;
    for (;;) {
        u32 i, alive = 0;
        char *stuck = NULL;

        for (i = 0; i < LEAVE_RING; i++) {
            char *td = (char *)(unsigned long)H_LOAD(&g_leave[i].td);

            if (td == NULL)
                continue;
            if (H_LOAD((volatile u32 *)(td + g_leave_off_tid)) != H_LOAD(&g_leave[i].tid))
                continue;                       /* the struct thread now belongs to another thread */
            if (H_LOAD((volatile u32 *)(td + g_leave_off_state)) != 0) {
                alive++;                        /* not TDS_INACTIVE: still on a CPU or runnable */
                stuck = td;
            }
        }
        if (alive == 0)
            return 0;
        if (waited >= timeout_ms) {             /* say which: the struct thread stays mapped, its name with it */
            g_stuck.tid = H_LOAD((volatile u32 *)(stuck + g_leave_off_tid));
            g_stuck.state = H_LOAD((volatile u32 *)(stuck + g_leave_off_state));
            g_stuck.alive = alive;
            for (i = 0; i + 1u < sizeof(g_stuck.name) && g_leave_off_name != (unsigned)LKL_KABI_ABSENT; i++)
                if ((g_stuck.name[i] = ((volatile char *)stuck)[g_leave_off_name + i]) == 0)
                    break;
            g_stuck.name[i] = 0;
            return LKL_EBUSY;
        }
        (void)g_leave_pause("lklleave", 4294967ll /* 1 ms */, 0, 0);
        waited++;
    }
}

void
host_stack_hw_reset(void)
{
    H_STORE(&g_hw_max, 0);
}

/* The native stack of a thread that runs its work on it. */
static u32
full_pages(void)
{
    return host_cfg.kthread_pages ? host_cfg.kthread_pages : LKL_HOST_KTHREAD_PAGES;
}

static unsigned long
stack_total(void)
{
    return (unsigned long)full_pages() * LKL_HOST_KSTACK_UNIT;
}

/*
 * Paint the not-yet-used part of this kthread's kernel stack.
 *
 * The thread is running while it paints, so an interrupt can push its trap
 * frame and run its handler BELOW our rsp while the (many microseconds long)
 * fill is still going: the fill must never reach that region.  Keep
 * PAINT_MARGIN between the fill and the current frame; that top slice stays
 * unpainted and counts as "used" in the watermark (a constant floor).  The
 * margin is EMPIRICAL, not a proof that it exceeds every interrupt handler's
 * stack depth: painting up to sp-512 corrupted the interrupted handler's own
 * stack (kernel panic in __mtx_unlock_sleep on the first interrupt that landed
 * in the fill); with 8 KiB no failure was seen in 20 x 871-check native runs.
 * Residual risk: an ISR path deeper than the margin during the fill.  Painting
 * is a test/measurement knob (LKL_HOST_CFG_STACK_PAINT), off by default.
 */
#define PAINT_MARGIN 8192ul

static void
stack_paint_self(struct host_rec *r)
{
    char *td = host_curthread();
    unsigned long base = *(u64 *)(td + host_kabi->thread_td_kstack);
    int pages = *(int *)(td + host_kabi->thread_td_kstack_pages);
    unsigned long sp = (unsigned long)__builtin_frame_address(0);
    unsigned long total = (unsigned long)pages * LKL_HOST_KSTACK_UNIT;

    if (base == 0 || pages <= 0 || sp <= base || sp >= base + total)
        return;
    if (sp <= base + PAINT_MARGIN)
        return;
    sp -= PAINT_MARGIN;
    lkl_host_stack_paint((void *)base, sp - base);
    r->paint_base = base;
    r->paint_size = total;
}

static unsigned long
stack_used(const struct host_rec *r)
{
    if (r->paint_size == 0)
        return 0;
    return r->paint_size - lkl_host_stack_untouched((const void *)r->paint_base, r->paint_size);
}

static void
hw_note(unsigned long used)
{
    unsigned long cur = H_LOAD(&g_hw_max);

    while (used > cur)
        if (__atomic_compare_exchange_n(&g_hw_max, &cur, used, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            break;
}

static void
hw_scan(struct host_rec *r, void *unused)
{
    (void)unused;
    if ((H_LOAD(&r->flags) & HOST_REC_KTHREAD) && H_LOAD(&r->td) != NULL)
        hw_note(stack_used(r));
}

unsigned long
lkl_host_stack_high_water(unsigned long *stack_bytes)
{
    if (stack_bytes != NULL)
        *stack_bytes = stack_total();
    host_rec_for_each(hw_scan, NULL);
    return H_LOAD(&g_hw_max);
}

u32
host_nkthread(void)
{
    return H_LOAD(&g_nkthread);
}

void
host_thread_life(lkl_u64 *created, lkl_u64 *exited, lkl_u64 *failed, lkl_u64 *retries)
{
    *exited = H_LOAD(&g_thr_exited);            /* exited first: a racing create then shows live >= 0 */
    *created = H_LOAD(&g_thr_created);
    *failed = H_LOAD(&g_thr_failed);
    *retries = H_LOAD(&g_thr_retries);
}

void *
lkl_host_curthread(void)
{
    return host_cold() ? NULL : host_curthread();
}

void *
lkl_host_kproc(void)
{
    return g_kproc;
}

void *
lkl_host_anchor_td(void)
{
    return g_anchor_td;
}


void *
lkl_host_thread_pin(void *td)
{
    u32 tid;
    void *locked;

    if (!td || !host_kabi || !host_ki || !HK(tdfind))
        return NULL;
    tid = host_rec_tid_for_td(td);
    if (!tid || !(locked = HK(tdfind)((int)tid, -1)))
        return NULL;
    if (locked == td && *(u32 *)((char *)locked + host_kabi->thread_td_tid) == tid)
        return *(void **)((char *)locked + host_kabi->thread_td_proc);
    lkl_host_thread_unpin(*(void **)((char *)locked + host_kabi->thread_td_proc));
    return NULL;
}

void
lkl_host_thread_unpin(void *proc)
{
    void *lock = (char *)proc + host_kabi->proc_p_mtx + host_kabi->mtx_mtx_lock;
    HK(mtx_unlock_flags_)(lock, 0, "lkl-prof", 0);
}

int
lkl_host_thread_runstate(void *td)
{
    void *proc = lkl_host_thread_pin(td);
    int state;

    if (!proc)
        return -1;
    state = (int)H_LOAD((volatile u32 *)((char *)td + host_kabi->thread_td_state));
    lkl_host_thread_unpin(proc);
    return state;
}

int
lkl_host_thread_wait(void *td, struct lkl_host_td_wait *o)
{
    struct host_rec *r;
    u64 t;

    o->chan = o->obj = o->armed_tsc = 0;
    o->kind = o->flags = 0;
    if (host_cold() || td == NULL || (r = host_rec_find(td)) == NULL)
        return -1;
    o->chan = (lkl_u64)(unsigned long)H_LOAD(&r->waiting);
    o->flags = H_LOAD(&r->flags);
    t = H_LOAD(&r->wd_tsc);                 /* published last by the sleeper: kind and object belong to it only while the stamp holds */
    if (t != 0) {
        o->kind = H_LOAD(&r->wd_kind);
        o->obj = (lkl_u64)(unsigned long)H_LOAD(&r->wd_obj);
        if (H_LOAD(&r->wd_tsc) == t)
            o->armed_tsc = t;
        else
            o->kind = 0;
    }
    return 0;
}


/* One thread's scheduler fields, the caller holds its proc lock (lkl_host_thread_pin).  A field the kabi does not have stays LKL_TD_PROBE_NONE / -1. */
static void
td_probe_read(void *td, struct lkl_host_td_probe *o)
{
    const char *nm = host_kabi->thread_td_name != LKL_KABI_ABSENT ? (const char *)td + host_kabi->thread_td_name : NULL;
    unsigned i;

    o->state = (int)H_LOAD((volatile u32 *)((char *)td + host_kabi->thread_td_state));
    o->oncpu = host_kabi->thread_td_oncpu != LKL_KABI_ABSENT ? (int)H_LOAD((volatile u32 *)((char *)td + host_kabi->thread_td_oncpu)) : -1;
    o->tid = (int)H_LOAD((volatile u32 *)((char *)td + host_kabi->thread_td_tid));
    o->sel = o->pri = o->base = o->cls = o->user = LKL_TD_PROBE_NONE;
    for (i = 0; i < sizeof(o->name) - 1 && nm != NULL && nm[i] != 0; i++)
        o->name[i] = nm[i] >= 32 && nm[i] < 127 ? nm[i] : '?';
    o->name[i] = 0;
#if LKL_TARGET_TD_SCHED_PROBE
    o->pri = *(const volatile u16 *)((const char *)td + LKL_TARGET_TD_PRI_OFF);
    o->base = *(const volatile u16 *)((const char *)td + LKL_TARGET_TD_BASE_OFF);
    o->cls = *(const volatile u16 *)((const char *)td + LKL_TARGET_TD_CLASS_OFF);
    o->user = *(const volatile u16 *)((const char *)td + LKL_TARGET_TD_USER_OFF);
    o->sel = *(const volatile u8 *)((const char *)td + LKL_TARGET_TD_SELCPU_OFF);
#endif
}

int
lkl_host_thread_probe(void *td, struct lkl_host_td_probe *o)
{
    void *proc = lkl_host_thread_pin(td);

    if (!proc)
        return -1;
    td_probe_read(td, o);
    lkl_host_thread_unpin(proc);
    return 0;
}

struct running_arg {
    struct lkl_host_td_probe *out;
    unsigned max, n;
};

static void
running_one(void *td, const char *name, int kthread, void *arg)
{
    struct running_arg *a = arg;
    struct lkl_host_td_probe p;

    (void)name;
    (void)kthread;
    td_probe_read(td, &p);                      /* the iterator already holds this thread's proc lock */
    if (p.state != (int)LKL_TARGET_TDS_RUNNING)
        return;
    if (a->n < a->max)
        a->out[a->n] = p;
    a->n++;
}

unsigned
lkl_host_threads_running(struct lkl_host_td_probe *out, unsigned max)
{
    struct running_arg a;

    a.out = out;
    a.max = max;
    a.n = 0;
    lkl_host_threads_each(running_one, &a);
    return a.n;
}

static void *
stack_top(const struct lkl_task_stack *s)
{
    return (void *)(s->base + s->size);
}

static int
run_on_stack(void *p)
{
    struct body_arg *b = p;

    b->fn(b->arg);
    return 0;
}

static void
run_body(void *p)
{
    struct body_arg *b = p;

    if (b->stack != NULL)
        (void)lkl_call_on_stack(stack_top(b->stack), run_on_stack, b);
    else
        b->fn(b->arg);
}

/* The calling thread owns `s`: thread_stack() and the unwinder see it from here on, and kthread_main gives it back when the thread is done. */
static void
stack_own(struct host_rec *r, struct lkl_task_stack *s)
{
    r->task_stack = s;
    r->home_base = r->stack_base = s->base;
    r->home_size = r->stack_size = s->size;
}

/* LKL_BOOT_F_ONE_HOST_CPU: restrict the calling kthread to the one host CPU of this BOOT.  kthread_add() gave it the kernel cpuset (every CPU) - a mask set on the
 * kproc later would not reach threads created after it - so every LKL kthread asks for it itself, first thing it runs.  The mask is a 256-byte buffer, zero but one bit:
 * the kernel reads its own sizeof(cpuset_t) (<= 256 bytes on 11.4 and 14.4).  Returns 0 or the FreeBSD errno. */
static int
pin_self(void)
{
    u64 mask[32];
    unsigned cpu = host_cfg.one_cpu_plus1 - 1;
    unsigned i;
    char *td;

    for (i = 0; i < 32; i++)
        mask[i] = 0;
    mask[cpu / 64] = 1ull << (cpu % 64);
    td = host_curthread();
    return host_ki->cpuset_setthread(*(int *)(td + host_kabi->thread_td_tid), mask);
}

static int
tls_exit_on_stack(void *r)
{
    host_tls_thread_exit(r);
    return 0;
}

static void
kthread_main(void *larg)
{
    struct host_launch *l = larg;
    struct lkl_task_stack *stack = l->stack;
    struct body_arg body = { l->fn, l->arg, stack };
    struct lkl_host_entry e;
    struct host_rec *r;
    /* Fetched now: after the final g_nkthread decrement fini may tear the
     * import pointer down, and the exit call is all that is left to run. */
    void (*kexit)(void) = HK(kthread_exit);
    int rc;
    u32 f;

    /* g_nkthread was raised by the creator (host_thread_create_named) and is dropped here on EVERY exit path, LAST: the creator that sees this thread fail
     * (started 2) or gives up (cancelled) may roll the host layer back at once (host_wait_fini, the audit table, host_ki / host_kabi); host_thread_init
     * waits for the count first - the failing thread is still inside host_wake_all / launch_put after it published the failure (TSAN: a one_cpu init
     * failure raced the anchor with the rollback). */
    r = host_rec_self();
    if (r == NULL) {
        H_STORE(&l->started, 2);
        host_wake_all(&l->started);
        launch_put(l);
        if (stack != NULL)
            host_stack_kthread_give(stack);
        leave_note();
        H_SUB(&g_nkthread, 1);          /* LAST */
        kexit();
        return;
    }
    host_current_audit(r->td, &r->current, "kthread-create", 1);
    if (host_cfg.one_cpu_plus1 != 0 && pin_self() != 0) {      /* confinement was asked for and cannot be had: the thread must not run unconfined */
        host_rec_release(r);
        H_STORE(&l->started, 2);
        host_wake_all(&l->started);
        launch_put(l);
        if (stack != NULL)
            host_stack_kthread_give(stack);
        leave_note();
        H_SUB(&g_nkthread, 1);          /* LAST */
        kexit();
        return;
    }
    H_STORE(&r->fn, l->fn);
    H_STORE(&r->name, l->name);
    H_STORE(&r->flags, HOST_REC_KTHREAD);
#ifdef LKL_SMP
    *host_td_emuldata(r->td) = &r->current;
    host_current_shadow_set(r, &r->current);
#endif
    if (lkl_host_cpu_hook != NULL)
        (void)lkl_host_cpu_hook(LKL_CPU_ROLE_KTHREAD, host_curthread(), l->name);     /* PS5 BOOT affinity: the thread's own CPU set, soft */
    if (lkl_host_pri_hook != NULL)
        lkl_host_pri_hook(host_curthread(), LKL_PRI_ROLE_KTHREAD);
    if (host_cfg.flags & LKL_HOST_CFG_STACK_PAINT)
        stack_paint_self(r);
    {
        u32 pending = 0;

        /* Cancel handshake: the creator gives up after its bound (started 0 -> LAUNCH_CANCELLED) and reports failure; a thread that only
         * now gets to run must then leave WITHOUT running fn (the creator freed what fn would use). */
        if (!h_cas32(&l->started, &pending, 1)) {
#ifdef LKL_SMP
            host_current_audit(r->td, &r->current, "kthread-cancel", 0);
            *host_td_emuldata(r->td) = NULL;
#endif
            host_rec_release(r);
            host_wake_all(&r->flags);
            launch_put(l);
            if (stack != NULL)
                host_stack_kthread_give(stack);
            leave_note();
            H_SUB(&g_nkthread, 1);      /* LAST: fini may tear the host layer down the moment the count drops (the wait buckets, the allocator) */
            kexit();
            return;
        }
    }
    host_wake_all(&l->started);         /* the thread is done with l: its reference goes, the creator's may be the last */
    launch_put(l);

    host_current_audit(r->td, &r->current, "kthread-bind", 0);
    if (stack != NULL)
        stack_own(r, stack);
    rc = lkl_host_entry_run(&e, run_body, &body);
    host_current_audit(r->td, &r->current, "kthread-return", 0);
    stack = r->task_stack;              /* the launch's, or what a spare was given (spare_main) */
    if (rc != LKL_HOST_ENTRY_DEAD) {
        if (stack != NULL)
            (void)lkl_call_on_stack(stack_top(stack), tls_exit_on_stack, r);     /* destructors may run Linux code */
        else
            host_tls_thread_exit(r);
    }
    r->home_base = r->stack_base = 0;
    r->home_size = r->stack_size = 0;
    r->task_stack = NULL;
    if (stack != NULL)
        host_stack_kthread_give(stack);     /* back on the native stack for good */

    if (rc != LKL_HOST_ENTRY_DEAD) {
        H_OR(&r->flags, HOST_REC_DONE);
        host_wake_all(&r->flags);
        for (;;) {
            f = H_LOAD(&r->flags);
            if (f & (HOST_REC_JOINED | HOST_REC_DETACHED))
                break;
            if (host_wait_ne(&r->flags, f))
                break;                  /* DEAD: nobody will join */
        }
    }
    hw_note(stack_used(r));
#ifdef LKL_SMP
    host_current_audit(r->td, &r->current, "kthread-exit", 0);
    *host_td_emuldata(r->td) = NULL;     /* no more Linux or current reads before native exit */
#endif
    host_rec_release(r);
    host_wake_all(&r->flags);           /* a joiner waiting for this (DEAD-unwound) thread re-checks r->td */
    leave_note();
    H_SUB(&g_nkthread, 1);
    kexit();                            /* nothing below may touch host state */
}

/* `pages`: the native stack.  `stack`: where fn runs instead (NULL: there); taken from the caller (host_stack_kthread_take), given back here or by the thread, whatever happens. */
static unsigned long
host_thread_create_named_budget(void (*fn)(void *), void *arg,
                                const char *name, u32 budget_ms, u32 pages, struct lkl_task_stack *stack)
{
    struct host_launch *l;
    void *td = NULL;
    unsigned long tid;
    u64 deadline = budget_ms ? host_op_time() + (u64)budget_ms * 1000000ull : 0;
    int err, tries;

    l = host_kmalloc(sizeof(*l), 1);
    if (l == NULL) {
        if (stack != NULL)
            host_stack_kthread_give(stack);
        return 0;
    }
    l->fn = fn;
    l->arg = arg;
    l->name = name;
    l->refs = 2;
    l->stack = stack;
    /* kthread_add() returns ENOMEM (no sleep) when the kernel stack cannot be allocated, which happens under memory
     * pressure (free pages below the reserve until the page daemon catches up).  LKL treats a failed thread_create as
     * fatal, so wait for the page daemon instead: 10 ms pauses, at most 5 s. */
    /* Counted before the thread can run (it may finish before kproc_kthread_add returns) and dropped by the thread as its LAST host action: a launch
     * whose creator gave up (cancelled, never started) stays counted until the late thread has left, so a rollback can wait for it. */
    H_ADD(&g_nkthread, 1);
    for (tries = 0;; tries++) {
#if LKL_CORE_TEST
        host_test_famine_wait(__builtin_return_address(0), 1ul << 20);        /* the kernel stack of a new kthread needs pages the stalled disk's famine has taken */
#endif
        err = HK(kproc_kthread_add)(kthread_main, l, &g_kproc, &td, 0, (int)pages, "lkl", "%s", name);
        if (err != 12 /* ENOMEM */ || tries >= 500 ||
            (deadline && host_op_time() >= deadline))
            break;
        (void)HK(pause_sbt)("lklthr", 42949673ll /* 10 ms */, 0, 0);
        H_ADD(&g_thr_retries, 1);
    }
    if (err != 0) {
        H_ADD(&g_thr_failed, 1);
        H_SUB(&g_nkthread, 1);          /* no thread was created */
        if (stack != NULL)
            host_stack_kthread_give(stack);
        host_kfree(l);                  /* nobody else holds l */
        return 0;
    }
    H_ADD(&g_thr_created, 1);
    /*
     * A newly created thread must either start or be cancelled before the
     * creator can release its arguments. The ordinary launch allows 60 s;
     * HALT uses its remaining deadline. The late cancelled starter retains
     * the launch record until it exits and never calls fn.
     */
    {
        u32 waited_ms = 0;
        struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("host.thread_start"));

        while (H_LOAD(&l->started) == 0) {
            u32 slice = 100;

            if (deadline) {
                u64 now = host_op_time();
                u64 left = now < deadline ? (deadline - now) / 1000000ull : 0;

                if (!left)
                    break;
                if (slice > left)
                    slice = (u32)left;
            } else if (waited_ms >= CREATE_BOUND_MS) {
                break;
            }
            if (lkl_mw_wait_ms_teardown(&mw, &l->started, 0, slice) != 2)
                break;
            waited_ms += slice;
        }
        if (H_LOAD(&l->started) == 0) {
            u32 pending = 0;

            if (h_cas32(&l->started, &pending, LAUNCH_CANCELLED)) {
                launch_put(l);      /* the late thread exits without running fn */
                return 0;
            }
        }
    }
    if (H_LOAD(&l->started) != 1) {
        launch_put(l);
        return 0;
    }
    tid = (unsigned long)td;
    launch_put(l);
    return tid;
}

unsigned long
host_thread_create_named(void (*fn)(void *), void *arg, const char *name)
{
    return host_thread_create_named_budget(fn, arg, name, 0, full_pages(), NULL);
}

lkl_thread_t
lkl_host_thread_create_bounded(void (*fn)(void *), void *arg, lkl_u32 timeout_ms)
{
    return (lkl_thread_t)host_thread_create_named_budget(fn, arg, "lkl-halt", timeout_ms, full_pages(), NULL);
}

static int
host_thread_join_budget(unsigned long tid, u32 budget_ms)
{
    struct host_rec *r = host_rec_find_kthread((void *)tid);
    void *td = (void *)tid;
    u32 f;
    u64 deadline = host_op_time() + (u64)budget_ms * 1000000ull;
    struct lkl_mw_w mw = LKL_MW_W_QUIET(LKL_MW_SITE("host.thread_join"));      /* flags also carry bits (PARKED...) set without a wake: only DONE / the record release wake */

    f = r != NULL ? H_LOAD(&r->flags) : 0;      /* ONE snapshot: a thread unwinding through DEAD releases its record (flags 0) at any moment, and a second read of the flags below took that for "not a kthread" (-1) instead of "gone" (0) */
    if (r == NULL || f == 0)
        /* No record: never a thread, already joined... or, under DEAD, a thread that unwound and released its record before this
         * join got here (the join of a unwound thread is a success: it has left LKL, which is all a joiner needs). */
        return lkl_host_is_dead() ? 0 : -1;
#ifdef LKL_HOST_TEST
    host_test_join_race(r);                     /* tests: the thread releases its record exactly here */
#endif
    if (!(f & HOST_REC_KTHREAD) || (f & (HOST_REC_JOINED | HOST_REC_DETACHED)))
        return -1;
    /* The join must wait for the thread to finish with LKL memory EVEN WHEN THE CORE IS DEAD: HALT flags the core DEAD before
     * teardown joins the device workers, and the caller frees the objects the worker uses (semaphores, mutexes) as soon as
     * the join returns.  A normal exit sets DONE; a thread that unwinds through DEAD releases its record instead
     * (td cleared, flags 0, joiners woken).  Records are never freed before fini, so reading them here is safe. */
    for (;;) {
        f = H_LOAD(&r->flags);
        if (f & HOST_REC_DONE)
            break;
        if (H_LOAD(&r->td) != td)
            return 0;                   /* unwound through DEAD and released its record: it is gone */
        u64 now = host_op_time();
        u64 left = now < deadline ? (deadline - now) / 1000000ull : 0;
        u32 slice = left < 100 ? (u32)left : 100;

        if (!slice)
            return -1;              /* caller must not free objects this thread uses */
        (void)lkl_mw_wait_ms_teardown(&mw, &r->flags, f, slice);
    }
    H_OR(&r->flags, HOST_REC_JOINED);
    host_wake_all(&r->flags);
    return 0;
}

int
host_thread_join_handle(unsigned long tid)
{
    return host_thread_join_budget(tid, 60000);
}

int
lkl_host_thread_join_bounded(lkl_thread_t tid, lkl_u32 timeout_ms)
{
    return host_thread_join_budget((unsigned long)tid, timeout_ms);
}

void
host_thread_exit_self(void)
{
    struct host_rec *r = host_rec_find(host_curthread());

    if (r != NULL && r->entry != NULL)
        host_unwind_to(r, LKL_HOST_ENTRY_EXIT);
    lkl_host_dead(LKL_HOST_DEAD_INTERNAL);
}

/* ---- spare kthreads and the host-object reserve --------------------------------------------------------------------------------------------------------------------------- */
/*
 * A Linux kernel thread (kthreadd's kworkers, jbd2, kswapd's helpers, io workers) becomes a host kthread through lkl_host_operations.thread_create_on, which Linux calls from copy_thread with the
 * CPU lease held.  kproc_kthread_add() allocates a kernel stack and the new thread has to be scheduled and register itself before thread_create returns, so under a host page famine (every I/O
 * thread of the core asleep in vm_wait/getblk behind a stuck BFS write, collector log pf95b: `blk hostwait` 100 % `vmwait`, `lease-long owner=kthreadd blocked_ms` 3 s to 92 s) the lease holder, and
 * with it that CPU's whole runqueue and every kernel thread creation of the guest, waited for the page daemon.  The launch is therefore done ahead of time, off the lease: a refill kthread keeps
 * HOST_SPARE_TARGET idle "lkl-task" kthreads parked in spare_main() on their small native stacks; thread_create_on hands the function and the stack Linux allocated for it to one of them (a CAS
 * and a wake, nothing that sleeps or allocates) and only falls back to the old launch when none is idle.  The handle is the spare's own thread pointer, as for any kthread, and the thread behaves
 * as one created at that moment (join, detach, exit, DEAD unwinding).
 * The same refill thread keeps the object reserve of host_obj.c (semaphores and mutexes: init_ti allocates a semaphore per task under the lease; M_WAITOK sleeps in vm_wait as well) full.
 */
#ifdef LKL_HOST_TEST
u32 host_test_spare_target;                /* host tests: spares kept (0 = no pool, so their thread counts stay exact); tests of the pool set it before init */
#define HOST_SPARE_TARGET host_test_spare_target
#elif LKL_CORE_TEST
extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt);
#define HOST_SPARE_TARGET (lkl_core_user_option("host_pool_off", 0) ? 0u : 12u)   /* test blobs only: `host_pool_off=1` is the "before" of the VM A/B (scripts/core-diskstall.py) */
#else
#define HOST_SPARE_TARGET 12u
#endif
#define SPARE_MAX 32u
#define SPARE_LOW(t) ((t) / 2u)
enum { SP_FREE = 0, SP_STARTING, SP_PARKED, SP_CLAIMED, SP_RUN, SP_STOP };
struct spare {
    u32 state;
    void (*fn)(void *);
    void *arg;
    struct lkl_task_stack *stack;       /* with fn, valid once state is RUN */
    unsigned long tid;                  /* the parked thread's handle (curthread), valid once state is PARKED */
};
static struct spare g_spare[SPARE_MAX];
static u32 g_spare_idle;                /* PARKED + STARTING: what the refill thread counts against the target */
static u32 g_spare_stop;
static u32 g_spare_kick;                /* the refill thread's wake word: bumped by every kick */
static unsigned long g_spare_refill_tid;
static u64 g_spare_hits, g_spare_misses;   /* thread_create_on answered from a spare / launched the slow way (host_thread_life) */

int
host_spare_stopping(void)
{
    return H_LOAD(&g_spare_stop) != 0 || host_is_dead();
}

void
host_spare_stats(u64 *hits, u64 *misses)
{
    *hits = H_LOAD(&g_spare_hits);
    *misses = H_LOAD(&g_spare_misses);
}

void
host_spare_kick(void)
{
    H_ADD(&g_spare_kick, 1);
    host_wake_all(&g_spare_kick);
}

static void
spare_main(void *arg)
{
    struct spare *s = arg;
    struct host_rec *r = host_rec_find(host_curthread());
    struct body_arg body;
    u32 st;

    s->tid = (unsigned long)host_curthread();
    H_STORE(&s->state, SP_PARKED);          /* STARTING was counted idle already */
    for (;;) {
        st = H_LOAD(&s->state);
        if (st == SP_RUN || st == SP_STOP)
            break;
        if (st == SP_PARKED && H_LOAD(&g_spare_stop)) {     /* the pool was stopped while this thread was still starting */
            u32 want = SP_PARKED;

            if (h_cas32(&s->state, &want, SP_STOP)) {
                st = SP_STOP;
                break;
            }
            continue;
        }
        if (host_wait_ne(&s->state, st)) {  /* DEAD: nothing runs any more, but the stack of a creator that has claimed this spare goes back */
            u32 want = SP_PARKED;

            if (!h_cas32(&s->state, &want, SP_FREE)) {
                while ((st = H_LOAD(&s->state)) == SP_CLAIMED)      /* it is storing fn */
                    (void)HK(pause_sbt)("lklspare", 4294967ll /* 1 ms */, 0, 0);
                if (st == SP_RUN)
                    stack_own(r, s->stack);
                H_STORE(&s->state, SP_FREE);
            }
            host_op_thread_detach();
            return;
        }
    }
    body.fn = s->fn;
    body.arg = s->arg;
    body.stack = s->stack;
    s->fn = NULL;
    s->arg = NULL;
    if (st == SP_STOP) {
        H_STORE(&s->state, SP_FREE);
        host_op_thread_detach();
        return;
    }
    H_STORE(&s->state, SP_FREE);            /* the slot is the refill thread's again; this thread is an ordinary kthread from here on */
    H_STORE(&r->fn, body.fn);
    stack_own(r, body.stack);
    run_body(&body);
}

/* Hand fn(arg) and its stack to an idle spare; 0 when there is none (the caller launches a thread itself).  Never sleeps, allocates or takes a lock. */
static unsigned long
spare_take(void (*fn)(void *), void *arg, struct lkl_task_stack *stack)
{
    u32 i, target = HOST_SPARE_TARGET;

    if (target == 0 || H_LOAD(&g_spare_stop) || host_is_dead())
        return 0;
    for (i = 0; i < SPARE_MAX; i++) {
        struct spare *s = &g_spare[i];
        u32 want = SP_PARKED;
        unsigned long tid;

        if (H_LOAD(&s->state) != SP_PARKED || !h_cas32(&s->state, &want, SP_CLAIMED))
            continue;
        tid = s->tid;
        s->fn = fn;
        s->arg = arg;
        s->stack = stack;
        H_STORE(&s->state, SP_RUN);
        host_wake_all(&s->state);
        if (H_SUB(&g_spare_idle, 1) - 1 < SPARE_LOW(target))
            host_spare_kick();
        H_ADD(&g_spare_hits, 1);
        return tid;
    }
    H_ADD(&g_spare_misses, 1);
    host_spare_kick();
    return 0;
}

static void
spare_refill_main(void *unused)
{
    (void)unused;
    host_op_thread_detach();                /* nobody joins it: fini stops it by g_spare_stop */
    for (;;) {
        u32 seen = H_LOAD(&g_spare_kick), i, target = HOST_SPARE_TARGET;

        if (H_LOAD(&g_spare_stop) || host_is_dead())
            return;
        host_obj_reserve_fill();            /* sleeps in vm_wait when the host is out of pages: that is what this thread is for */
        while (!H_LOAD(&g_spare_stop) && !host_is_dead() && H_LOAD(&g_spare_idle) < target) {
            struct spare *s = NULL;
            u32 want = SP_FREE;

            for (i = 0; i < SPARE_MAX; i++)
                if (H_LOAD(&g_spare[i].state) == SP_FREE && h_cas32(&g_spare[i].state, &want, SP_STARTING)) {
                    s = &g_spare[i];
                    break;
                }
            if (s == NULL)
                break;
            H_ADD(&g_spare_idle, 1);
            if (host_thread_create_named_budget(spare_main, s, "lkl-task", 0, LKL_HOST_NATIVE_PAGES, NULL) == 0) {
                H_SUB(&g_spare_idle, 1);
                H_STORE(&s->state, SP_FREE);
                break;                      /* the host cannot make a thread now: try again at the next kick */
            }
        }
        if (host_wait_ne(&g_spare_kick, seen))
            return;                         /* DEAD */
    }
}

static void
spare_pool_start(void)
{
    u32 i;

    for (i = 0; i < SPARE_MAX; i++)
        H_STORE(&g_spare[i].state, SP_FREE);
    H_STORE(&g_spare_idle, 0);
    H_STORE(&g_spare_stop, 0);
    if (HOST_SPARE_TARGET == 0 && !host_obj_reserve_wanted())
        return;
    g_spare_refill_tid = host_thread_create_named(spare_refill_main, NULL, "lkl-spare");   /* a failure leaves the slow path: nothing depends on the pool */
}

static void
spare_pool_stop(void)
{
    u32 i;

    H_STORE(&g_spare_stop, 1);
    host_spare_kick();
    for (i = 0; i < SPARE_MAX; i++) {
        u32 want = SP_PARKED;

        if (h_cas32(&g_spare[i].state, &want, SP_STOP))
            host_wake_all(&g_spare[i].state);
    }
    g_spare_refill_tid = 0;
}

void
lkl_host_spare_stop(void)
{
    spare_pool_stop();
}

lkl_thread_t
host_op_thread_create_on(void (*f)(void *), void *arg, struct lkl_task_stack *stack)
{
    unsigned long tid;

    host_stack_kthread_take();
    tid = spare_take(f, arg, stack);
    if (tid != 0)
        return (lkl_thread_t)tid;
    return (lkl_thread_t)host_thread_create_named_budget(f, arg, "lkl-task", 0, LKL_HOST_NATIVE_PAGES, stack);
}

lkl_thread_t
host_op_thread_create(void (*f)(void *), void *arg)
{
    return (lkl_thread_t)host_thread_create_named(f, arg, "lkl-task");
}

lkl_thread_t
lkl_host_device_thread_create(void (*f)(void *), void *arg)
{
    return host_op_thread_create(f, arg);
}

void
host_op_thread_detach(void)
{
    struct host_rec *r = host_rec_find(host_curthread());

    if (r == NULL)
        return;
    H_OR(&r->flags, HOST_REC_DETACHED);
    host_wake_all(&r->flags);
}

void
host_op_thread_exit(void)
{
    host_thread_exit_self();
}

int
host_op_thread_join(lkl_thread_t tid)
{
    return host_thread_join_handle((unsigned long)tid);
}

lkl_thread_t
host_op_thread_self(void)
{
    return (lkl_thread_t)(unsigned long)host_curthread();
}

int
host_op_thread_equal(lkl_thread_t a, lkl_thread_t b)
{
    return a == b;
}

void *
host_op_thread_stack(unsigned long *size)
{
    struct host_rec *r = host_rec_find(host_curthread());
    char *td;
    u64 kstack;
    int pages;

    if (r != NULL && r->stack_base != 0) {
        if (size != NULL)
            *size = r->stack_size;
        return (void *)r->stack_base;
    }
    td = host_curthread();
    kstack = *(u64 *)(td + host_kabi->thread_td_kstack);
    pages = *(int *)(td + host_kabi->thread_td_kstack_pages);
    if (kstack == 0 || pages <= 0)
        return NULL;
    if (size != NULL)
        *size = (unsigned long)pages * LKL_HOST_KSTACK_UNIT;
    return (void *)(unsigned long)kstack;
}

/* ---- init / fini ----------------------------------------------------------- */

/* 1 ms in sbintime_t (SBT_1S = 1 << 32). */
#define HOST_SBT_1MS 4294967ll

int
host_thread_init(void)
{
    g_kproc = NULL;
    g_nkthread = 0;
    leave_reset();
    g_anchor_tid = host_thread_create_named(host_irq_main, NULL, "lkl-irq");
    if (g_anchor_tid == 0) {
        u32 waited_ms;

        /* A launch that failed (record, CPU confinement) or was cancelled leaves its thread finishing the failure path: the caller rolls the host layer
         * back as soon as this returns, so wait for the thread to be gone (the bound of a thread's first run again; one that still has not started after
         * that is reported as LKL_EBUSY and keeps the host layer pinned). */
        for (waited_ms = 0; H_LOAD(&g_nkthread) != 0 && waited_ms < CREATE_BOUND_MS; waited_ms++)
            (void)HK(pause_sbt)("lklinit", HOST_SBT_1MS, 0, 0);
        if (H_LOAD(&g_nkthread) != 0)
            return LKL_EBUSY;           /* it has not even started: the host layer stays up for it (lkl_host_init pins it; the next init/fini releases it) */
        return LKL_ENOMEM;
    }
    g_anchor_td = (void *)g_anchor_tid;
    spare_pool_start();
    return 0;
}


int
host_thread_fini(void)
{
    int n;

    if (g_anchor_tid == 0)
        return 0;
    spare_pool_stop();                  /* the parked spares and the refill thread leave on their own */
    /* A thread that was just joined still has to release its record and leave
     * (nkthread drops after the join returns): give those transients a moment. */
    for (n = 0; n < 1000 && H_LOAD(&g_nkthread) > lkl_host_irq_pump_count(); n++)
        (void)HK(pause_sbt)("lklfini", HOST_SBT_1MS, 0, 0);
    if (H_LOAD(&g_nkthread) > lkl_host_irq_pump_count())
        return LKL_EBUSY;
    host_timers_free_all();             /* HALT/DEAD may leave armed clock events behind */
    host_irq_stop();
    /* The detached anchor drops nkthread after releasing its record. If it
     * cannot leave, keep the host layer pinned and let DEAD HALT retry. */
    for (n = 0; n < 100 && H_LOAD(&g_nkthread) != 0; n++)
        (void)HK(pause_sbt)("lklfini", HOST_SBT_1MS, 0, 0);
    if (H_LOAD(&g_nkthread) != 0)
        return LKL_EBUSY;
    g_anchor_tid = 0;
    g_anchor_td = NULL;
    g_kproc = NULL;
    return 0;
}


/* ---- diagnostics ------------------------------------------------------------------- */

static void
dump_one(struct host_rec *r, void *arg)
{
    unsigned long base = (unsigned long)arg, fn, chan;
    char line[128];
    int n;
    u32 f = H_LOAD(&r->flags);
    const void *w = H_LOAD(&r->waiting);
    void *td = H_LOAD(&r->td);                  /* a record being released concurrently: td, fn and name are published/cleared atomically (TSAN) */
    const char *name = H_LOAD(&r->name);

    if (td == NULL)
        return;
    fn = (unsigned long)H_LOAD(&r->fn);
    chan = (unsigned long)w;
    /* "thr" = an LKL kthread, "ept" = any other thread that has used LKL (endpoint / ctl threads: a thread of the guest, a launcher ...). */
    n = host_snprintf(line, sizeof(line), "%s td=%lx %s fn=%lx wait=%s%lx %s%s%s%s%s\n", (f & HOST_REC_KTHREAD) ? "thr" : "ept", (unsigned long)td,
        name != NULL ? name : "?", fn != 0 ? fn - base : 0ul, chan != 0 ? "" : "none:", chan != 0 ? chan - base : 0ul,
        (f & HOST_REC_DONE) ? "DONE " : "", (f & HOST_REC_DETACHED) ? "DETACHED " : "", (f & HOST_REC_JOINED) ? "JOINED " : "",
        (f & HOST_REC_PARKED) ? "PARKED " : "", r->entry != NULL ? "entry" : "noentry");
    if (n > 0)
        lkl_host_log_write(line, n < (int)sizeof(line) ? n : (int)sizeof(line) - 1);
}

struct each_arg {
    void (*fn)(void *td, const char *name, int kthread, void *arg);
    void *arg;
};

static void
each_one(struct host_rec *r, void *a)
{
    const struct each_arg *e = a;
    void *td = H_LOAD(&r->td), *proc;

    if (td == NULL || !(proc = lkl_host_thread_pin(td)))
        return;
    e->fn(td, H_LOAD(&r->name), (H_LOAD(&r->flags) & HOST_REC_KTHREAD) != 0, e->arg);
    lkl_host_thread_unpin(proc);
}

void
lkl_host_threads_each(void (*fn)(void *td, const char *name, int kthread, void *arg), void *arg)
{
    struct each_arg e;

    if (host_cold())
        return;
    e.fn = fn;
    e.arg = arg;
    host_rec_for_each(each_one, &e);
}

void
lkl_host_threads_dump(unsigned long base)
{
    if (host_cold())
        return;
    host_rec_for_each(dump_one, (void *)base);
    host_timers_dump();
}
