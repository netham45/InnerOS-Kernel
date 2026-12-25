/*
 * proc_internal.h - shared internals of core/proc (not a contract).  Freestanding; the same sources are
 * compiled with -DLKL_PROC_TEST into core/proc/test with mock imports and a mock external-task API.
 */
#ifndef LKL_PROC_INTERNAL_H
#define LKL_PROC_INTERNAL_H

#include "lkl_target.h"
#include "lkl_proc.h"
#include "ext_task_if.h"
#include "../vec/vec_internal.h"
#include "../vec/ext_user_if.h"
#include "../vec/vec_trace.h"
#include "lkl_host.h"
#include "../mm/lkl_mm.h"

/* FreeBSD constants identical on 11.4 and 14.4 (sys/unistd.h, sys/wait.h, sys/signal.h, sys/errno.h). */
#define P_RFPROC     (1u << 4)
#define P_RFCFDG     (1u << 12)
#define P_RFSTOPPED  (1u << 17)
#define P_WALL_IDTYPE 7              /* idtype_t P_ALL (Solaris-synchronised value) */
#define P_PID_IDTYPE  0              /* idtype_t P_PID */
#define P_WEXITED    16
#define P_WNOWAIT    8               /* poll only: the zombie stays (sys/wait.h:82 / :83) */
#define P_ECHILD     10
#define P_EINTR      4
#define P_ERESTART   (-1)
#define P_SIGKILL    9
#define P_SIGCHLD    20
#define P_SIGSTOP    17
#define P_SIGRTMAX   126
#define P_SRQ_BORING 0
#define P_SINGLE_EXIT_MODE 1         /* thread_single(p, SINGLE_EXIT): sys/proc.h:796 / :938 */

/* Linux clone flags (lifecycle.flags of NEW_THREAD / FORK_CHILD). */
#define LNX_CLONE_VM      0x00000100ull
#define LNX_CLONE_VFORK   0x00004000ull
#define LNX_CLONE_THREAD  0x00010000ull

enum ep_state { EP_NEW = 0, EP_QUEUED, EP_FORKED, EP_RUNNING, EP_EXITED, EP_FAILED };

/* One per BSD process (p_emuldata). */
struct lkl_eproc {
    struct lkl_eproc *next;             /* live list (g.live) */
    void   *proc;                       /* struct proc * */
    lkl_s32 bsd_pid;
    lkl_u32 forked;                     /* fork1 succeeded: a reap token was posted (never read by the creator: pr may be freed by then) */
    lkl_u32 runnable_set;               /* do_fork stored 1 right before it made the child runnable (child start asserts it) */
    lkl_u32 nthreads;                   /* Linux-endpoint threads attached (g.lock) */
    struct lkl_vmproj *vp;              /* the process' vmspace projector (replaced by exec) */
    char    comm[20];                   /* cached p_comm / vmspace identity: SNAPSHOT never touches BSD process memory */
    lkl_u64 vmspace_id;
    lkl_u32 reaped;                     /* BSD process reaped (g.lock) */
    lkl_u32 orphans;                    /* endpoints of this (dead) process still being driven (accounting; the record's lifetime is refs) */
    lkl_u32 refs;                       /* g.lock.  1 = the record itself (the creator until fork1 succeeded, then the reaper: dropped at the end of reap_finish) + 1 per
                                         * LINKED endpoint (proc_ep_link; dropped by the endpoint's final proc_ep_put).  The record and its projector are freed when it
                                         * reaches 0: an endpoint - a thread still starting included - can never see its process record freed under it. */
    lkl_u64 exec_gen;                   /* in-place execs so far */
    lkl_u64 ph_start, ph_end;           /* the placeholder entry of the current vmspace */
    lkl_u64 initial_resident;           /* pmap resident count right after the current projector attached */
    struct lkl_endpoint *eps;           /* endpoint records (threads) of this process still alive (g.lock) */
    struct lkl_vmproj *vp_old;          /* previous projector Linux had not released yet at exec: retried at reap */
};

