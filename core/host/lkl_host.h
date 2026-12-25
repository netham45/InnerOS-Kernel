/*
 * lkl_host.h - public API of the in-kernel LKL host layer (core/host/).
 *
 * The host layer turns every lkl_host_operations entry into the corresponding
 * FreeBSD kernel call, reached ONLY through struct lkl_kimports (never BSD
 * headers).  Consumers: core skeleton (entry/ctl), BOOT, virtio backends.
 *
 * Contexts.  Everything here may sleep unless it says "any context".  Nothing
 * here prints: diagnostics go to the log ring (lkl_core_log, LOG_READ).
 * Nothing here spins: all waits are _sleep()/wakeup() on a hashed MTX_DEF
 * interlock (see host_wait.c).
 */
#ifndef LKL_HOST_H
#define LKL_HOST_H

#include "lkl_kimports.h"
#include "lkl_target.h"
#include "lkl_kabi.h"
#include "uapi/asm/host_ops.h"

/* ---- configuration / life cycle ---------------------------------------- */

struct lkl_host_cfg {
    lkl_u32 kthread_pages;      /* kernel stack pages of every LKL kthread; 0 = LKL_HOST_KTHREAD_PAGES */
    lkl_u32 flags;              /* LKL_HOST_CFG_* */
    lkl_u32 task_stack_pages;   /* 4 KiB pages of each external-task LKL stack (rounded up to 4); 0 = LKL_HOST_TASK_STACK_PAGES */
    lkl_u32 one_cpu_plus1;      /* 0 = no confinement (default); n = every LKL kthread restricts itself to host CPU n-1 at its start (imports->cpuset_setthread) */
};
#define LKL_HOST_CFG_ALLOC_AUDIT 0x2u   /* remember every host-layer M_LKL allocation; fini logs the survivors ("core: LEAK", default off) */
#define LKL_HOST_CFG_STACK_PAINT 0x1u   /* paint each LKL kthread stack at start (stack watermark, K1 measurement) */
#define LKL_HOST_NATIVE_PAGES  ((lkl_u32)LKL_TARGET_WINDOW_NATIVE_PAGES)     /* the native stack of a thread whose work runs on a window stack: entry, exit and the join wait */
#define LKL_HOST_KTHREAD_PAGES ((lkl_u32)LKL_TARGET_KTHREAD_PAGES)   /* 128 KiB on both targets (32 x 4 KiB, 8 x 16 KiB); K1 measures the real need (plan 4.4) */
#define LKL_HOST_KSTACK_UNIT   ((unsigned long)LKL_TARGET_KSTACK_UNIT)
#define LKL_HOST_TASK_STACK_PAGES 32u   /* 128 KiB + guard page per external task; K1 measures */

/* Install imports, build the wait buckets, create kproc "lkl" with its anchor
 * kthread "lkl-irq".  imports/kabi must outlive the host (the core keeps its
 * validated copies).  Returns 0 or a FreeBSD errno.  Not re-entrant; call from
 * a sleepable thread context. */
int lkl_host_init(const struct lkl_kimports *ki, const struct lkl_kabi *kabi,
                  const struct lkl_host_cfg *cfg);

/* Cancel and free any timers LKL left behind, stop the irq kthread and release
 * host state.  LKL RAM is released by lkl_host_mem_release() (RESET); fini
 * needs it and every task stack already released (else LKL_EBUSY, nothing
 * changed), and returns
 * LKL_EBUSY while any LKL kthread other than the anchor is alive.  On success
 * the anchor has finished its accounting; the kproc "lkl" disappears when that
 * thread completes kthread_exit(): native unload must wait for the kproc
 * (p_numthreads) to vanish.  DEAD: all kthreads except the anchor unwind and
 * exit; the anchor stays (it keeps the kproc alive) and idles.  RESET after
 * DEAD is therefore: join/drain, lkl_host_mem_release(), lkl_host_fini()
 * (clears DEAD), lkl_host_init(). */
int lkl_host_fini(void);

/* The operations table handed to lkl_init().  Complete after lkl_host_init(). */
extern struct lkl_host_operations lkl_core_host_ops;
#ifdef LKL_SMP
int lkl_host_register_smp_ops(void);
#endif
/* Host-side wait used by core subsystems: on DEAD the semaphore unlinks the
 * waiter first, then invokes cancel before unwinding the caller's entry. */
void host_op_sem_down_cleanup(struct lkl_sem *sem, void (*cancel)(void));

/* ---- DEAD state (plan 5, failure containment) ----------------------------- */

#define LKL_HOST_DEAD_BUG       1u   /* lkl_bug() */
#define LKL_HOST_DEAD_PANIC     2u   /* host op panic() */
#define LKL_HOST_DEAD_FAULT     3u   /* kernel-mode exception caught by the pad (skeleton) */
#define LKL_HOST_DEAD_WATCHDOG  4u   /* lease watchdog knob (skeleton) */
#define LKL_HOST_DEAD_INTERNAL  5u   /* host layer invariant */
#define LKL_HOST_DEAD_HALT      6u   /* HALT: Linux is gone; wakes every entry/endpoint sleeper so it unwinds and exits (not a failure) */
#define LKL_HOST_DEAD_CONTROLLER 7u  /* the controller process of an app-bound core exited (PS5 process_exit handler): a power cut, then HALT drains it */

int  lkl_host_is_dead(void);                     /* any context */
lkl_u32 lkl_host_dead_reason(void);              /* 0 while not DEAD */

/* Set DEAD (first caller wins), wake every LKL sleeper, then unwind the
 * calling thread: longjmp to its innermost lkl_host_entry (LKL_HOST_ENTRY_DEAD
 * result of lkl_host_entry_run), or the kthread trampoline for LKL kthreads.
 * A thread with no unwind target parks forever (counted in stats.nparked;
 * the core refuses unload while any is parked).  Never returns. */
void lkl_host_dead(lkl_u32 reason) __attribute__((noreturn));

/* Mark DEAD from a context that cannot unwind (callout, pad running on a
 * foreign stack): set + wake sleepers, return. */
void lkl_host_dead_nounwind(lkl_u32 reason);

