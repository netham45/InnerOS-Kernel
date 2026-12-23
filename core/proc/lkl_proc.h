/*
 * lkl_proc.h - Linux process endpoints on FreeBSD (plan 3.1, 3.5): creation, start, exit, reaping,
 * the Linux launcher task, PID 1 and the SPAWN / WAIT ops.  Freestanding; FreeBSD only through
 * lkl_core_imports / lkl_core_kabi, Linux only through the lkl_external_task_* / lkl_ext_user_* API.
 *
 * Rule (plan 3.1): Linux creates every process.  Only after Linux has a task that is ready to enter
 * user mode does the core create the native endpoint, as a NEW EMPTY process whose BSD parent is the
 * kproc "lkl".  fork1 is only ever called by the dedicated lkl-spawn kthread (a thread of that kproc);
 * nothing is inherited from any other BSD process, and FreeBSD execve is never used.
 *
 *   creator thread (BOOT / SPAWN controller, later an endpoint)      lkl-spawn kthread           child process
 *   ------------------------------------------------------------      ------------------          ------------------------------
 *   task = Linux task (exec done), regs = start registers
 *   lkl_host_stack_alloc, enqueue request, sleep on ep->done  ---->   fork1(RFPROC|RFCFDG|RFSTOPPED)
 *                                                                      p_sysent = linux64 vec
 *                                                                      td_emuldata/p_emuldata
 *                                                                      cpu_fork_kthread_handler(start)
 *                                                                      thread_lock; CAN_RUN; sched_add ---> lkl_endpoint_start:
 *                                                                                                          vmspace_exec, placeholder,
 *                                                                                                          all signals caught, bind task,
 *                                                                                                          vmproj attach, xstate ops,
 *                                                                                                          lifecycle_started, trapframe
 *   wake: ep->error == 0  <--------------------------------------------------------------------------   post ep->done, return to user
 *
 * Exit: a Linux EXIT lifecycle action (vec hook) frees the task's stack, forgets the host thread and
 * calls exit1; the reaper kthread collects the zombie with kern_wait6 and frees the endpoint.
 * Termination is always Linux-driven; FreeBSD never forks, copies or kills these processes.
 *
 * Lifecycle actions handled here (plan 3.5): EXIT, NEW_THREAD (a BSD thread added to the process), FORK_CHILD (a new
 * endpoint process; vfork parks the parent in Linux), EXEC_IMAGE_READY from a syscall (in-place reset).
 */
#ifndef LKL_PROC_H
#define LKL_PROC_H

#include "lkl_vec.h"

struct lkl_host_operations;

/* PID 1 left Linux (plan 3.5 / old ext_finish_exit): orderly = exit_signal == 0, i.e. reboot(2)/halt, not a crash. */
struct lkl_proc_pid1_exit {
    lkl_s32 orderly;
    lkl_s32 exit_code;
    lkl_s32 exit_signal;
    lkl_s32 core_dump;
};

struct lkl_proc_cfg {
    struct lkl_host_operations *host_ops;   /* sem/mutex/thread/mem (lkl_core_host_ops) */
    void   *linux64_vec;                    /* the cloned+finished struct sysentvec of lkl_linux64_vec */
    void  (*proc_vec_inc)(void);            /* nproc_vec accounting (lkl_life_inc(LKL_LIFE_PROC_VEC)) */
    void  (*proc_vec_dec)(void);
    void   *boot_td;                        /* BOOT caller's struct thread *: its credentials are captured (crhold) and
                                               given to every endpoint process.  NULL: endpoints keep the kproc's. */
    /* Called on the PID 1 endpoint thread, sleepable, no locks, outside the LKL stack, right before that thread leaves.
     * The core decides what it means (HALTING for an orderly exit, DEAD for a crash).  NULL: ignored. */
    void  (*on_pid1_exit)(const struct lkl_proc_pid1_exit *info);
    /* SPAWN with LKL_SPAWN_F_CONSOLE: called after the child task was cloned and before its exec, on the SPAWN thread, with
     * the launcher unbound and the child unbound (it is bound by the exec call).  Returns 0 or a FreeBSD errno (SPAWN then
     * fails and the child is retired).  NULL with the flag set: SPAWN fails with ENOTSUP. */
    int   (*spawn_prepare)(void *child_handle, lkl_u32 spawn_flags);
    lkl_u32 flags;                          /* 0 */
    lkl_u32 vcpus;                          /* the CPUs the guest reports (kernel `lkl_vcpus=N`): host CPUs 0..N-1 a native thread may use; sched_setaffinity maps
                                               virtual CPU i to host CPU i only when N > 1 and the host has cpuset_setthread (N = 1: --one-host-cpu or a 1-CPU host) */
};