#define LKL_EP_MAGIC 0x45505f4cu         /* "L_PE": struct lkl_endpoint.magic while the endpoint is live */
/* One per Linux task = one BSD thread (td_emuldata = &kt). */
struct lkl_endpoint {
    struct lkl_endpoint *qnext;         /* lkl-spawn request queue */
    struct lkl_endpoint *enext;         /* pr->eps list (g.lock) */
    struct lkl_endpoint *onext;         /* orphan queue */
    lkl_u32 orphan_unbound;             /* the Linux task was already unbound (thread_detach): bind, don't adopt */
#ifdef LKL_SMP
    lkl_u32 priority_retired;           /* skip deferred priority lookup, not reaping (g.lock) */
#endif
    struct lkl_endpoint *knext;         /* lkl-sig queue (lock-free stack) */
    struct lkl_endpoint *kick_next;     /* lkl-sig native wake queue */
    lkl_u32 kick_queued;
    lkl_u32 bsd_tid;                    /* captured while the newborn td is owned */
    lkl_u32 linked;                     /* on pr->eps */
    lkl_u32 pr_ref;                     /* holds a reference on pr (taken by proc_ep_link, dropped by the final proc_ep_put) */
    lkl_u32 kill_queued;                /* a Linux SIGKILL for this task's group was requested (once) */
    struct lkl_eproc *pr;
    void   *handle;                     /* struct lkl_external_task * of this task */
#ifdef LKL_SMP
    lkl_u64 handle_generation;          /* immutable; rejects a recycled Linux handle address */
#endif
    void   *owner;                      /* handle whose pending lifecycle record is committed at start */
    void   *td;                         /* the BSD thread */
    lkl_s32 linux_pid;
    lkl_u32 state;                      /* enum ep_state */
    lkl_u32 refs;                       /* creator + running thread */
    lkl_u32 magic;                      /* LKL_EP_MAGIC while allocated and referenced; cleared before the free: a put on freed/recycled memory is caught */
    lkl_s32 error;                      /* creation result (FreeBSD errno), valid after done */
    lkl_u32 spawn_failed;               /* spawn_fail ran (fork1 never succeeded): no child exists and the creator owns pr.  Lives in the endpoint, which the creator still references: pr may already be reaped and freed once a child existed */
    int     action;                     /* lifecycle action committed at start */
    int     is_thread;                  /* NEW_THREAD: joins an existing process */
    char    comm[20];
    struct lkl_vec_regs regs;           /* start registers */
    struct lkl_ktask kt;                /* td->td_emuldata */
    struct lkl_task_stack *stack;       /* kt's, Linux's memory; NULL once given back */
    void   *done;                       /* host sem: creator sleeps until started/failed */
};

/* A Linux task handle that still has to be released after Linux reaps the task. */
struct handle_rec {
    struct handle_rec *next;
    lkl_s32 linux_pid;
    void *handle;
};

#define PROC_SPARES 8u                  /* pre-forked stopped children kept ready (proc_core.c spare_*): process creation takes one instead of waiting in fork1 for host pages */
#define PROC_EXITED_MAX 256u            /* reaped-but-unWAITed spawn children kept (oldest dropped): see proc_launcher_drain */

