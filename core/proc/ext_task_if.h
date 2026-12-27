/*
 * ext_task_if.h - the kernel (lkl.o) task API core/proc calls.  Signatures and layouts are those of
 * kernel/tools/lkl/include/lkl_external_task.h and kernel/arch/lkl/include/asm/ext_user.h; all of them
 * are in LKL_ENTRY_POINTS.  `task` is struct lkl_external_task *.  Return values: 0 or -Linux errno
 * (int) unless stated.  "Bound" means owned by the calling host thread (= curthread in the kernel).
 */
#ifndef LKL_PROC_EXT_TASK_IF_H
#define LKL_PROC_EXT_TASK_IF_H

#include "lkl_vec.h"

#define LKL_ET_SIGCHLD 17                       /* Linux SIGCHLD: exit signal of spawned tasks */
#define LKL_ET_WNOHANG 1

struct lkl_et_siginfo {                         /* struct lkl_external_siginfo */
    lkl_s32 signo, error, code;
    lkl_u32 pid, uid;
    lkl_s32 status, value;
    lkl_u64 address;
};
struct lkl_et_wait_result {                     /* struct lkl_external_wait_result */
    lkl_s32 wait_status;
    lkl_u32 reserved;
    struct lkl_et_siginfo info;
    lkl_s64 rusage[18];
    lkl_u8  linux_siginfo[128];
};
struct lkl_et_identity {                        /* struct lkl_external_task_identity */
    lkl_s32 pid, tid, parent_pid, thread_group_id, ns_pid;
};
struct lkl_et_lifecycle {                       /* struct lkl_ext_user_lifecycle */
    lkl_u32 action, flags;
    lkl_s32 pid, tid, exit_code, exit_signal;
    lkl_u64 tls;
    void   *child;
    struct lkl_vec_regs regs;
};
_Static_assert(sizeof(struct lkl_et_siginfo) == 40, "siginfo");
_Static_assert(sizeof(struct lkl_et_wait_result) == 320, "wait result");
_Static_assert(sizeof(struct lkl_et_lifecycle) == 40 + 25 * 8 && __builtin_offsetof(struct lkl_et_lifecycle, regs) == 40,
               "lifecycle");

#define LKL_ET_XSAVE_MAX 16384u
struct lkl_et_xstate {                          /* struct lkl_ext_user_xstate */
    lkl_u32 size, reserved;
    lkl_u64 xfeatures;
    _Alignas(64) lkl_u8 data[LKL_ET_XSAVE_MAX];
};
_Static_assert(__builtin_offsetof(struct lkl_et_xstate, data) == 64, "xstate data offset");
struct lkl_et_xstate_ops {                      /* struct lkl_ext_user_xstate_ops */
    int (*get)(const struct lkl_native_thread *ctx, struct lkl_et_xstate *out);
    int (*set)(const struct lkl_native_thread *ctx, const struct lkl_et_xstate *in);
    void (*set_traps)(const struct lkl_native_thread *ctx, const struct lkl_vec_traps *traps);
};

int  lkl_external_task_claim_init(void **task_out);
int  lkl_external_task_bind(void *task);
int  lkl_external_task_unbind(void *task);
int  lkl_external_task_get_identity(void *task, struct lkl_et_identity *out);
#ifdef LKL_SMP
lkl_u64 lkl_external_task_handle_generation(void *task);
int lkl_external_task_get_identity_checked(void *task, lkl_u64 generation, struct lkl_et_identity *out);
struct lkl_vec_siginfo;
int lkl_external_task_queue_signal_checked(void *task, lkl_u64 generation,
                                         const struct lkl_vec_siginfo *info);
#endif
int  lkl_external_task_clone(void *parent, lkl_u64 clone_flags, int exit_signal, const char *name, void **task_out);
int  lkl_external_task_commit(void *task);
int  lkl_external_task_rollback(void *task);
int  lkl_external_task_exit_commit(void *task, int wait_status);
int  lkl_external_task_wait4(void *parent, int pid, int options, struct lkl_et_wait_result *result);
int  lkl_external_task_release(void *task);
struct lkl_task_stack *lkl_external_task_take_stack(void *task);   /* the stack Linux allocated with the task, for the thread that will run it: once, by the thread's creator; NULL = already taken.  No lease */
int  lkl_external_task_set_signal_notifier(void *task, void (*notifier)(void *opaque), void *opaque);

int  lkl_external_task_exec_detach(void *task);
int  lkl_ext_user_detach_vmspace(lkl_u64 mm_id, void *opaque);   /* detach one projector from a (possibly shared) Linux mm */
int  lkl_external_task_exit_group(void *task, int wait_status);
int  lkl_cpu_get(void);                         /* the LKL CPU lease: register_xstate_ops must run with it held */
void lkl_cpu_put(void);

long lkl_ext_user_exec(void *task, const char *path, const char *const argv[], const char *const envp[]);
int  lkl_ext_user_take_lifecycle(void *task, struct lkl_et_lifecycle *lifecycle);
/* Owned bound or pinned PREPARED handle; read-only and safe without the CPU lease. */
int  lkl_ext_user_ia32_task(void *task);
int  lkl_ext_user_lifecycle_started(void *task, int action);
int  lkl_ext_user_attach_vmspace(void *task, void *opaque);
int  lkl_ext_user_register_xstate_ops(void *task, const struct lkl_et_xstate_ops *ops, const struct lkl_native_thread *ctx);
struct lkl_et_ldt_ops {                         /* struct lkl_ext_user_ldt_ops */
    int (*apply)(void *ctx, lkl_u32 start, lkl_u32 num, const lkl_u64 *descs);
    lkl_u32 max_entries;                        /* machdep.max_ldt_segment as read by the loader (kabi LDT_MAX; 0 = unknown) */
    lkl_u32 native_tls;
    lkl_u32 native_cs64, native_ss64;
};
int  lkl_ext_user_register_ldt_ops(const struct lkl_et_ldt_ops *ops);