/* The lease owner learns about DEAD (core/host/host_dead.c dead_owner_unwind, called from the kernel's DEAD check points: arch_local_irq_restore, uaccess,
 * lkl_cpu_poll_irqs): a lease holder that never sleeps and never calls a host op would otherwise run for ever.  It is unwound (longjmp to its entry
 * frame, as lkl_bug() does) only when that is safe: an entry frame exists, lkl_host_unwind_inhibit() is zero and the loader's thread_unwind_safe() thunk
 * says no critical section / spin mutex / pin / interrupt nesting.  Otherwise it returns and the refusal is counted (blocked). */
void lkl_host_unwind_inhibit(int delta);         /* +1 / -1 around a region holding a sleepable BSD lock across code that may reach a kernel DEAD check point */
void lkl_host_test_critical(int enter);        /* LKL_CORE_TEST builds only */
void lkl_host_dead_unwind_counts(lkl_u64 *unwinds, lkl_u64 *blocked);   /* always counted; zeros are the normal state */

/* After every LKL kthread/entry has drained (RESET): clear DEAD. */
void lkl_host_dead_clear(void);

/* Unwind target.  Entry frames nest per thread.  fn(arg) runs with `e`
 * armed; the return value is one of: */
#define LKL_HOST_ENTRY_NORMAL  0    /* fn returned */
#define LKL_HOST_ENTRY_DEAD    1    /* unwound by lkl_host_dead() */
#define LKL_HOST_ENTRY_EXIT    2    /* unwound by the thread_exit host op */
struct lkl_host_jb { unsigned long r[8]; };      /* rbx rbp r12-r15 rsp rip; no SSE state */
struct lkl_host_entry {
    struct lkl_host_jb jb;
    struct lkl_host_entry *prev;
    void *onfault_prev;         /* pcb_onfault of the thread before this frame armed the fault pad */
};
int lkl_host_entry_run(struct lkl_host_entry *e, void (*fn)(void *), void *arg);
/* Teardown: wait (DEAD-agnostic, bounded) until at most `keep` non-kthread entries (endpoint / ctl threads inside LKL) are open;
 * `keep` = the caller's own open entries.  0 or EBUSY.  lkl_host_entries_open() reads the count. */
int lkl_host_entry_drain(lkl_u32 keep, lkl_u32 timeout_ms);
/* HALT body: bound the worker launch handshake too. A late starter is
 * cancelled, remains counted until it leaves, and cannot run fn. */
lkl_thread_t lkl_host_thread_create_bounded(void (*fn)(void *), void *arg, lkl_u32 timeout_ms);
/* Join for a bounded teardown attempt; a timeout retains the worker and all
 * objects it might still access, so a later HALT can retry. */
int lkl_host_thread_join_bounded(lkl_thread_t tid, lkl_u32 timeout_ms);
/* Teardown: the parked spare kthreads and their refill thread leave (they are counted in nkthread, and only DEAD or this stop makes them go).  Idempotent;
 * the next lkl_host_init starts the pool again. */
void lkl_host_spare_stop(void);
/* Close the Linux CPU to new execution and wait - event-driven (the kernel wakes the waiter when the lease is freed), bounded by timeout_ms - until no
 * thread runs Linux.  confirm (optional) is the strict check, run in the caller's entry frame.  0, or -16 (-EBUSY); *last = the last check's result. */
int lkl_host_wait_linux_quiet(lkl_u32 timeout_ms, int (*confirm)(void *), void *carg, int *last);
lkl_u32 lkl_host_entries_open(void);
/* Pending host irq sources (bit n = irq slot n raised and not yet dispatched by lkl-irq): a stalled core with bits set here lost the lkl-irq wake. */
lkl_u64 lkl_host_irq_pending(void);
/* Extra bit of the mode argument of lkl_host_operations.mutex_alloc (core-internal, ORed with 0 / 1 recursive): the mutex polls for a bounded time before sleeping on a contended acquire
 * (host_mutex.c).  For short critical sections whose holder is running; ignored without LKL_SMP (one CPU at a time: nothing to wait for). */
#define LKL_HOST_MUTEX_SPIN 0x100
/* Zeroed kernel memory that is never freed (the host kernel may write it after the core is gone).  NULL before lkl_host_init. */
void *lkl_host_alloc_forever(unsigned long size);
/* Non-unwinding lock for short sections that call nothing and never sleep (BSD MTX_DEF).  Unlike lkl_host_operations.mutex_lock, a contended
 * acquire under DEAD does NOT unwind the caller, so teardown accounting done under it cannot be lost.  NULL on ENOMEM. */
void *lkl_host_hlock_alloc(void);
void lkl_host_hlock_free(void *l);
void lkl_host_hlock_lock(void *l);
void lkl_host_hlock_unlock(void *l);

/* ---- per-thread records ---------------------------------------------------- */

#ifdef LKL_SMP
/* Called by the endpoint before its first Linux entry. Its creator has
 * already published this record in td_emuldata before making it runnable.
 */
int lkl_host_endpoint_current(struct lkl_td_rec *rec);
#endif

/* Call when a thread that was NOT created by thread_create (controller,
 * endpoint) leaves LKL for good (its tls slots and record are recycled).
 * Created kthreads clean up themselves. */
void lkl_host_thread_forget(void);

/* Reclaim a dead endpoint's record without invoking TLS destructors. The
 * unreaped zombie pins its last thread, not its former siblings, so use
 * the original native TID and never dereference the saved td address. */
void lkl_host_thread_forget_dead(void *td, lkl_u32 tid);

/* LKL stack of the calling thread, reported by thread_stack() instead of the
 * kernel stack while a task runs on a dedicated LKL stack (plan 4.4).
 * base == 0 clears the override. */
void lkl_host_stack_set(unsigned long base, unsigned long size);

/* thread_create for the device models' workers (boot.c puts it in their ops table): they keep their native kernel stack, unlike Linux's threads, which run on stacks in donated RAM where
 * there is some.  A device worker issues host disk I/O, and Sony's GEOM dispatches a request directly only for a caller whose stack pointer is inside its own td_kstack. */
lkl_thread_t lkl_host_device_thread_create(void (*f)(void *), void *arg);