struct proc_global {
    struct lkl_host_operations *ops;
    void   *vec;
    void  (*vec_inc)(void);
    void  (*vec_dec)(void);
    void  (*on_pid1_exit)(const struct lkl_proc_pid1_exit *info);
    void   *cred;                       /* BOOT credentials (crhold), NULL = inherit */
    int     ready;
    lkl_u32 vcpus;                      /* lkl_proc_cfg.vcpus: the CPUs the guest reports (>= 1) */
    void   *lock;                       /* BSD MTX_DEF (proc_lock/proc_unlock; never a host mutex - DEAD unwinds those): queues, lists, counters below */
    void   *spawn_sem, *reap_sem, *release_sem, *kill_sem;
    lkl_thread_t spawn_tid, reap_tid, release_tid, kill_tid;
    void   *orphan_sem;
    lkl_thread_t orphan_tid;
    struct lkl_endpoint *orphan_head, *orphan_tail;
    lkl_u32 norphans;                   /* queued + in progress (atomic) */
    lkl_s32 orphan_busy;
    int   (*spawn_prepare)(void *child, lkl_u32 flags);
    struct lkl_endpoint *kill_head;     /* lock-free stack of endpoints whose group needs a Linux SIGKILL (lkl-sig) */
    struct lkl_endpoint *kick_head;     /* lock-free native wake stack (lkl-sig) */
    void   *kick_callout;               /* moves the wakeup out of Linux spinlock context */
    lkl_u32 kick_open, kick_users;      /* close admission before draining the callout */
    struct lkl_endpoint *q_head, *q_tail;
    int spawning;                       /* dequeued fork in progress, guarded by g.lock */
    struct lkl_eproc *live;
    struct handle_rec *handles;         /* handles awaiting the Linux reap */
    struct handle_rec *release_q;       /* handles Linux reaped, waiting for the lkl-handle kthread */
    lkl_u32 nlive;
    lkl_u64 pmap_base;                  /* pmap resident count of a fresh vmspace (page-table root), set by the first attach */
    lkl_u32 pmap_base_set;
    struct handle_rec *release_busy;    /* reaped by Linux but its task is still bound to an endpoint: released by the unbind event */
    lkl_u32 unbind_gen;                 /* bumped by every endpoint unbind after exit (g.lock) */
    lkl_u32 reap_running;               /* the lkl-reap kthread is inside reap_main (atomic) */
    int     stopping;
    int     nocld_logged;                   /* do_fork: the kproc sigacts flag recurrence was logged */
    void   *wait_mtx;                   /* a BSD mutex: interlock of the WAIT sleep (wakeup channel exit_gen) */
    lkl_u32 exit_gen;                   /* bumped (under wait_mtx) by every Linux EXIT and every BSD reap */
    lkl_s32 init_exited;                /* PID 1 reported EXIT or was killed from the FreeBSD side (g.lock) */
    void   *init_handle;                /* PID 1 */
    void   *launcher;                   /* Linux launcher task handle (no endpoint) */
    void   *launcher_lock;              /* host mutex: launcher binding is exclusive */
    lkl_u32 drain_req;                  /* atomic: the lkl-handle kthread must reap the launcher's zombies (proc_launcher_drain) */
    struct { lkl_s32 pid, status; } exited[PROC_EXITED_MAX];   /* launcher children already reaped, not yet WAITed (g.lock) */
    lkl_u32 exited_head, exited_n;      /* oldest entry, count */
    /* Pre-forked children (docs/PS5_DISK_STALL.md): fork1 results that no endpoint owns yet, parked RFSTOPPED, made by the lkl-fork kthread and taken by do_fork.  g.lock unless noted. */
    void   *spare_p[PROC_SPARES];       /* struct proc * of each parked child */
    lkl_u32 nspare;
    lkl_u32 spare_closed;               /* fini / dead sweep: no new spare is parked, the parked ones are disposed */
    lkl_u32 nstray;                     /* children disposed (made to exit) and not yet reaped: the reaper waits for them like for a live process */
    lkl_u32 signals_ready;              /* atomic: the kproc catches signals (spawn_main did it once), fork1 may run on any kproc thread */
    void   *fork_sem, *fork_gate;       /* wake the lkl-fork kthread / one fork1 at a time (the PASID table is read by fork1 and given back before the next) */
    lkl_thread_t fork_tid;
    lkl_u64 spare_hit, spare_miss, spare_made, spare_disposed;      /* atomics */
    struct lkl_proc_stats st;
};
extern struct proc_global proc_g VEC_HIDDEN;
#define PST(f) __atomic_add_fetch(&proc_g.st.f, 1, __ATOMIC_RELAXED)
#define PHOST (proc_g.ops)
#define PROC_SBT_10MS 42949673ll        /* sbintime_t: 10 ms */

#if LKL_NATIVE_VM_RETRY
/* 1+2+...+1024 ms = 2047 ms maximum per native creation.  Neither caller
 * holds a Linux CPU token, the control lock, or a BSD proc/map lock here. */