struct lkl_proc_stats {
    lkl_u64 fork1_calls;                    /* fork1 invocations (all by the lkl-spawn thread) */
    lkl_u64 fork1_wrong_parent;             /* fork1 attempted by a thread NOT in the lkl kproc: always 0, the call is refused */
    lkl_u64 endpoints_created, endpoints_started, endpoints_failed;
    lkl_u64 exits, reaped;
    lkl_u64 spawn_ok, spawn_exec_failed, spawn_failed;
    lkl_u64 lifecycle_unsupported;          /* unknown lifecycle action from a syscall */
    lkl_u64 threads_created, thread_exits, thread_failed;
    lkl_u64 forks, vforks, fork_failed;
    lkl_u64 execs, exec_failed;
    lkl_u64 pid1_exits;
    lkl_u64 exits_before_linux;             /* processes reaped while some of their Linux tasks had not reported EXIT (FreeBSD killed them first: plan 3.4) */
    lkl_u64 abandoned_endpoints;            /* endpoint records of those tasks, resources reclaimed by the reaper */
    lkl_u64 sig_kills_queued;               /* Linux SIGKILLs queued after a FreeBSD SIGKILL interrupted a host sleep */
    lkl_u64 orphans_adopted;                /* endpoint tasks whose BSD thread died first, adopted by the lkl-orphan kthread */
    lkl_u64 orphans_exited;                 /* ... driven to the EXIT lifecycle action by it */
    lkl_u64 orphans_failed;                 /* ... that could not be driven (stuck: needs RESET) */
    lkl_u64 orphans_gone;                   /* ... already gone in Linux when the adopter looked */
    lkl_u64 thread_detaches;                /* sibling threads that suicided under P_SINGLE_EXIT (sv_thread_detach) */
    lkl_u64 wait_eintr;                     /* WAIT sleeps ended by a signal (EINTR to lklctl) */
    lkl_u64 handles_released;               /* Linux task handles released after the Linux reap */
    lkl_u32 live;                           /* endpoint PROCESSES created and not yet reaped */
    lkl_u32 reserved;
    lkl_u64 fork1_retries, fork1_retry_failed;
    lkl_u64 vmspace_retries, vmspace_retry_failed;
    lkl_u64 vmspace_leaked;                 /* vmspace_exec calls that failed with ENOMEM: each one lost a page of Sony's page-table pool (the PASID table was full, endpoint_readiness.md 5.1) */
    lkl_u64 vmspace_pasid_waits;            /* creations held back (no call made) because the PASID table read full; each also counts one vmspace_retries */
    lkl_u64 vmspace_pasid_dropped;          /* PASIDs given back to Sony right after a vmspace was made */
    lkl_u64 vmspace_pasid_free;             /* gauge (filled by lkl_proc_stats_get): free PASIDs in Sony's table, 0xffff when unknown */
};

/* After lkl_host_init (needs the kproc and its anchor).  Starts the lkl-spawn and lkl-reap kthreads,
 * clears PS_NOCLDWAIT on the kproc's sigacts (kproc_create sets it, which would reparent exiting
 * children to initproc instead of leaving zombies for the reaper), installs the vec hooks.
 * Returns 0 or a FreeBSD errno.  Sleepable. */
int  lkl_proc_init(const struct lkl_proc_cfg *cfg);
/* Stops both kthreads (joined).  EBUSY while endpoints are live (after bounded draining).  Idempotent. */
int  lkl_proc_fini(void);
void lkl_proc_stats_get(struct lkl_proc_stats *out);