/* The calling thread (struct thread *), for core code that passes td to kern_* imports. */
void *lkl_host_curthread(void);

/* kproc "lkl" (struct proc *) and its anchor kthread (struct thread *): the
 * BSD parent / fork1 caller for endpoints.  NULL before init / after fini. */
void *lkl_host_kproc(void);
void *lkl_host_anchor_td(void);
#if LKL_TARGET_FIXED_CPU_SET
void lkl_target_ps5_cpu_policy(int game);
/* LKL_CTL_CPUSET: the calling thread's own set, narrowed by the core's cpuset_setthread (set 0: report only, 1: narrow to at least LKL_TARGET_GAME_CORES_MIN CPUs, 2: to at least one); LKL errno, USER-numbered masks (ps5_cpu.inc). */
int lkl_target_ps5_cpu_set_self(void *td, int set, unsigned long long want_user, unsigned long long *after_user, unsigned long long *allowed_user, unsigned *kerrno);
#endif

/* Resolve a self-published native TID by identity (never dereference the
 * passed owner token), then tdfind/PROC_LOCK the matching live thread. -1 if
 * it retired; otherwise its state while pinned. */
int lkl_host_thread_runstate(void *td);
/* What the host record of a pinned thread (lkl_host_thread_pin held) is asleep on: `chan` = the sleep channel (0 = none), `kind`/`obj`/`armed_tsc` = the wake-watchdog arming (kind 0 / armed_tsc 0 =
 * not asleep on a wake-protocol object), `flags` = HOST_REC_*.  Lock-free reads (the owner moves on concurrently: a snapshot, not a proof).  -1: the thread has no host record. */
struct lkl_host_td_wait {
    lkl_u64 chan, obj, armed_tsc;
    lkl_u32 kind, flags;
};
int lkl_host_thread_wait(void *td, struct lkl_host_td_wait *o);
/* The same native pin for consumers reading additional td fields.
 * NULL means retired; the returned proc lock must always be released. */
void *lkl_host_thread_pin(void *td);
void lkl_host_thread_unpin(void *proc);
/* LKL_TARGET_TRACK_LEAVERS targets (the PS5 finalizer): 0 once every kthread that ever ran in this host layer has left the blob's text for good
 * (see host_thread.c, "Leavers"); LKL_EBUSY after timeout_ms.  Callable after lkl_host_fini; trivially 0 where the target does not track. */
int lkl_host_leavers_gone(lkl_u32 timeout_ms);
/* After LKL_EBUSY from the wait above: how many threads were still in the blob's text, and one of them. */
struct lkl_host_leaver { lkl_u32 tid, state, alive; char name[24]; };
const struct lkl_host_leaver *lkl_host_leaver_stuck(void);

/* Each IRQ source has one pump owner. There is one pump per guest CPU.
 * Native callbacks only set their source bit and wake that pump; they never
 * take a guest CPU token. A source's final release waits for dispatch refs. */
#define LKL_IRQ_SRC_BLOCK   1
#define LKL_IRQ_SRC_NETWORK 2
int  lkl_host_irq_configure(lkl_u32 ncpus);
lkl_u32 lkl_host_irq_pump_count(void);
int  lkl_host_irq_src_alloc(void (*fn)(void *), void *arg, void (*release)(void *)); /* src id >= 0 or -LKL_ENOMEM */
void lkl_host_irq_src_set_class(int src, int source_class);
void lkl_host_irq_src_free(int src);
void lkl_host_irq_raise(int src);
/* The source's callback on this thread instead of the pump's, which saves waking it.  For a device model's own thread (lkl_host_device_thread_create) that holds no lock and has nothing else to
 * do: the guest's handler and its soft interrupts run before this returns.  Never waits for a guest CPU: with none free the guest's holder of one takes the interrupt. */
void lkl_host_irq_run(int src);

/* ---- wait / wake on a 32-bit word (any core module) ----------------------------------- */

/* Sleep while *word == val, at most timeout_ms (0 = test once).  The wait is the host layer's own: interruptible per
 * core/vec's policy, woken by DEAD.  Returns 0: *word != val; 1: the core is DEAD; 2: timed out.  Sleepable only.
 * The waker stores the new value first, then calls lkl_host_wake(word) (any context that may take an MTX_DEF). */
int  lkl_host_wait_ms(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms);
/* Same wait for teardown code (lkl_console_fini & co): DEAD does not interrupt it (HALT/RESET drain a DEAD-flagged core).
 * Returns 0: *word != val; 2: timed out. */
int  lkl_host_wait_ms_teardown(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms);
/* Interruptible variant for control threads: as lkl_host_wait_ms, but the sleep is PCATCH for ANY thread and a pending signal ends it (returns 3). */
int  lkl_host_wait_ms_intr(lkl_u32 *word, lkl_u32 val, lkl_u32 timeout_ms);
/* Control-thread lease budget: while set (ms != 0) on the calling thread, a contended kernel lkl_cpu_get() by this thread waits at most that long
 * (then -EBUSY) and is interruptible by signals (-EINTR) instead of sleeping unboundedly on the lease.  lkl_host_ctl_budget() is the lock-free reader. */
void lkl_host_ctl_budget_set(lkl_u32 ms);
lkl_u32 lkl_host_ctl_budget(void);
void lkl_host_wake(const void *word);
/* Wake one worker on a shared wait word; teardown still wakes all. */
void lkl_host_wake_one(const void *word);

/* ---- memory (LKL RAM: 16 KiB blocks split into 4 KiB frames) ------------------ */

struct lkl_ram_frame {
    lkl_u64 pa;                 /* physical address of the 4 KiB frame */
    void   *page;               /* its vm_page_t (PHYS_TO_VM_PAGE(pa)) */
};
/* Frames are allocated in 16 KiB groups of four (frame index / 4).  A group is normally one physically contiguous, 16 KiB-aligned block; when the native allocator
 * has no such block (fragmented memory) it is four independent 4 KiB pages ("single" group: frames of the group are NOT physically adjacent).  Linux needs only
 * per-frame pages (RAM is mapped page by page into one KVA range), so the difference matters only to the allocator and to release. */
