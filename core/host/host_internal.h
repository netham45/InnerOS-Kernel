/*
 * host_internal.h - shared internals of the core/host sources.  Not a contract.
 * Freestanding: no libc, no BSD headers.  The same sources are compiled with
 * -DLKL_HOST_TEST into the user-space harness (tests/core_host_ops_host.c),
 * where the import table is a pthread-based mock.
 */
#ifndef LKL_HOST_INTERNAL_H
#define LKL_HOST_INTERNAL_H

#include <stdarg.h>
#include <stddef.h>
#include "lkl_host.h"
#include "host_timer_layout.h"

typedef lkl_u8  u8;
typedef lkl_u16 u16;
typedef lkl_u32 u32;
typedef lkl_u64 u64;

#define HOST_UNUSED __attribute__((unused))
#define HOST_NOINLINE __attribute__((noinline))
#define HOST_NORETURN __attribute__((noreturn))

/* malloc(9) flags: identical on FreeBSD 11.4 and 14.4 (sys/malloc.h). */
#define HOST_M_NOWAIT 0x0001
#define HOST_M_WAITOK 0x0002
#define HOST_M_ZERO   0x0100

/* Atomics.  Default seq_cst: these paths are never hot enough to matter and
 * the wait protocols below are Dekker-style (publish, then read the other
 * side). */