static inline void proc_native_vm_retry_pause(unsigned ms)
{
    (void)VI->pause_sbt("lklvm", (PROC_SBT_10MS / 10) * ms, 0, 0);
}
#endif

/* proc_core.c */
void *proc_alloc(unsigned long n) VEC_HIDDEN;                 /* zeroed host mem; NULL on failure */
void  proc_free(void *p) VEC_HIDDEN;
void  proc_ep_put(struct lkl_endpoint *ep) VEC_HIDDEN;        /* drop one reference, free at 0 */
void  proc_ep_wait_done(struct lkl_endpoint *ep) VEC_HIDDEN;  /* creator: wait for the child's start/failure report (state >= EP_RUNNING); a wake without it is logged and re-waited */
struct lkl_endpoint *proc_ep_new(void *handle, void *owner, int action, const struct lkl_vec_regs *regs,
                                 const char *comm, int is_thread) VEC_HIDDEN;   /* refs = 2; stack + done allocated */
int   proc_handle_add(int linux_pid, void *handle) VEC_HIDDEN;      /* 0, or -1 (no memory: the handle then leaks until RESET); register BEFORE the task can exit */
void  proc_handle_forget(void *handle) VEC_HIDDEN;
void  proc_ep_link(struct lkl_eproc *pr, struct lkl_endpoint *ep) VEC_HIDDEN;      /* onto pr->eps */
void  proc_ep_unlink(struct lkl_endpoint *ep) VEC_HIDDEN;
void  proc_kill_task(struct lkl_ktask *kt) VEC_HIDDEN;
void  proc_kick_notifier(void *opaque) VEC_HIDDEN;
void  proc_thread_detach(void *td, struct lkl_ktask *kt) VEC_HIDDEN;   /* vec_ops->thread_detach */
void  proc_orphan_queue(struct lkl_endpoint *ep, int unbound) VEC_HIDDEN;      /* vec_ops->kill_task: queue to the lkl-sig kthread */
const struct lkl_vec_ops *proc_vec_ops(void) VEC_HIDDEN;
void  proc_unbind_event(void) VEC_HIDDEN;                     /* an exited endpoint unbound its Linux task: retry parked releases */
void  proc_bump_exit_gen(void) VEC_HIDDEN;                    /* wake WAIT sleepers */
void  proc_pr_put(struct lkl_eproc *pr) VEC_HIDDEN;           /* drop one reference; the last one destroys the projectors and frees the record */
void  proc_vp_drop(struct lkl_eproc *pr) VEC_HIDDEN;          /* detach + destroy the process' projectors */
void  proc_pf_cursor_slice(lkl_u32 total, lkl_u32 *cursor, lkl_u32 cap, lkl_u32 *start, lkl_u32 *n) VEC_HIDDEN;   /* profiler's rotating endpoint cursor */
void  proc_vp_retire_old(struct lkl_vmproj **slot) VEC_HIDDEN; /* same for one slot; *slot kept when still busy */
/* g.lock and the other BSD mutexes of this module. */
void *proc_mtx_alloc(const char *name) VEC_HIDDEN;      /* zeroed sizeof_mtx storage + mtx_init MTX_DEF; NULL on ENOMEM */
void  proc_mtx_free(void *m) VEC_HIDDEN;                 /* NULL-safe */
void  proc_lock(void) VEC_HIDDEN;
void  proc_unlock(void) VEC_HIDDEN;

/* BSD mutex helpers (the proc lock, via kabi). */
void  proc_plock(void *proc) VEC_HIDDEN;
void  proc_punlock(void *proc) VEC_HIDDEN;

/* proc_start.c: the child side. Declared void(*)(void *) for cpu_fork_kthread_handler; the real call passes
 * (arg, trapframe). */