int lkl_host_ram_group_single(unsigned long group);
extern struct lkl_ram_frame *lkl_ram_frame;      /* [lkl_ram_nframes], indexed by pfn - first pfn; NULL while lkl_ram_linear_pa is set */
extern unsigned long lkl_ram_nframes;
/* Nonzero: the guest's RAM is the one physically contiguous run [lkl_ram_linear_pa, + lkl_ram_nframes * 4 KiB) (the PS5's DMAP view of the donation) and there is no frame table
 * (it would be 16 bytes per frame: 44 MiB for 11 GiB). */
extern lkl_u64 lkl_ram_linear_pa;
static inline int lkl_ram_present(void)
{
    return lkl_ram_nframes != 0 && (lkl_ram_linear_pa != 0 || lkl_ram_frame != 0);
}
/* The physical address of guest frame i (< lkl_ram_nframes, RAM present). */
static inline lkl_u64 lkl_ram_frame_pa(unsigned long i)
{
    return lkl_ram_linear_pa != 0 ? lkl_ram_linear_pa + ((lkl_u64)i << 12) : lkl_ram_frame[i].pa;
}

/* The disk device's part of the donation (host_mem.c; NULL without donated RAM or when it is used up).  Never freed one by one. */
void *lkl_host_devbuf_alloc(unsigned long size);
int  lkl_host_devbuf_owns(const void *p);
/* The GPU device's transfer buffer (host_mem.c): LKL_HOST_GPU_XFER_BYTES while the guest's RAM is reserved (donated memory when the donation has write-back memory to spare, else the kernel heap); NULL otherwise.
 * One user: the GPU worker's transfers, in pieces of at most this size. */
#define LKL_HOST_GPU_XFER_BYTES (4u << 20)
void *lkl_host_gpu_xferbuf(void);

/* Donated RAM (LKL_TARGET_RAM_DONATION; implemented by the target, never referenced when the constant is 0).  Frames of donated RAM have page == NULL (no vm_page exists). */
int  lkl_target_ram_have(unsigned long bytes);                                                         /* donated, unused RAM covers `bytes` */
int  lkl_target_ram_take(unsigned long bytes, struct lkl_ram_frame *f, unsigned long nframes);         /* claim it, fill pa/page for the nframes frames (f NULL: claim only): 0, or -1 with nothing claimed */
void lkl_target_ram_frames(struct lkl_ram_frame *f, unsigned long nframes);                            /* after a take: fill pa/page of the nframes frames */
unsigned long long lkl_target_ram_base(void);                                                          /* after a take: the physical address of frame 0 (the linear RAM of the DMAP view) */
int  lkl_target_ram_map(unsigned long long kva, unsigned long long off, unsigned long long bytes);     /* map RAM bytes [off, off+bytes) RW write-back at kva (4 KiB aligned): 0 or -1 */
void lkl_target_ram_unmap(unsigned long long kva, unsigned long long bytes);                            /* remove such a mapping */
/* LKL_TARGET_KMAP (implemented by the target, never referenced when the constant is 0): the 4 KiB kernel aliases of RAM frames that are not donated (hosted vmalloc, per-CPU data, RAM from the page allocator). */
int  lkl_target_kmap_frames(unsigned long long kva, unsigned long first, unsigned long n);             /* map guest frames first..first+n-1 (lkl_ram_frame_pa) RW write-back at kva (4 KiB aligned): 0, or -1 with the pages already mapped left for the caller's unmap */
void lkl_target_kmap_unmap(unsigned long long kva, unsigned long long bytes);                            /* remove such a mapping (every CPU invalidated before it returns) */
unsigned long long lkl_target_kmap_unmap_lazy(unsigned long long kva, unsigned long long bytes);        /* as lkl_target_kmap_unmap but the translations may stay cached on OTHER CPUs until lkl_target_kmap_flush covers them; returns the PTEs cleared (0: nothing was cached) */
void lkl_target_kmap_flush(unsigned long long kva, unsigned long long bytes);                            /* invalidate [kva, kva + bytes) on every CPU before returning (needs interrupts enabled) */
void lkl_target_stats_line(void);                                                                     /* LKL_TARGET_STATS_PERIOD_NS != 0: one counters-only ring line (no lease/locks taken, no kernel memory read) */
void lkl_target_boot_ledger(unsigned long long now_ns);                                                    /* LKL_TARGET_BOOT_LEDGER: the first 3 s of the guest's tick programming: cumulative-counter ring lines every 50 ms (no lock, no kernel memory read) */
int  lkl_target_ram_direct(unsigned long bytes, unsigned long long *kva);                                 /* LKL_TARGET_RAM_DONATION: 1 = use arena, 0 = DMAP RAM at *kva, negative = refuse BOOT (-ENOMEM when the mandatory private PT reserve is unavailable) */
int lkl_target_ram_quiesce(void);                                                                      /* 0 = the guest's RAM may be released; EBUSY = an app that holds mappings of it has not quiesced yet (HALT waits, bounded, then returns EBUSY) */
void lkl_target_ram_revoke(void);                                                                       /* the guest's RAM is about to be released: remove every mapping of it outside the core (exports into the app's pmap) */
int lkl_target_ram_give_back(void);                                                                     /* 0 only once the GPU server maps no guest page (lkl_host_gpu_guest_bytes); EBUSY keeps RAM claimed */
/* Donated, write-back memory the guest's RAM does not use, for the guest's task stacks (host_stack.c): 1 and its physical range, 0 = none.  map/unmap: read/write kernel mappings of it (0 or nonzero). */
int  lkl_target_stack_region(unsigned long long *pa, unsigned long long *bytes);
int  lkl_target_stack_map(unsigned long long kva, unsigned long long pa, unsigned long long bytes);
void lkl_target_stack_unmap(unsigned long long kva, unsigned long long bytes);
void lkl_target_ram_unmap_done(void);                                                                  /* after the last lkl_target_ram_unmap of a release (every 2 MiB leaf is back to the kernel's own page-table page), before kva_free: drops the saved PDEs */