/* Linux samples native user ticks for CPU-time timers and CPU statistics. */
struct lkl_et_cputime_ops {
    void (*sample_user_time)(unsigned long owner, void *task);
#ifdef LKL_SMP
    int (*owner_runnable)(unsigned long owner);
#endif
};
int  lkl_ext_user_register_cputime_ops(const struct lkl_et_cputime_ops *ops);

/* Host-wide barrier for membarrier(2) (kernel/arch/lkl/include/asm/ext_user.h struct lkl_ext_user_membarrier_ops): an IPI round trip to every host CPU. */
struct lkl_et_membarrier_ops {
    void (*host_barrier)(void);
};
int  lkl_ext_user_register_membarrier_ops(const struct lkl_et_membarrier_ops *ops);

/* Host CPU view (kernel asm/ext_user.h struct lkl_ext_user_cpu_ops): the caller's host CPU for getcpu, and sched_setaffinity -> native thread confinement. */
struct lkl_et_cpu_ops {
    unsigned int (*host_cpu)(void);
    int (*set_affinity)(unsigned long owner, lkl_u64 mask);
#ifdef LKL_SMP
    unsigned long (*owner_tid)(unsigned long owner);
#endif
};
int  lkl_ext_user_register_cpu_ops(const struct lkl_et_cpu_ops *ops);

/* Usermode helpers (kernel/kernel/umh.c, kernel/arch/lkl/include/asm/ext_user.h struct lkl_umh_req): see core/proc/proc_umh.c. */
struct lkl_umh_req {
    void *info;                                 /* struct subprocess_info *, opaque */
    const char *path;
    char **argv;
    char **envp;
    int wait;                                   /* UMH_NO_WAIT 0, UMH_WAIT_EXEC 1, UMH_WAIT_PROC 2 (| UMH_KILLABLE 4, UMH_FREEZABLE 8) */
    int pad;
    void *core;                                 /* the core's queue link */
};
struct lkl_et_umh_ops {                         /* struct lkl_ext_user_umh_ops */
    int (*launch)(struct lkl_umh_req *req);
};
int  lkl_ext_user_register_umh_ops(const struct lkl_et_umh_ops *ops);   /* NULL clears */
long lkl_umh_exec(void *child, struct lkl_umh_req *req, const char *const argv[], const char *const envp[]);   /* prepare + exec in the child's context */
void lkl_umh_done(void *launcher, struct lkl_umh_req *req, int retval);


/* Added to the ext_user adaptation for core/proc (kernel/arch/lkl/kernel/external_reap.inc, ext_user/process.c). */
/* Global notifier called from release_task() (any context holding the CPU lease; it must only queue and wake) when
 * Linux reaps an external task.  fn == NULL clears it. */
int  lkl_external_task_set_reap_notifier(void (*fn)(void *cookie, void *handle), void *cookie);
/* The Linux comm (16 bytes, NUL padded) of the task. */
int  lkl_external_task_get_comm(void *task, char comm[16]);
struct lkl_et_ids {                             /* struct lkl_external_task_ids */
    lkl_u32 uid, euid, gid, egid;
    lkl_u64 mm_id;                              /* identity of the Linux mm (0: kernel thread / no mm) */
    lkl_u64 files_id, fs_id;                    /* identities of task->files / task->fs (shared by CLONE_FILES / CLONE_FS) */
    lkl_u64 root_sb_id;                         /* the super_block of the task's root directory (same filesystem = same id) */
    lkl_u64 utime_ns, stime_ns;                 /* task->utime / task->stime */
};
int  lkl_external_task_get_ids(void *task, struct lkl_et_ids *out);
#ifdef LKL_SMP
int lkl_external_task_get_ids_checked(void *task, lkl_u64 generation, struct lkl_et_ids *out);
#endif
/* Mark the task PF_KTHREAD (the launcher: userspace must see a kernel thread, which systemd never signals or waits for). */
int  lkl_external_task_set_kthread(void *task);
/* The executable of the task's current image (d_path of mm->exe_file, no user memory touched): the path length, 0 = none, or -errno.
 * Truncated to len-1 bytes, NUL terminated.  Used by the trace ring's EXEC record. */
int  lkl_external_task_get_exe_path(void *task, char *buf, unsigned int len);
/* Bind a task whose owning host thread died (its BSD thread was killed at the user boundary) to the calling thread. */
int  lkl_external_task_adopt_orphan(void *task);
/* Live Linux user tasks (non-kernel-thread tasks in the tasklist, zombies included until reaped). */
lkl_u32 lkl_external_count_user_tasks(void);
/* Lease-owner check (kernel/arch/lkl/kernel/irq.c; test blobs only): arm it after BOOT, read the violation counters.  Counters
 * stay 0 in production (never armed).  See struct lkl_snap_core irq_lease_*. */
void lkl_irq_lease_check_enable(_Bool on);
void lkl_irq_lease_check_get(lkl_u64 *total, lkl_u64 *concurrent, lkl_u64 *lease_free, unsigned long *caller);
/* TASK_NEW stale-entity check (kernel sched/core.c wake_up_new_task, test blobs): counter + last pid, see struct lkl_snap_core sched_stale_new*. */
void lkl_sched_stale_check_enable(_Bool on);
void lkl_sched_stale_new_get(lkl_u64 *count, int *last_pid);
/* Undo a taken NEW_THREAD/FORK_CHILD lifecycle: rolls the prepared child back and clears the parent's pending
 * record.  The parent must be bound to the calling thread. */
int  lkl_ext_user_lifecycle_abort(void *parent);

#endif