void lkl_endpoint_start(void *arg, void *frame);
void lkl_thread_start(void *arg, void *frame);               /* proc_thread.c */
int  proc_frame_init(struct lkl_endpoint *ep, void *td) VEC_HIDDEN;
void proc_sig_dummy(int sig) VEC_HIDDEN;
enum proc_start_stage {
    PS_VM = 1, PS_SIGNALS, PS_REGS, PS_BIND, PS_ATTACH, PS_XSTATE,
    PS_ABI, PS_NOTIFIER, PS_COMMIT, PS_INJECT, PS_FORK1,
    /* steps that only the LKL_PROC_STEPS counters name (proc_step_note): the creator-side allocations, thread creation, the three parts of PS_VM, a start refused by DEAD, the first trapframe, other spawn refusals */
    PS_EP_PR, PS_EP_REC, PS_EP_SEM, PS_EP_STACK, PS_EP_KTASK, PS_THR_ALLOC, PS_VM_EXEC, PS_VM_INSERT, PS_VM_PROJ, PS_START_DEAD, PS_FRAME, PS_FORK_OTHER,
};
/* LKL_PROC_STEPS (default off): count one failed creation step and snapshot the live counts; the inline wrappers are constant-false no-ops (nothing is called, nothing is linked) while the knob is off.
 * Counts into memory only, never prints (fork path). */
void proc_step_note_impl(unsigned step, int error) VEC_HIDDEN;
void proc_step_fork1_impl(lkl_u64 t0, int error) VEC_HIDDEN;
void proc_step_asked_impl(int is_thread) VEC_HIDDEN;
static inline void proc_step_note(unsigned step, int error) { if (LKL_TARGET_PROC_STEPS) proc_step_note_impl(step, error); }
static inline lkl_u64 proc_step_tsc(void) { return LKL_TARGET_PROC_STEPS ? __builtin_ia32_rdtsc() : 0; }                 /* start of a timed fork1 */
static inline void proc_step_fork1(lkl_u64 t0, int error) { if (LKL_TARGET_PROC_STEPS) proc_step_fork1_impl(t0, error); }  /* fork1 returned: duration + failure note */
static inline void proc_step_asked(int is_thread) { if (LKL_TARGET_PROC_STEPS) proc_step_asked_impl(is_thread); }
#if LKL_CORE_TEST
int proc_start_failed(unsigned stage, int error) VEC_HIDDEN;
lkl_u32 proc_start_failure(void) VEC_HIDDEN;
#else
static inline int proc_start_failed(unsigned stage, int error)
{
    proc_step_note(stage, error);
    return error;
}
#endif
/* Bind the task to the calling thread and publish it: bind, attach vmspace, xstate ops (CPU lease held), kick
 * notifier, lifecycle_started(owner).  *bound set once bound.  Returns 0 or a FreeBSD errno. */
int  proc_publish(struct lkl_endpoint *ep, struct lkl_vmproj *vp, int *bound) VEC_HIDDEN;
/* Prepare inherited catchable dispositions once on the kproc; each child catches SIGCHLD after fork1. */
int  proc_catch_signals(void *td, int child_only) VEC_HIDDEN;
int  proc_new_vmspace(struct lkl_eproc *pr, void *proc, struct lkl_vmproj **vp_out) VEC_HIDDEN;
/* Sony's PASID table (core/target/ps5/ps5_pasid.c; the weak references are null wherever that file is not linked).  lkl_target_pasid_free: free PASIDs, -1 = unknown.
 * lkl_target_vmspace_pasid_drop: give the PASID bound to a vmspace back, returns it (0 = none).  proc_start.c explains why a vmspace this layer makes holds none. */
#if LKL_NATIVE_VM_RETRY
extern int      lkl_target_pasid_free(void) __attribute__((weak, visibility("hidden")));
extern unsigned lkl_target_vmspace_pasid_drop(void *vmspace) __attribute__((weak, visibility("hidden")));
int  proc_pasid_wait(void) VEC_HIDDEN;                          /* 0 = a PASID is free (or unknowable), ENOMEM = none after a bounded wait */
void proc_pasid_drop(void *vmspace) VEC_HIDDEN;                 /* give the PASID of a vmspace this layer just got from Sony back (counted) */
#else
static inline int proc_pasid_wait(void) { return 0; }
static inline void proc_pasid_drop(void *vmspace) { (void)vmspace; }
#endif
void proc_note_attached(struct lkl_eproc *pr, struct lkl_vmproj *vp) VEC_HIDDEN;   /* snapshot bookkeeping */   /* vmspace_exec + placeholder + vmproj */