/* Base KVA of LKL RAM (0 before shmem_init/shmem_mmap) and KVA window size. */
unsigned long lkl_host_ram_base(void);
unsigned long lkl_host_ram_size(void);

/* RESET / failed BOOT: release RAM only when no LKL thread remains and no guest page is handed to the GPU server.
 * EBUSY retains every mapping and frame table entry. */
int lkl_host_mem_release(void);

/* Diagnostics (any context that may log): one log-ring line per live host kthread:
 *   thr td=<addr> <name> fn=<entry> wait=<chan>|none:0 [DONE] [DETACHED] [JOINED] entry|noentry
 * fn and wait are printed minus `base` (pass the relocated blob base so they read as blob offsets; 0 = raw).  DONE =
 * the thread finished its body and lingers asleep until LKL joins/detaches it. */
void lkl_host_threads_dump(unsigned long base);

/* Wake watchdog (host_wait.c).  Every sleep on a wake-protocol object - a host semaphore, a host mutex, a word wait (lkl_host_wait_ms*, lkl_mw_wait_ms*, host_wait_ne*) - is
 * registered in the sleeper's thread record while it lasts.  lkl_host_wake_watch() walks the records lock-free from ANY thread (it takes neither the CPU lease nor a guest token; it
 * takes one wait bucket at a time, only for a sleeper that is already older than min_ms) and reports, through emit(), every sleep whose wake has demonstrably been lost.  One call is
 * bounded (max_records thread records from a persistent cursor, max_events events); findings beyond the budget stay pending and are counted in stats.deferred:
 *   WORD_LOST    asleep on a word although its predicate is already true (*word != the value it sleeps on) for min_ms, seen by `confirm` consecutive scans
 *   TIMER_LATE   a timed sleep still asleep min_ms after its deadline (the timer wake never ran, or the thread was never scheduled)
 *   MUTEX_LOST   asleep on a host mutex that is FREE
 *   SEM_OWED     queued on a semaphore that holds units (the grant that is owed was never made)
 *   SEM_GRANTED  a semaphore unit was handed to the sleeper (and wakeup() called) min_ms ago and the sleeper has not run since
 * Each sleep is reported at ages min_ms, 10*min_ms, 100*min_ms ... (a ladder kept in the thread record): nothing is dropped, nothing repeats every scan.  emit() runs on the
 * scanning thread with no host lock held and may log.  Counters are cumulative since load.  Every event names the last wake / up addressed to THIS sleep (who and how long ago;
 * sig_same_chan = 0 means none was made since the sleep began) - a wake of another channel that shares the bucket is never reported. */
#define LKL_HOST_WD_WORD_LOST   1u
#define LKL_HOST_WD_TIMER_LATE  2u
#define LKL_HOST_WD_MUTEX_LOST  3u
#define LKL_HOST_WD_SEM_OWED    4u
#define LKL_HOST_WD_SEM_GRANTED 5u
#define LKL_HOST_WD_SLEEPER     6u   /* any armed sleep reaching 5 s / 30 s / 120 s (level 0/1/2); a = wait kind, b = 0 */
struct lkl_host_wd_event {
    lkl_u32 kind;
    lkl_u32 tid;                 /* waiter's native tid (0 = unpublished) */
    void *td;                    /* waiter's thread pointer: identity only, never dereference */
    lkl_u64 obj;                 /* semaphore / mutex / word address */
    lkl_u64 age_ns;              /* how long the sleep has lasted (SEM_GRANTED: since the grant) */
    lkl_u64 a, b;                /* WORD_LOST: value slept on, value now; TIMER_LATE: ns past the deadline, 0; MUTEX_LOST: lock state, owner; SEM_*: sem state (count | waiters << 32), 0 */
    lkl_u64 sig_age_ns;          /* age of the last wake / up addressed to this sleep (0 = none) */
    void *sig_td;                /* the thread that made it (identity only) */
    lkl_u32 sig_n;               /* wakes addressed to this sleep (word / mutex), or ups counted on the semaphore since it was allocated */
    lkl_u32 sig_same_chan;       /* 1: a wake / up addressed to this sleep (or to this semaphore) exists; 0: none was made since the sleep began */
    lkl_u32 level;               /* ladder step reported now (0 = min_ms) */
    lkl_u32 confirms;            /* consecutive scans that saw it */
    char name[16];               /* waiter's kthread name (empty for an endpoint) */
};
#define LKL_HOST_WD_AGE_BUCKETS 5u
struct lkl_host_wd_stats {
    lkl_u64 scans;               /* calls */
    lkl_u64 passes;              /* completed sweeps of the whole record table */
    lkl_u64 armed_seen;          /* armed sleeps looked at, summed over the calls */
    lkl_u64 events;              /* emit() calls */
    lkl_u64 deferred;            /* findings held back by the event budget (reported by a later call, never dropped) */
    lkl_u64 word_lost, timer_late, mutex_lost, sem_owed, sem_granted;
    lkl_u64 max_age_ns;          /* the oldest armed sleep of the last call */
    lkl_u32 armed_now;           /* armed sleeps seen by the last call */
    lkl_u32 cursor, skip;        /* persistent sweep position: record-table bucket and chain index inside it */
    lkl_u32 age_hist[LKL_HOST_WD_AGE_BUCKETS];  /* armed sleeps of the last call by age bucket (all kinds, whatever the predicate) */
    lkl_u64 oldest_obj;          /* the oldest armed sleep of the last call: object, age, tid, wait kind (1 word32, 2 word64, 3 mutex, 4 sem), name */
    lkl_u64 oldest_age_ns;
    lkl_u32 oldest_tid, oldest_kind;
    char oldest_name[16];
    lkl_u64 sleeper_events;      /* ladder lines (5 s, 30 s, 120 s) emitted, cumulative */
};
struct lkl_host_wd_scan {
    lkl_u64 now_ns;              /* host time (the host_op_time clock) */
    lkl_u64 tsc_khz;             /* TSC kHz: cycles to ns */
    lkl_u32 min_ms;              /* report once a lost-wake sleep is this old (100) */
    lkl_u32 confirm;             /* consecutive visits a predicate-true WORD_LOST/MUTEX_LOST/SEM_OWED must survive (2) */
    lkl_u32 max_records;         /* thread records visited per call (0 = the whole table) */
    lkl_u32 max_events;          /* events emitted per call (0 = unlimited) */
    void (*emit)(const struct lkl_host_wd_event *e, void *arg);
    void *arg;
};
void lkl_host_wake_watch(const struct lkl_host_wd_scan *scan, struct lkl_host_wd_stats *stats);
/* Armed-sleep age buckets of the last lkl_host_wake_watch call: <100 ms, <1 s, <5 s, <30 s, >=30 s. */
lkl_u32 lkl_host_wd_age_bucket(lkl_u64 age_ns);