#define H_LOAD(p)         __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define H_STORE(p, v)     __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define H_ADD(p, v)       __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define H_SUB(p, v)       __atomic_fetch_sub((p), (v), __ATOMIC_SEQ_CST)
#define H_OR(p, v)        __atomic_fetch_or((p), (v), __ATOMIC_SEQ_CST)
#define H_AND(p, v)       __atomic_fetch_and((p), (v), __ATOMIC_SEQ_CST)
#define H_XCHG(p, v)      __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
static inline int
h_cas32(u32 *p, u32 *expect, u32 desired)
{
    return __atomic_compare_exchange_n(p, expect, desired, 0, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
}
static inline int
h_cas64(u64 *p, u64 *expect, u64 desired)
{
    return __atomic_compare_exchange_n(p, expect, desired, 0, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
}

/* ---- imports (host.c: set by lkl_host_init) ---------------------------------- */

extern const struct lkl_kimports *host_ki;
extern const struct lkl_kabi *host_kabi;
extern struct lkl_host_cfg host_cfg;
#define HK(f) (host_ki->f)
/* No host layer: lkl_host_init() has not bound host_ki/host_kabi yet (INIT done, BOOT not started or failed before it) or lkl_host_fini() unbound them.  Public
 * lkl_host_* entry points that control threads can reach in that state test this before touching HK()/host_kabi/the wait buckets. */
static inline int host_cold(void) { return __atomic_load_n(&host_kabi, __ATOMIC_ACQUIRE) == NULL; }

/* Allocation audit (runtime knob, default OFF in every blob; ON by default in LKL_CORE_TEST blobs): with LKL_HOST_CFG_ALLOC_AUDIT
 * (BOOT flag LKL_BOOT_F_ALLOC_AUDIT, lklctl boot --alloc-audit) every M_LKL allocation of the host layer is remembered with its
 * size, kind and two call-site addresses, and lkl_host_fini() writes one "core: LEAK" log-ring line per allocation still
 * outstanding (a leak found at kldunload names itself; scripts/core-leak-symbolize.py turns the addresses into symbols).  Off:
 * one pointer test per allocation/free. */
void *host_kmalloc_at(unsigned long size, int zero, u32 kind, void *caller);
void *host_obj_alloc_at(unsigned long size, u32 kind, int zero, void *caller);
#define host_kmalloc(size, zero) host_kmalloc_at((size), (zero), 0, __builtin_return_address(0))
#define host_obj_alloc(size, kind, zero) host_obj_alloc_at((size), (kind), (zero), __builtin_return_address(0))
int  host_alloc_audit_init(void);       /* before the first allocation; tracks only when host_cfg.flags has ALLOC_AUDIT */
void host_alloc_audit_report(void);     /* end of lkl_host_fini: log the survivors, drop the table */
void  host_kfree(void *p);
int   host_pressure_stats(u32 d0[4], long long *lo, u64 *tight);    /* host.c: the host pool that runs out (free, cached, reserve, system threshold; pages), its lowest headroom since the last call, limits tightened; 0 = unknown */
int   host_control_owner(void);        /* host.c: the calling thread holds the kernel's control lock (famine gate trace) */
#if LKL_CORE_TEST
void host_test_famine_wait(void *site, unsigned long size);   /* host.c: sleep while the test stall model's page famine is on (blk_stall_famine=1: every allocation; =2: those of a page or more, kthread and process creation) */
#endif

/* The current thread: pcpu->pc_curthread via %gs (amd64), offset from kabi. */
#ifdef LKL_HOST_TEST
extern void *(*host_test_curthread)(void);
static inline void *host_curthread(void) { return host_test_curthread(); }
#else
extern unsigned long host_pc_curthread_off;
static inline void *
host_curthread(void)
{
    void *td;

    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(td) : "r"(host_pc_curthread_off));
    return td;
}
#endif

/* Provided by core/vec (K2+): interruptible-sleep policy for endpoint threads.  User-space tests stub them. */
int  lkl_vec_sleep_priority(void);          /* PCATCH or 0; reads only, safe with a bucket held */
void lkl_vec_sleep_interrupted(void);       /* after an interrupted sleep, interlock dropped */

/* ---- host_wait.c: hashed-interlock sleep/wakeup ------------------------------- */

struct host_rec;
struct host_wb;

int  host_wait_init(void);
void host_wait_fini(void);
struct host_wb *host_wb_for(const void *chan);
void host_wb_lock(struct host_wb *b);
void host_wb_unlock(struct host_wb *b);
/* Wait protocol: enter (lock + publish chan in `r`), test condition and
 * host_is_dead(), then either leave() or sleep() (the bucket is released while
 * asleep and held again on return) followed by leave().  `r` may be NULL only
 * when the caller can never be woken by DEAD. */
void host_wb_enter(struct host_wb *b, struct host_rec *r, const void *chan);
void host_wb_leave(struct host_wb *b, struct host_rec *r);
void host_wb_sleep(struct host_wb *b, const void *chan);
void host_wb_sleep_chan(struct host_wb *b, const void *chan);   /* like host_wb_sleep; the caller published `waiting` (a key in b) and set r->wchan = chan */
int  host_wb_sleep_sig(struct host_wb *b, const void *chan);     /* like host_wb_sleep_chan; returns 1 when a signal ended the sleep (missed-wake accounting) */
#ifdef LKL_SMP
void host_wb_sleep_slice(struct host_wb *b, const void *chan);
#endif
void host_wb_wakeup_chan(const void *chan);                     /* wakeup(chan) with the bucket already held (the caller's own sleepers only) */
void host_wake_one(const void *chan);
void host_wake_all(const void *chan);
/* Sleep while *word == val.  Returns 0 once *word != val, 1 if DEAD was set
 * (the caller unwinds after dropping its own state). */
int  host_wait_ne(u32 *word, u32 val);
int  host_wait_ne64(u64 *word, u64 val);
int  host_wait_ne_timed(u32 *word, u32 val, u64 timeout_ns);     /* 0 changed, 1 DEAD, 2 timed out */
int  host_wait_ne_timed_teardown(u32 *word, u32 val, u64 timeout_ns);   /* same, DEAD does not interrupt it */
void host_wake_dead_sleepers(void);       /* DEAD: wake every sleeper once */
u32  host_nwaiters(void);

/* ---- wake watchdog (host_wait.c; public face lkl_host_wake_watch in lkl_host.h) -------- */
#define HOST_WD_K_WORD32 1u
#define HOST_WD_K_WORD64 2u
#define HOST_WD_K_MUTEX  3u
#define HOST_WD_K_SEM    4u
static inline u64 host_tsc(void) { return __builtin_ia32_rdtsc(); }
/* Arm / disarm the calling thread's sleep record for the wake watchdog, under the wait bucket `b` of `obj` (after host_wb_enter, before the sleep).  Arming links the record into
 * the bucket's list of armed sleepers: a waker walks it and stamps every sleeper of its channel, so each sleep knows exactly who woke it last.  host_wb_leave() disarms. */
void host_wd_arm(struct host_wb *b, struct host_rec *r, u32 kind, const void *obj, u64 val, u64 deadline_ns);
void host_wd_disarm(struct host_wb *b, struct host_rec *r);
/* Object peeks for the watchdog: called with the object's wait bucket held, for a waiter registered on it. */
struct lkl_sem;
struct lkl_mutex;
void host_sem_wd_peek(struct lkl_sem *s, u64 *state, int *queued, u64 *last_up_tsc, void **last_up_td, u32 *ups);
void host_mutex_wd_peek(struct lkl_mutex *m, u32 *state, void **owner);


/* ---- host_obj.c: registry of host-op allocations --------------------------------------- */
#define HOST_OBJ_SEM    1u
#define HOST_OBJ_MUTEX  2u
#define HOST_OBJ_TLSKEY 3u
#define HOST_OBJ_MEM    4u
struct lkl_mutex;
int  host_obj_init(void);
void host_obj_free(void *p);
int  host_obj_reserve_wanted(void);                         /* host_obj.c: the reserve of semaphores and mutexes is on (the refill thread must run) */
void host_obj_reserve_fill(void);                           /* host_obj.c: top it up; may sleep (the refill thread only) */
void host_obj_reserve_stats(u64 *hits, u64 *misses);        /* lease-side allocations answered from the reserve / by the allocator */
void host_spare_kick(void);                                 /* host_thread.c: wake the refill thread (spare kthreads and the object reserve) */
int  host_spare_stopping(void);                             /* the pool is being stopped or the core is DEAD */
void host_spare_stats(u64 *hits, u64 *misses);              /* thread_create answered from a spare kthread / launched the slow way */
u32  host_obj_live(void);
u32  host_obj_reclaimed_last(void);
void host_obj_reclaim(void);

/* ---- host_dead.c / host_tls.c: thread records --------------------------------- */

#define HOST_TLS_KEYS 64

struct host_rec {
#ifdef LKL_SMP
    struct lkl_td_rec current;           /* native kthread or scoped controller */
#endif
    struct host_rec *next;               /* hash-bucket chain; immutable after link */
    void *td;                            /* owner thread; NULL = free (atomic) */
    u32 tid;                             /* native td_tid for this lifetime (atomic; 0 = unpublished) */
#ifdef LKL_SMP
    struct lkl_td_rec *endpoint_current; /* permanent endpoint record, never freed here */
#if defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
    struct lkl_td_rec **current_leaf;    /* diagnostic radix leaf, valid until release */
#endif
#endif
    struct lkl_host_entry *entry;        /* innermost unwind target (owner thread only) */
    u32 open_entries;                    /* this thread's counted entry frames (host_dead.c); written by the owner, summed by a drain */
    const void *waiting;                 /* chan this thread sleeps on (atomic) */
    const void *wchan;                   /* channel the sleep really waits on when it is not `waiting` (sem FIFO: this record's own `granted`); read and written under the wait bucket of `waiting` */
    struct host_rec *wnext, *wprev;      /* sem FIFO queue links (under the sem's wait bucket) */
    u32 granted;                         /* sem FIFO: a unit was handed to this waiter (under the bucket; the waiter reads it under the same bucket) */
    /* Wake watchdog (host_wait.c host_wd_scan): what this thread is asleep on and since when.  Written by the owner under the wait bucket of wd_obj with wd_tsc LAST
     * (a release store: a nonzero wd_tsc publishes the rest), cleared by host_wb_leave; the watchdog thread reads them lock-free, takes the bucket and re-validates wd_tsc
     * before it looks at the object.  wd_rep_* is private to the watchdog (the report ladder of one sleep): nothing is ever suppressed without a counter. */
    u64 wd_tsc;                          /* TSC when the sleep was armed; 0 = not armed (not asleep on a wake-protocol object) */
    const void *wd_obj;                  /* sem / mutex / word */
    u64 wd_val;                          /* word waits: the value the sleep continues on (*wd_obj == wd_val) */
    u64 wd_deadline_ns;                  /* host_op_time() ns at which a timed sleep ends (0 = untimed) */
    u64 wd_grant_tsc;                    /* sem FIFO: TSC at which a unit was handed to this record (0 = none); under the bucket */
    u32 wd_kind;                         /* HOST_WD_K_* */
    u32 wd_rep_level;                    /* watchdog: report ladder step reached for wd_rep_tsc */
    u64 wd_rep_tsc;                      /* watchdog: the wd_tsc the ladder belongs to */
    u32 wd_confirm;                      /* watchdog: consecutive scans that saw the lost-wake predicate true for wd_rep_tsc */
    struct host_rec *wd_next, **wd_prev; /* the armed-sleeper list of the bucket wd_b (under that bucket) */
    struct host_wb *wd_b;
    u64 wd_wake_tsc;                     /* the latest wake addressed to this very sleep (written by the waker, under the bucket); 0 = none yet */
    void *wd_wake_td;                    /* ... and the thread that made it (identity only) */
    u32 wd_wake_n;                       /* wakes addressed to this sleep */
    u32 wd_wake_shared;                  /* 1: the latest wake addressed to this sleep was a wake_one with another sleeper armed on the channel, so it may legitimately have gone to that one */
#if defined(LKL_PF) && LKL_PF
    u32 pf_target;                      /* waiter's own target decision, under its semaphore bucket */
#endif
    unsigned long stack_base, stack_size;   /* thread_stack() override */
    unsigned long home_base, home_size;     /* a kernel thread that runs on a window stack: what the override goes back to (0: its native stack) */
    unsigned long paint_base, paint_size;   /* painted kernel stack (KTHREAD, STACK_PAINT) */
    u32 flags;                           /* HOST_REC_* (atomic) */
    u32 unwind_inhibit;                  /* owner thread only: >0 while it holds a sleepable BSD lock / host state across code that may run Linux (lkl_host_unwind_inhibit): DEAD must not abandon it there */
    u32 ctl_budget_ms;                   /* control thread inside a ctl op: bound of a contended lease wait (lkl_host_ctl_budget_set; 0 = unbounded) */
    void (*fn)(void *);                  /* kthread entry (diagnostics) */
    const char *name;                    /* kthread name suffix (static string) */
    void *tls[HOST_TLS_KEYS];
};
#define HOST_REC_KTHREAD   0x1u          /* created by thread_create / anchor */
#define HOST_REC_DETACHED  0x2u
#define HOST_REC_DONE      0x4u          /* fn finished; lingering until joined */
#define HOST_REC_JOINED    0x8u
#define HOST_REC_PARKED    0x10u         /* host_dead_unwind found no entry frame: parked for good (stats.nparked), a non-interruptible sleep */

void host_wd_release(struct host_rec *r);         /* host_wait.c: unlink a released record from its bucket's armed list */
u32  host_rec_walk(u32 *bucket, u32 *skip, u32 max_records, void (*fn)(struct host_rec *, void *), void *arg, u32 *wraps);   /* bounded lock-free walk with a persistent position */

struct host_rec *host_rec_find(void *td);          /* lock-free; td must be a live native thread */
struct host_rec *host_rec_find_kthread(void *td);  /* join handle lookup; does not dereference td */
u32 host_rec_tid_for_td(void *td);           /* identity only, never dereferences td */
struct host_rec *host_rec_self(void);             /* find or create for curthread (may sleep) */
void host_rec_release(struct host_rec *r);         /* td = NULL, slots cleared */
void host_rec_free_all(void);
void host_rec_for_each(void (*fn)(struct host_rec *, void *), void *arg);

#ifdef LKL_SMP
static inline void **host_td_emuldata(void *td)
{
    return (void **)((char *)td + host_kabi->thread_td_emuldata);
}
#endif

#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG
static inline void host_current_shadow_set(struct host_rec *r,
                                           struct lkl_td_rec *rec)
{
    __atomic_store_n(r->current_leaf, rec, __ATOMIC_RELEASE);
}
#else
#define host_current_shadow_set(r, rec) ((void)0)
#endif

#if defined(LKL_SMP) && defined(LKL_CURRENT_DIAG) && LKL_CURRENT_DIAG && \
    defined(LKL_TARGET_PS5) && LKL_TARGET_PS5
#define HOST_CURRENT_PS5_DIAG 1
void host_current_audit(void *td, struct lkl_td_rec *expected,
                        const char *stage, int allow_empty);
#else
#define HOST_CURRENT_PS5_DIAG 0
#define host_current_audit(td, expected, stage, allow_empty) ((void)0)
#endif

/* ---- host_dead.c --------------------------------------------------------------- */

extern u32 host_dead_flag;
static inline int host_is_dead(void) { return H_LOAD(&host_dead_flag) != 0; }
void host_dead_unwind(void) HOST_NORETURN;         /* longjmp / park; DEAD already set */
int  host_dead_init(void);
void host_dead_fini(void);
u32  host_nparked(void);
void host_unwind_to(struct host_rec *r, int val);  /* longjmp to r->entry */
void host_hlocks_release_owned(void *td);          /* give back every lkl_host_hlock this thread owns (unwind path) */

/* Kernel-mode fault pad (core/entry, CoreSkeleton): arm td->pcb_onfault so a
 * #PF/#GP/#SS/#NP in LKL code ends in lkl_host_dead(LKL_HOST_DEAD_FAULT).
 * Returns the previous pcb_onfault; restore on every exit path. */
#ifdef LKL_HOST_TEST
static inline void *lkl_fault_arm(void *td) { (void)td; return NULL; }
static inline void lkl_fault_restore(void *td, void *prev) { (void)td; (void)prev; }
#else
void *lkl_fault_arm(void *td);
void lkl_fault_restore(void *td, void *prev);
#endif

#include "host_jmp_internal.h"

/* ---- host_thread.c --------------------------------------------------------------- */

int  host_thread_init(void);                       /* kproc + lkl-irq anchor */
int  host_thread_fini(void);
extern struct lkl_host_operations lkl_core_host_ops;
unsigned long host_thread_create_named(void (*fn)(void *), void *arg, const char *name);
int  host_thread_join_handle(unsigned long tid);
void host_thread_exit_self(void) HOST_NORETURN;
u32  host_nkthread(void);
void host_stack_hw_reset(void);

/* ---- host_tls.c ---------------------------------------------------------------- */
void host_tls_thread_exit(struct host_rec *r);     /* run destructors */

/* ---- host_timer.c (irq sources + timers) --------------------------------------- */
int  host_irq_init(void);
void host_irq_fini(void);
void host_irq_stop(void);                          /* ask the pump to finish */
void host_irq_main(void *arg);                     /* lkl-irq kthread body */
u32  host_ncallout(void);
void host_timers_free_all(void);                  /* cancel + free every timer still registered */
void host_timers_dump(void);                       /* one ring line: armed timers, nearest deadline vs now, arm/deliver/run counts */

/* ---- host_mem.c ----------------------------------------------------------------- */
void host_mem_fini(void);
void host_stack_arena_init(unsigned long long keep); /* host_stack.c, LKL_TARGET_RAM_DONATION: task stacks from the donation's spare minus its last `keep` bytes, once the guest's RAM is taken */
int host_stack_arena_release(void);                 /* before the donation goes back: 0, or LKL_EBUSY while a slot is handed out */
int host_group_alloc(lki_ptr pg[4], int *single);   /* one 16 KiB group of 4 KiB pages for a kernel stack: contiguous block, else four single pages */
void host_group_free(lki_ptr pg[4], int single);

/* ---- host_stack.c ------------------------------------------------------------------ */
int  host_stack_init(void);
void host_stack_fini(void);
u32  host_stack_live(void);
int  host_stack_window_take(struct lkl_host_stack *s);
void host_stack_window_give(struct lkl_host_stack *s);
int  lkl_call_on_stack(void *top, int (*fn)(void *), void *arg);

/* ---- host_log.c ----------------------------------------------------------------- */
u64  host_log_dropped(void);
unsigned long host_op_vmalloc_base(unsigned long ram_end);
int  host_log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int  host_log_vprintf(const char *fmt, va_list ap);

/* ---- host_str.c ----------------------------------------------------------------- */
void *lkl_host_memcpy(void *dest, const void *src, unsigned long n);
void *lkl_host_memset(void *s, int c, unsigned long n);
void *lkl_host_memmove(void *dest, const void *src, unsigned long n);
/* size classes <=8 <=16 <=32 <=64 <=128 <=256 <=512 <=1024 <=4096 <=16384 >16384; op 0 memcpy, 1 memset, 2 memmove (LKL_TARGET_PROF_MEM) */
struct lkl_host_mem_stat { unsigned long long calls[3][11]; unsigned long long bytes[3]; };
void lkl_host_mem_stat_get(struct lkl_host_mem_stat *out);

int host_vsnprintf(char *buf, unsigned long size, const char *fmt, va_list ap);
int host_snprintf(char *buf, unsigned long size, const char *fmt, ...);   /* host_str.c: touches nothing but its arguments */

#endif /* LKL_HOST_INTERNAL_H */