/* LKL_PROC_STEPS (default off, core/include/lkl_target.h): which step of an endpoint/thread creation failed.  fail[]/last_err[] are indexed by the PS_* step ids of proc_internal.h (0 unused);
 * `last` is the most recent failure with the live counts at that moment.  Everything is zero while the knob is off. */
#define LKL_PROC_STEP_MAX 24
struct lkl_proc_step_last {
    lkl_u64 tsc;                            /* rdtsc at the failure */
    lkl_u32 step, err;
    lkl_u32 live_proc;                      /* endpoint processes created and not yet reaped */
    lkl_u32 live_stacks;                    /* LKL task stacks handed out (one per endpoint thread) */
    lkl_u32 nkthread;                       /* LKL kthreads (host layer) */
    lkl_u32 nobject;                        /* live host-op allocations (sem/mutex/mem_alloc) */
    lkl_u32 threads;                        /* endpoint threads created minus exited (proc layer view) */
    lkl_u32 reserved;
};
struct lkl_proc_steps {
    lkl_u64 fail[LKL_PROC_STEP_MAX];
    lkl_s32 last_err[LKL_PROC_STEP_MAX];
    lkl_u64 asked_proc, asked_thread;       /* lkl_endpoint_create calls / NEW_THREAD requests */
    lkl_u64 fork1_n, fork1_cycles, fork1_max, fork1_fail_max;   /* fork1 calls, total and longest TSC cycles, longest failing call */
    struct lkl_proc_step_last last;
};
void lkl_proc_steps_get(struct lkl_proc_steps *out);
lkl_u32 lkl_proc_kproc_pid(void);           /* pid of the kproc "lkl" (LKL_CTL_LIFECYCLE kproc_pid); 0 while it does not exist */
void lkl_proc_steps_line(void);             /* the periodic dump (core/target/ps5 lkl_target_stats_line): ring lines while LKL_PROC_STEPS, nothing otherwise */

/* PID 1 (plan 3.1): claim init, clone the launcher, stock execve, create the endpoint.  Runs on the
 * calling (controller) thread, which is the Linux task's host thread until the endpoint takes over.
 * path/argv/envp are KERNEL pointers (BOOT copies them in).  Returns 0 or a FreeBSD errno; a failing exec
 * returns LKL_EINVAL with *linux_errno set. */
int  lkl_proc_start_init(const char *path, const char *const argv[], const char *const envp[], int *linux_errno);

/* SPAWN / WAIT ctl ops.  `a` is the KERNEL copy of the arg struct (the dispatcher copies in/out); `callflags` =
 * LKL_CALL_* says whether the pointers INSIDE it (path, argv_buf, envp_buf) are user or kernel pointers.  Return a FreeBSD errno of the
 * ctl call itself; Linux results are in the out fields (see lkl_core_abi.h). */
int  lkl_proc_spawn(lkl_u32 callflags, struct lkl_ctl_spawn_args *a);
int  lkl_proc_wait(lkl_u32 callflags, struct lkl_ctl_wait_args *a);

/* Creation entry: `handle` is the Linux task (unbound) whose exec/clone is complete, `owner` the handle whose pending
 * lifecycle record is committed once the endpoint runs (== handle for exec-created tasks, the PARENT for FORK_CHILD),
 * `action` that record's action.  Sleepable; waits until the endpoint thread runs or failed.  *linux_pid out. */
int  lkl_endpoint_create(void *handle, void *owner, int action, const struct lkl_vec_regs *regs, const char *comm,
                         int *linux_pid);

/* Linux reaped this external task: release its handle (called by the kernel's reap notifier, any context that may
 * take the proc library lock; the release itself runs on the lkl-handle kthread).  Unknown handles are ignored. */