/* Every thread that has used the host layer (lock-free walk of the thread
 * records): fn(td, name, kthread, arg); name is NULL for unnamed threads.
 * A released record is skipped. Each callback runs with that thread's
 * PROC_LOCK held, so it must only copy/read native fields: do not log, sleep,
 * allocate, re-pin the same proc, or retain td/name after the callback.
 * The PS5 priority snapshot is the sole consumer. */
void lkl_host_threads_each(void (*fn)(void *td, const char *name, int kthread, void *arg), void *arg);

/* Read-only scheduler probe of one native thread (stall diagnostics only: lease-long-sched, wakewd-sched).  state/oncpu/tid/name come from the kabi; pri/base/cls/user and sel come from the
 * the target's LKL_TARGET_TD_*_OFF offsets (PS5 only) and are LKL_TD_PROBE_NONE elsewhere.  `sel` is the raw byte the scheduler keeps as the thread's
 * selected CPU (PS5_SCHEDULER_RE.md section 5, td+0x602): td_lastcpu's offset is not known in the tree, so the raw field is reported under its own name.  oncpu is td_oncpu (the host CPU while
 * state == 4, otherwise whatever the scheduler left there). */
#define LKL_TD_PROBE_NONE 0xffffffffu
struct lkl_host_td_probe {
    lkl_s32 state, oncpu, tid;
    lkl_u32 sel, pri, base, cls, user;
    char name[16];
};
/* Pins the thread by identity (like lkl_host_thread_runstate); -1 when it retired, else 0 with *o filled. */
int lkl_host_thread_probe(void *td, struct lkl_host_td_probe *o);
/* The registered threads that are on a host CPU right now (td_state == 4): fills up to `max` entries, returns how many there were in total (may exceed max). */
unsigned lkl_host_threads_running(struct lkl_host_td_probe *out, unsigned max);
/* "ps5: lease-long-wait": the wait (wmesg / lock name, kernel frames) of a long lease owner that is not on a CPU (PS5 pf builds, core/target/ps5/ps5_hostwait.c). */
void lkl_target_lease_wait_report(unsigned cpu, lkl_u64 owner);

/* Thread priority policy hook: NULL (every tier) = no policy.  A target that has one installs it before any LKL kthread or endpoint runs (the PS5 INIT, LKL_PRI_ELEVATE != 0).  Called on the
 * thread itself: role LKL_PRI_ROLE_KTHREAD once at the start of every LKL kthread; LKL_PRI_ROLE_ENTRY at every endpoint entry that runs Linux (syscall / fault through vec_handle, before the
 * entry frame): returns 1 when it lent the thread a better priority, which the caller must end with LKL_PRI_ROLE_LEAVE after the frame returned (on every path that continues running the
 * thread), 0 when nothing was done (then no LEAVE).  The hook must be callable in any thread context, take no sleeping lock and never call back into Linux. */
#define LKL_PRI_ROLE_KTHREAD 0
#define LKL_PRI_ROLE_ENTRY 1
#define LKL_PRI_ROLE_LEAVE 2
#define LKL_PRI_ROLE_DYING 4    /* HALT / DEAD sweep (proc_dead_sweep), with the process lock held: `td` is the FIRST thread of a process that is about to be SIGKILLed; the policy may make its threads able to run and die.  Never returns 1, no LEAVE. */
#define LKL_PRI_ROLE_YIELD 5    /* the calling endpoint thread's guest called sched_yield (the fast answer, or after the ordinary entry and its LEAVE): the policy may give the host CPU to a thread queued for it.  Outside any entry frame, no lock held.  Never returns 1. */
#define LKL_PRI_ROLE_LEAK 3     /* at the START of an entry whose thread record still says it lent itself a priority during the previous entry (kt->pri_slept): LEAVE was missed; the policy ends the lend and counts it (never returns 1) */
extern int (*lkl_host_pri_hook)(void *td, int role);
/* Native reprioritization, installed by the target at INIT (PS5) or by the
 * FreeBSD loader's reserved kimport at BOOT.  The proc layer passes the
 * endpoint's native identity; a cached td alone is NOT a lifetime pin
 * (SIGKILL can bypass vec EXIT).  FreeBSD resolves tid/pid with tdfind;
 * PS5 applies only on the target's own thread.  Called only on changes,
 * outside Linux scheduler locks. */
extern unsigned int (*lkl_host_pri_apply)(void *td, lkl_u32 native_tid,
					 lkl_s32 native_pid,
					 struct lkl_host_priority *priority);
extern unsigned int lkl_host_pri_remote;
unsigned int lkl_proc_guest_priority_apply(void *handle, lkl_u64 generation,
					    struct lkl_host_priority *priority);

/* Scheduler introspection for the stranded-endpoint watch (core/entry/eptwatch.c; PS5 core/target/ps5/ps5_pri.c installs both at INIT, NULL = none).  Plain reads of the Sony scheduler's
 * own words, no lock but the caller's pin of the thread (the native process lock): nothing here writes, sleeps or calls a scheduler entry except the lock-free admission predicate.
 *  td_sched_read: the thread's own scheduling state: pri/base/user priorities, class, the priority it was queued with (`qpri`), its CPU (`runq_cpu`: the pinned CPU when `pin` != 0, else the last), the pin
 *  count, the RR slice counter, the scheduler hint byte (td+0x108: bit 1 slice ended, bit 2 sibling busy) and the reschedule byte (td+0xe6 bit 0 NEEDRESCHED), the CPU-mode words, and three CPU
 *  masks (bit c = CPU c): `cpuset` (what the kernel's set allows), `gate` (the core's model of the CPU-mode gate, 0 = a class it does not model), `admit` (CPUs where Sony's own admission predicate says yes
 *  for this thread right now; the chooser also requires `cpuset`, or `runq_cpu` for a pinned thread).
 *  rq_cpu_read: the per-CPU scheduler words of CPU `cpu` (0 <= cpu < LKL_HOST_RQ_CPUS): the thread it runs (`cur`, a pointer VALUE only: never dereference it, a thread slab can be returned), the
 *  running priority, the coalesced-IPI pending byte, the outstanding selection (`outstanding`: a thread another CPU's add path chose for this CPU), the eligibility summary and the eligibility word that holds
 *  priority `pri` (bit p%64: some queued thread at that priority may run on this CPU).  Returns 0, -1 for a CPU the model does not have. */