/* proc_exit.c: the vec lifecycle hook and EXIT */
int  proc_lifecycle(void *td, struct lkl_ktask *kt, long action, struct lkl_vec_regs *regs) VEC_HIDDEN;
void proc_ep_release_resources(struct lkl_endpoint *ep) VEC_HIDDEN;
int  proc_call_nounwind(void (*fn)(void *), void *arg) VEC_HIDDEN;   /* 1 = fn completed, 0 = unwound by DEAD (partial) */
static inline struct lkl_endpoint *proc_ep_of_kt(struct lkl_ktask *kt)
{
    return (struct lkl_endpoint *)((u8 *)kt - __builtin_offsetof(struct lkl_endpoint, kt));
}
/* Fault injection of the native thread / process creation path (LKL_CORE_TEST blobs only; compiled out of production: the macro is the constant 0).
 * Steps are LKL_TEST_PROCFAIL_* (lkl_core_test_abi.h); armed through LKL_CTL_TEST_PROCFAIL. */
#if LKL_CORE_TEST
int  proc_inject_hit(unsigned step) VEC_HIDDEN;      /* 1: fail this event now (one armed event consumed) */
#define PROC_INJECT(step) proc_inject_hit(step)
#else
#define PROC_INJECT(step) 0
#endif
#define PI_THREAD_ALLOC   1u
#define PI_THREAD_START   2u
#define PI_THREAD_PUBLISH 3u
#define PI_FORK_CREATE    4u
#define PI_FORK1          5u
#define PI_PROC_PUBLISH   6u

/* proc_thread.c / proc_fork.c / proc_exec.c: lifecycle action handlers, called on the task's own BSD thread */
int  proc_new_thread(void *td, struct lkl_endpoint *parent, struct lkl_vec_regs *regs) VEC_HIDDEN;
int  proc_fork_child(void *td, struct lkl_endpoint *parent, struct lkl_vec_regs *regs) VEC_HIDDEN;   /* LKL_VEC_* */
int  proc_exec_inplace(void *td, struct lkl_endpoint *ep, struct lkl_vec_regs *regs) VEC_HIDDEN;

/* proc_xstate.c */
extern const struct lkl_et_xstate_ops proc_xstate_ops VEC_HIDDEN;
void proc_cpu_register(void) VEC_HIDDEN;                       /* getcpu / sched_setaffinity host view (asm/vcpu.h) */
void proc_membarrier_register(void) VEC_HIDDEN;                /* membarrier(2) host barrier (optional smp_rendezvous import) */
void proc_cputime_register(void) VEC_HIDDEN;                    /* the native user-time sampler of the kernel's CPU-time timer poll */
void proc_ldt_register(void) VEC_HIDDEN;                        /* the LDT transport (modify_ldt projection) */

/* proc_umh.c: usermode helpers as native endpoints */
void proc_umh_prepare(void *init) VEC_HIDDEN;                 /* init is bound to the caller: clone the umh launcher from it */
void proc_umh_start(void) VEC_HIDDEN;                          /* PID 1 runs: serving thread + launch ops */
void proc_umh_event(void) VEC_HIDDEN;                          /* an endpoint exited: reap umh helpers */
int  proc_umh_stop(void) VEC_HIDDEN;                           /* fini: 0, or 1 = the thread could not be joined */

/* proc_spawn.c */
int  proc_launcher_kill_task(void *task, int wait_status) VEC_HIDDEN;
void proc_launcher_drain(void) VEC_HIDDEN;                    /* reap the launcher's zombies into proc_g.exited (lkl-handle kthread) */

static inline void *proc_td_lockword(void *td)
{
    return (u8 *)FLDPTR(td, VK->thread_td_lock) + VK->mtx_mtx_lock;
}

#endif