void lkl_proc_note_reaped(void *handle);
/* SNAPSHOT sources (lkl_core_abi.h LKL_SNAP_CORE / LKL_SNAP_TASKS).  Sleepable (they query the Linux side), never called
 * with a core lock held.
 *   lkl_proc_snapshot_core: fills every counter of struct lkl_snap_core (vec + proc + mm); the caller sets state/flags.
 *   lkl_proc_snapshot_tasks: copies up to `max` records of the live endpoint threads into `out`, returns the number of
 *                            live endpoint threads (may exceed max). */
struct lkl_snap_core;
struct lkl_snap_task;
void lkl_proc_snapshot_core(struct lkl_snap_core *out);
lkl_u32 lkl_proc_snapshot_tasks(struct lkl_snap_task *out, lkl_u32 max);
/* Same, for the profiler's window-open/close capture.  flags: LKL_SNAP_F_NO_RESIDENT skips the resident-page query (it takes the projector mutex,
 * which an MM batch can hold for long).  The Linux-side buffer is sized by the live task count (<= max), not by `max`.  When `now` and `stamp_ns` are
 * non-NULL, stamp_ns[i] = now() right after task i's Linux queries: the instant its utime/stime were read. */
#define LKL_SNAP_F_NO_RESIDENT 0x1u
lkl_u32 lkl_proc_snapshot_tasks_ex(struct lkl_snap_task *out, lkl_u32 max, lkl_u32 flags,
                                   lkl_u64 *stamp_ns, lkl_u64 (*now)(void));

/* Profiler endpoint sampler progress (LKL_PF builds): rotating cursor over all live endpoints, LKL_PF_SAMPLE_CAP per tick.
 * over_probe_max = live endpoints beyond LKL_EPT_PROBE_MAX (384) at the last tick: the old sampler never looked at those; the cursor covers them. */
struct lkl_proc_pf_sample_stats {
    lkl_u64 ticks, pinned;
    lkl_u32 cursor, total, over_probe_max, laps;
};
void lkl_proc_pf_sample_stats(struct lkl_proc_pf_sample_stats *out);

/* One target thread for the stutter sampler. */
enum { LKL_STUTTER_IN_LINUX = 0, LKL_STUTTER_RUNNING, LKL_STUTTER_QUEUED, LKL_STUTTER_OFF };
struct lkl_stutter_thread {
    lkl_u64 a0, a1;                     /* the entry's first two arguments (in_entry) */
    lkl_u64 rip;                        /* the user instruction pointer of a thread that is running or queued in user mode (its last kernel entry's frame: an interrupt's at most a tick old), 0 = none */
    lkl_u32 tid, tgid, state, cpu, kind, nr, in_entry;
    char comm[16];
};
void lkl_proc_stutter_sample(void (*fn)(void *ctx, const struct lkl_stutter_thread *t), void *ctx);

/* LKL_CORE_TEST only: detach the vmproj of the process with this Linux tgid from its Linux mm (needs the CPU lease: call inside a guarded entry).  Returns the
 * number detached.  Reproduces the state a failed native exec leaves behind. */
int lkl_proc_test_unproject(lkl_s32 linux_tgid);
int lkl_proc_test_procfail(lkl_u32 step, lkl_u32 count, lkl_u32 *left, lkl_u64 *hits, lkl_u32 nhits);   /* LKL_CORE_TEST: arm forced creation failures */

/* Run fn(arg) with the Linux launcher task bound to the calling thread (serialised with SPAWN/WAIT); unbinds afterwards.
 * Returns fn's result, or a negative errno-style LKL error when the launcher is not available.  For host-side
 * services that need a bound Linux task (FRAME_READ, console).  Sleepable. */
int  lkl_proc_launcher_run(int (*fn)(void *), void *arg);
/* Number of endpoint tasks currently being driven to exit by the orphan adopter (queued + in progress). */
lkl_u32 lkl_proc_orphans_pending(void);
/* User tasks the core itself keeps in Linux: PID 1 (while alive).  The launcher is a kernel thread (PF_KTHREAD) and is not counted,
 * matching lkl_external_count_user_tasks(). */
lkl_u32 lkl_proc_core_owned_tasks(void);

/* Wake WAIT sleepers (HALT/DEAD paths). */
void lkl_proc_wake_waiters(void);

#endif