#define LKL_HOST_RQ_CPUS 16
struct lkl_host_td_sched {
	lkl_u32 pri, base, user, cls, qpri;
	lkl_u32 runq_cpu, pin, slice, sched_bits, nr_byte;
	lkl_u32 cm_class, cm_flags;
	lkl_s32 cm_ovr;
	lkl_u64 cpuset, gate, admit;
};
struct lkl_host_rq_cpu {
	lkl_u64 cur, outstanding, summary, bits;
	lkl_u32 cur_pri, pending;
};
extern int (*lkl_host_td_sched_read)(void *td, struct lkl_host_td_sched *out);
extern int (*lkl_host_rq_cpu_read)(unsigned cpu, unsigned pri, struct lkl_host_rq_cpu *out);

/* The creation observer (a diagnostic, default off: a target installs it only under LKL_PRI_BORN, PS5 core/target/ps5/ps5_pri.c): the proc layer calls it for every new endpoint thread, twice, with the CREATING thread's td and the
 * NEW thread's td: stage 0 right after the new td took its fields from the creator / from fork1 (cookie 0, the return value is the observer's cookie), stage 1 after the scheduler was told and just before the thread is made
 * runnable (the cookie of stage 0; the return value is ignored).  `path`: LKL_BORN_FORK1 a process main thread (the creator is the lkl-spawn kthread), LKL_BORN_THREAD a clone thread (the creator is the creating guest thread).
 * Stage 1 holds the child's native process and scheduler locks, so neither stage may sleep or take a sleepable lock. NULL (the default and FreeBSD tier) = nothing. */
#define LKL_BORN_FORK1 1
#define LKL_BORN_THREAD 2
/* CPU placement policy (PS5 Game CPU set; NULL = none): the host layer calls it once for every LKL kthread, first thing it runs on the
 * thread itself (LKL_CPU_ROLE_KTHREAD, `name` = the kthread's name: "lkl-irq" the anchor, "lkl-task" every other kernel task), and the proc layer once for every new endpoint thread, after the
 * scheduler was told and just before the thread is made runnable (LKL_CPU_ROLE_FORK1 the main thread of a new process, LKL_CPU_ROLE_THREAD a clone thread; `td` = the NEW thread, name NULL): a
 * native thread inherits its creator's cpuset (sched_fork_thread), so endpoint calls make no kernel call (they count the set and mark the thread as a title's) and must not sleep: they run under
 * the child's native process and scheduler locks.
 * The kthread call has no locks held and may sleep. No call fails thread creation or enters Linux. */
#define LKL_CPU_ROLE_KTHREAD 0
#define LKL_CPU_ROLE_FORK1 1
#define LKL_CPU_ROLE_THREAD 2
extern int (*lkl_host_cpu_hook)(int role, void *td, const char *name);
/* How many RAMMAP windows (guest RAM mapped into an app's address space) are live: the gpu device holds a guest's DETACH/UNREF of an in-place resource after its server connection was lost while any is (fail closed: the
 * guest must not reuse pages a stuck server may still map).  NULL = no such windows (the default and the FreeBSD tier). */
extern int (*lkl_host_ram_exports_live)(void);
/* Bytes of guest RAM the GPU server may map (guest-page storage, Venus guest-memory blobs, pool chunks: docs/PS5_GPU_GUEST_MEMORY.md): the gpu device adds them when the server accepted them and
 * removes them only on its proof that it no longer maps them.  It outlives the device: the target releases no guest RAM and HALT refuses while it is nonzero.  Atomic access only. */
extern lkl_u64 lkl_host_gpu_guest_bytes;
/* 1 while the process that donated the guest's RAM is inside its process_exit handler, which waits for HALT (ps5_exit.c).  Only that process can map the donation, and the GPU server is part of it:
 * its threads are gone, so no request is ever answered again, and its mappings go before the kernel frees the donated memory.  Atomic access only. */
extern lkl_u32 lkl_host_donor_exiting;
extern unsigned long long (*lkl_host_born_hook)(int path, void *creator_td, void *child_td, unsigned long long cookie);

/* ---- log ring ------------------------------------------------------------------ */

/* Drain: `*cursor` is 0 on the first call, then the value left by the previous
 * call.  Copies whole entries into buf (kernel pointer), returns bytes copied.
 * *lost_bytes = upper bound of bytes overwritten before they were read. */
lkl_u32 lkl_host_log_read(lkl_u64 *cursor, void *buf, lkl_u32 buf_len, lkl_u32 *lost_bytes);
void lkl_host_log_write(const char *s, int len);     /* any context, wait-free */
/* The XSAVE image of a user thread: bytes (512 = FXSAVE only) and enabled feature mask, read from the CPU once.  Any context. */
void host_xstate_image(lkl_u32 *size, lkl_u64 *features);
#if LKL_TARGET_PF
void lkl_host_pf_log_write(const char *s, int len);
lkl_u32 lkl_host_pf_log_read(lkl_u64 *cursor, void *buf, lkl_u32 buf_len, lkl_u32 *lost_bytes);
#endif

/* ---- counters (LIFECYCLE / SNAPSHOT) ---------------------------------------------- */

struct lkl_host_stats {
    lkl_u32 nkthread;           /* LKL kthreads alive (anchor included) */
    lkl_u32 ncallout;           /* armed timer callouts */
    lkl_u32 nparked;            /* threads parked by lkl_host_dead() with no unwind target */
    lkl_u32 nwaiters;           /* threads asleep in host waits */
    lkl_u64 ram_wired_bytes;    /* frames still owned */
    lkl_u64 log_dropped;        /* entries lost by lapping */
    lkl_u32 ntask_stack;        /* task stacks handed out, not yet freed (fini refuses while != 0) */
    lkl_u32 nobject;            /* live host-op allocations (sem/mutex/tls key/mem_alloc) */
    lkl_u32 reclaimed;          /* objects the LAST lkl_host_fini() reclaimed (abandoned by DEAD; 0 after a clean HALT) */
    lkl_u32 reserved;
};
void lkl_host_stats(struct lkl_host_stats *out);
/* Native threads a failed lkl_host_init (LKL_EBUSY) still has outstanding while the host layer stays pinned (valid with the host down); 0 when nothing is pinned. */
lkl_u32 lkl_host_pinned_threads(void);
/* Existing clockevent counters; lock-free read only.  Does not arm timers. */
void lkl_host_timer_counts(lkl_u64 *set, lkl_u64 *callout, lkl_u64 *run);


/* M_LKL allocations still outstanding at the end of the last lkl_host_fini() when LKL_HOST_CFG_ALLOC_AUDIT was set (each was
 * logged as a "core: LEAK ..." ring line; see host_internal.h); 0 when the audit was off. */
lkl_u32 lkl_host_alloc_leaks(void);

/* Reserve LKL RAM (frames + KVA) of exactly `bytes` before lkl_start_kernel; the kernel's own shmem_init then finds it in place.  0, LKL_ENOMEM
 * (everything released: BOOT can fail cleanly, no DEAD), or LKL_EBUSY (already reserved). */
int lkl_host_ram_reserve(lkl_u64 bytes);

/* Time the LAST lkl_host_shmem_init() spent in page_block_alloc (BSD contiguous-page allocation; a fragmented 11.4 pays a
 * physical-memory scan per call, see host_mem.c).  calls = allocation calls (1 MiB chunks, then 16 KiB blocks), slow = calls
 * over 10 ms, max_ns = the slowest.  Reported by SNAPSHOT core (ram_alloc_*) so a slow BOOT is diagnosable without a dump. */
struct lkl_host_ram_stats {
    lkl_u64 alloc_ns, max_ns, calls, slow;
    lkl_u64 single_groups;      /* 16 KiB groups that had to be built from four 4 KiB pages (no contiguous block was available) */
};
void lkl_host_ram_stats(struct lkl_host_ram_stats *out);

/* The guest's lazy kernel-alias unmap (host ops munmap_lazy / tlb_flush_kernel, LKL_TARGET_KMAP targets; host_mem.c): lazy_pages = pages unmapped with the all-CPU invalidate left to a flush, flush_ops = tlb_flush_kernel calls,
 * flush_hits = those that found pages still owing a flush, flush_pages = such pages invalidated, flush_ext = invalidations issued for them (neighbouring pages share one), forced = flushes the host made itself because a
 * pending page was about to be mapped again (0 while Linux flushes before it reuses an address), flush_ns = time spent in the hits. */
struct lkl_host_kmap_stats {
    lkl_u64 lazy_pages, flush_ops, flush_hits, flush_pages, flush_ext, forced, flush_ns;
};
void lkl_host_kmap_stats(struct lkl_host_kmap_stats *out);

/* Stack watermark (plan 4.4).  With LKL_HOST_CFG_STACK_PAINT every LKL kthread
 * paints the unused part of its kernel stack at start.  Returns the deepest
 * stack use in bytes over all live kthreads and all kthreads that exited since
 * lkl_host_init(); *stack_bytes = the size of one kthread stack.  0 when
 * painting is off. */
unsigned long lkl_host_stack_high_water(unsigned long *stack_bytes);

/* ---- per-external-task LKL stacks (plan 4.4) ------------------------------------
 *
 * Each external task runs its LKL calls on a dedicated stack: Linux depth plus
 * IRQ work on the lease holder's stack exceeds a 16 KiB kstack.  The stack is
 * kernel virtual memory (kva_alloc) backed by wired 16 KiB blocks
 * (page_block_alloc, the same unit as LKL RAM); the page below `base` is a
 * guard page that stays UNMAPPED, so running off the bottom faults instead of
 * silently corrupting a neighbour.  (A kernel-mode overflow fault pushes onto the
 * overflowed stack and ends in a double fault: not containable, plan 5 item 3 -
 * the guard turns silent corruption into a loud panic.)  The usable range is
 * [base, base+size); the top is base+size (16-byte aligned) for
 * lkl_call_on_stack().  A small pool recycles freed stacks.  Sleepable context. */
struct lkl_host_stack {
    lkl_u64 base;               /* lowest usable address; guard page is [base-4096, base) */
    lkl_u64 size;               /* usable bytes (multiple of 16 KiB) */
    void   *priv;               /* host bookkeeping, opaque */
};
int  lkl_host_stack_alloc(struct lkl_host_stack *s);      /* 0 or LKL_ENOMEM */
void lkl_host_stack_free(struct lkl_host_stack *s);       /* records the high-water, then pools/frees */
lkl_u32 lkl_host_stack_abandon(void);                    /* HALT only, after the proc layer is stopped: stacks still counted as handed out are leaked accounting; forget them (returns the count) so lkl_host_fini can complete */
/* Fold the current use of a live task stack into the task-stack high water. */
void lkl_host_stack_note(const struct lkl_host_stack *s);
/* Deepest task-stack use in bytes since lkl_host_init (needs LKL_HOST_CFG_STACK_PAINT);
 * *stack_bytes = usable size of one task stack. */
unsigned long lkl_host_task_stack_high_water(unsigned long *stack_bytes);

/* Low-level pattern helpers: paint [lo, lo+size) / count bytes still painted
 * from `lo` upward. */
void lkl_host_stack_paint(void *lo, unsigned long size);
unsigned long lkl_host_stack_untouched(const void *lo, unsigned long size);

#endif /* LKL_HOST_H */
