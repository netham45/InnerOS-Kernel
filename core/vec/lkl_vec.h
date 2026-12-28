/*
 * lkl_vec.h - the Linux x86-64 syscall vector of the in-kernel core (plan 3.2-3.4).
 *
 * Pieces (all freestanding; FreeBSD only through lkl_core_imports / lkl_core_kabi):
 *   lkl_fetch_syscall_args   sv_fetch_syscall_args override (Linuxulator-style, plan 3.2)
 *   lkl_set_syscall_retval   sv_set_syscall_retval override
 *   lkl_dispatch             the single sysent entry: trapframe -> regs -> Linux -> trapframe
 *   lkl_sv_trap              user #PF entry, always handled by Linux (plan 3.3)
 *   lkl_sv_sendsig           hardware-exception route (3.3) and kick route (3.4)
 *   lkl_vec_linux64_finish   turns a cloned native vector into lkl_linux64_vec
 *
 * Split with core/entry/vec.c (CoreSkeleton): vec_clone() copies the native
 * sysentvec + sysent table into static blob storage; it then calls
 * lkl_vec_linux64_finish(vec, table, nentries) for the Linux clone, which installs the
 * overrides below, shrinks the table to the single dispatcher entry (sv_size = 1) and
 * never allocates.  The controller vector is not touched here.
 *
 * Linux processes need these preconditions from the endpoint code (a later slice):
 *   - td->td_emuldata points to a struct lkl_ktask (below), p_emuldata to its group record;
 *   - every catchable FreeBSD signal is registered with kern_sigaction using a non-default,
 *     non-ignore handler, SA_NODEFER and an empty sa_mask, and td_sigmask stays empty: otherwise
 *     trapsignal() masks the signal after sendsig and the next fault would kill the process;
 *   - tf_cs/tf_ss are the user selectors, tf_fs/tf_gs are set by the write-back below.
 */
#ifndef LKL_VEC_H
#define LKL_VEC_H

#include "lkl_core_abi.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"
#ifdef LKL_SMP
#include "uapi/asm/host_ops.h"
#endif

/* struct lkl_ext_user_regs (kernel/arch/lkl/include/asm/ext_user.h): pt_regs order + bases. */
struct lkl_vec_regs {
    lkl_u64 r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi;
    lkl_u64 orig_rax, rip;
    lkl_u64 cs, rflags, rsp, ss;
    lkl_u64 fs_base, gs_base;
    /* %fs/%gs selectors as Linux shows them: 0 = base-driven (FreeBSD's UFSSEL/UGSSEL and the null selector both map to it), otherwise a user LDT selector
     * (TI=1, RPL=3) validated by Linux against the mm's LDT; fs_base/gs_base is then that descriptor's base.  cs/ss above are the REAL native selectors
     * (UCODESEL/UDATASEL or an LDT selector of compat-mode code).  docs/KERNEL_LKL_SEGMENT_ABI.md 6.1. */
    lkl_u64 fs, gs;
};
_Static_assert(sizeof(struct lkl_vec_regs) == 25 * 8, "lkl_ext_user_regs layout");
/* A user LDT selector (TI=1, RPL=3) of the first lkl_vec_ldt_entries() slots = FreeBSD machdep.max_ldt_segment (512 by default on both tiers) as the loader read it
 * into the kabi (LDT_MAX; 0 = unknown -> 512), clamped to 4..8192. */
#define LKL_VEC_LDT_DEFAULT    512u
unsigned int lkl_vec_ldt_entries(void);
#define LKL_VEC_SEL_IS_LDT(s)  (((s) & 7u) == 7u && ((s) >> 3) < lkl_vec_ldt_entries())

/* Segment emulation request (kernel/arch/lkl/include/asm/ext_user.h struct lkl_ext_user_segemu; docs/KERNEL_LKL_SEGMENT_ABI.md section 11). */
#define LKL_SEGEMU_FARJMP32 1
#define LKL_SEGEMU_IRETQ    2
#define LKL_SEGEMU_MOV_FS   3
#define LKL_SEGEMU_F_MEM    1u
#define LKL_SEGEMU_F_GS     2u      /* MOV_FS only: the destination is %gs */
#define LKL_SEGEMU_F_COMPAT 4u      /* the fault was taken in compat-mode (32-bit) code */
#define LKL_EXT_USER_SEGEMU_DECLINED 100
struct lkl_vec_segemu { lkl_u32 kind, len, flags, pad; lkl_u64 ea, value; };
_Static_assert(sizeof(struct lkl_vec_segemu) == 32, "lkl_ext_user_segemu layout");

/* Exclusive guest VA limit (plan 4.1): LKL_EXT_USER_TASK_SIZE under the kernel host flag. */
#define LKL_VEC_TASK_SIZE      0x00007ffffffff000ull
#ifdef LKL_VEC_TEST
extern unsigned long long vec_test_kernel_base;          /* the host test uses addresses of its own buffers */
#define LKL_VEC_KERNEL_BASE    vec_test_kernel_base
#else
#define LKL_VEC_KERNEL_BASE    0xffff800000000000ull
#endif
/* User-modifiable rflags bits Linux may hand back: CF PF AF ZF SF TF DF OF RF AC.  IF is forced on,
 * bit 1 is forced on, everything else (IOPL, NT, VM, VIF, VIP, ID) is dropped. */
#define LKL_VEC_RFLAGS_USER    0x00050dd5ull
#define LKL_VEC_RFLAGS_FIXED   0x00000202ull

/* FreeBSD values the vector code returns / tests (identical on 11.4 and 14.4). */
#define LKL_VEC_EJUSTRETURN    (-2)
#define LKL_VEC_ERESTART       (-1)
#define LKL_VEC_SIGKILL        9
#define LKL_VEC_ENOSYS_LINUX   38

/* Immutable native identity. The address is a comparison key, not a
 * reference. An endpoint cookie is checked against the pinned td's
 * emuldata and is never dereferenced by a delayed callback. */
struct lkl_native_thread {
    void *td;
    lkl_u32 tid;
    lkl_s32 pid;
    const void *cookie;
};

/* Per Linux task (= per FreeBSD thread) record, td->td_emuldata.  The endpoint slice owns the
 * allocation and lifetime; the vector code only reads it. */
struct lkl_ktask {
#ifdef LKL_SMP
    struct lkl_td_rec current;  /* td_emuldata points to this first member */
#endif
    struct lkl_native_thread native;
    void   *handle;             /* struct lkl_external_task *: bound retained Linux task */
    lkl_u64 stack_base;         /* LKL stack (unmapped page below the base), 16-byte aligned top = base + size */
    lkl_u64 stack_size;
    /* Signal state (plan 3.4), all accessed atomically:
     *   in_entry      1 while the thread executes inside an entry frame (Linux code on the LKL stack)
     *   kick_pending  a Linux signal wake arrived (the kick); cleared when the kick signal is delivered
     *   killed        FreeBSD SIGKILL was seen: a Linux SIGKILL for the group was queued, sleeps are uninterruptible
     *                 until Linux returns EXIT */
    lkl_u32 in_entry, kick_pending, killed, ia32_process;
    /* Trace identity (LKL_BOOT_F_TRACE): the Linux thread-group id and task id, set once by the endpoint slice at creation; and the last
     * native fault delivered to Linux (address, Linux trap number), kept for the FAULT record if the task then dies of a fault signal.
     * Written only while tracing, by the task's own thread. */
    lkl_s32 linux_tgid, linux_tid;
#if defined(LKL_PF) && LKL_PF
    lkl_u64 pf_entry_stamp, pf_entry_rip, pf_entry_rsp;   /* own endpoint writes; sampled remotely */
    lkl_u64 pf_sample_req;      /* sampler stores the request tick (ns); the thread's own next entry/trap/signal self-reports its RIP and clears it */
    lkl_u32 pf_syscall_count;   /* owner-only; counts syscall entries in capture windows */
    lkl_u32 pf_global_tgid;   /* initial-namespace TGID for the PF target map */
#endif
    lkl_u64 fault_addr;
    lkl_u32 fault_trap, fault_valid;
    /* Last-entry record (default off: lkl_vec_ept_track_enable, LKL_EPT_PROBE; docs/PS5_SYSCALL_TIMING.md section 10): written by lkl_dispatch for EVERY syscall the thread issues, the
     * ones the core answers without Linux (fast tables) included; read by the profiler's endpoint probe (ps5: ept), plain stores, one writer (the task's own thread). */
    lkl_u64 ept_nr, ept_a0, ept_a1, ept_a2, ept_start_tsc, ept_end_tsc, ept_entries;
    lkl_u32 ept_fast;
    lkl_u32 pri_slept;          /* default off (LKL_PRI_CEILING): 1 while the thread lent ITSELF a priority before sleeping on a lease hand-off semaphore during this entry (core/target/ps5/ps5_pri.c); set and cleared by
                                 * the thread itself, read by vec_dispatch at the end of every entry (LKL_PRI_ROLE_LEAVE) and at the start of the next one (LKL_PRI_ROLE_LEAK: a lend that was not ended) */
    lkl_u32 pri_yield;          /* the end of the last such lend left the host reschedule flag set (ps5_pri.c); vec_handle counts it into the wait record at the end of the entry and clears it */
    lkl_u64 pri_woke;           /* when it had its token again after a sleep from which it woke first (ps5_pri.c wake_lend), 0: it did not */
    lkl_u64 reserved[1];       /* native user tick baseline (vec_note_user_time) */
    /* FS base watch (vec_regs.c vec_fsbase_entry): the pcb_fsbase the last return left (fsbase_exit, valid once fsbase_known), and an entry that found a different one (fsbase_event, was / now),
     * logged by vec_handle.  Written only by the task's own thread. */
    lkl_u64 fsbase_exit, fsbase_was, fsbase_now;
    lkl_u32 fsbase_known, fsbase_event;
    lkl_u32 wrec_slot;          /* per-thread wait recorder (vec_wrec.h): 1 + the index of this thread's record, 0 = none yet.  Written only by the task's own thread. */
    /* struct lkl_native_traps as last given (lkl_vec_set_traps), by the task's own thread: the CPU's debug registers are this thread's, and which system calls the core may answer itself:
     * all of them, or with `direct_only` those that return to [direct_start, direct_start + direct_len). */
    lkl_u32 debugregs, direct_only;
    lkl_u64 direct_start, direct_len;
    #if LKL_CORE_TEST
    lkl_u32 ia32_last_cpu_plus1, ia32_migration;
    #endif
};

/* One look at the live endpoint threads (lkl_proc_ept_probe): per endpoint the BSD thread's run state (TDS_*: 0 inactive, 1 inhibited = asleep in the host kernel, 2 can run,
 * 3 on a run queue, 4 running) and whether it is inside an entry frame (Linux code under the lease).  `user` = the thread is NOT in an entry: it runs the guest's own code natively. */
#define LKL_EPT_PROBE_MAX 384u
struct lkl_ept_probe_one {
    lkl_s32 pid;
    lkl_u32 state;
    lkl_u32 in_entry;
    char    comm[16];
    lkl_u64 entries, nr, a0, a1, a2, start_tsc, end_tsc;     /* the last syscall: kt->ept_* */
    lkl_u32 fast;                                          /* answered by a core fast table, no Linux entry */
    lkl_u32 phase;                                         /* lkl_external_task_phase: 1 waiting in lkl_cpu_get, 2 holds the lease and binds, 3 in the body, 4 not in an entry */
    lkl_u64 phase_tsc;
};
struct lkl_ept_probe {
    lkl_u32 n;
    struct lkl_ept_probe_one e[LKL_EPT_PROBE_MAX];
};
void lkl_proc_ept_probe(struct lkl_ept_probe *out);   /* core/proc/proc_core.c */
void lkl_vec_ept_track_enable(int on);                 /* core/vec/vec_dispatch.c */

/* Registry of live endpoint ktasks (positive identification of endpoint threads, see vec_ktask_of).  The endpoint slice registers a
 * ktask when it is created and unregisters it before the memory is freed.  0 or -1 (table full / duplicate). */
int  lkl_vec_ktask_register(struct lkl_ktask *kt);
void lkl_vec_ktask_set_native(struct lkl_ktask *kt, void *td, void *proc);
/* Kernel cputime poll (CPU lease held): note the user time the native thread `owner` (a struct thread *) ran since the last note, if `handle` is the task it carries. */
void lkl_vec_sample_user_time(unsigned long owner, void *handle);
/* The CPUs the guest reports (kernel asm/vcpu.h): set at BOOT; the virtual CPU of the host thread `td` (its td_oncpu mapped into 0..N-1, 0 when N = 1). */
void lkl_vec_set_vcpus(lkl_u32 n);
lkl_u32 lkl_vec_host_vcpu(void *td);
void lkl_vec_ktask_unregister(struct lkl_ktask *kt);
lkl_u32 lkl_vec_ia32_migration(const struct lkl_ktask *kt);

/* Hooks installed by the endpoint slice (any may be NULL; defaults documented). */
#define LKL_VEC_RESUME   0      /* lifecycle hook result: write regs back and return to user mode */
#define LKL_VEC_NORETURN 1      /* hook took the thread out (exit); the dispatcher returns immediately */
#define LKL_VEC_DONE     2      /* hook already wrote the registers back (lkl_vec_vfork_wait); return to user mode as is */
struct lkl_vec_ops {
    /* action = enum lkl_ext_user_action (EXIT 1, EXEC_IMAGE_READY 2, NEW_THREAD 3, FORK_CHILD 4).  May modify
     * *regs (exec).  Called with no BSD locks held, on the task's BSD thread, outside the LKL entry frame. */
    int (*lifecycle)(void *td, struct lkl_ktask *kt, long action, struct lkl_vec_regs *regs);
    /* A FreeBSD signal that is neither a hardware exception nor the kick reached sendsig (kill(1) from the
     * host, ...).  Locks are dropped.  Default (NULL): lkl_vec_forward_default(). */
    void (*forward_signal)(void *td, struct lkl_ktask *kt, int bsd_signo, int bsd_code);
    /* FreeBSD SIGKILL interrupted a host sleep of this task (lkl_vec_sleep_interrupted).  Must queue a Linux SIGKILL
     * for the thread group asynchronously (lkl-sig kthread): no sleeping, no allocation, no BSD lock; may be called
     * on the sleeping thread right after it dropped the host sleep interlock.  NULL: nothing is queued. */
    void (*kill_task)(struct lkl_ktask *kt);
    /* sv_thread_detach: this endpoint thread is about to suicide at the user boundary because another thread is exiting the
     * process (kern_thread.c thread_suspend_check, P_SINGLE_EXIT), without reporting EXIT to Linux.  Proc lock dropped,
     * sleepable.  Must clean the task up (unbind) and hand it to the orphan adopter. */
    void (*thread_detach)(void *td, struct lkl_ktask *kt);
    /* The core has gone DEAD. Invalidate a native endpoint under the same
     * lock used by deferred host-priority delivery before exiting its td. */
    void (*dead_exit)(void *td, struct lkl_ktask *kt);
};
void lkl_vec_set_ops(const struct lkl_vec_ops *ops);

/* Default BSD->Linux forwarding: maps the FreeBSD signal number to Linux and queues an SI_USER siginfo to the
 * Linux thread group through lkl_external_task_queue_signal (the kernel targets PIDTYPE_TGID under the host
 * flag).  Signals without a Linux equivalent (SIGEMT, SIGINFO) are dropped.  Returns 0 or -Linux errno. */
int  lkl_vec_forward_default(void *td, struct lkl_ktask *kt, int bsd_signo, int bsd_code);
int  lkl_vec_signal_forward_map(int bsd_signo);        /* 0 = no Linux equivalent */

struct lkl_vec_stats {
    lkl_u64 syscalls;           /* lkl_dispatch entries (every Linux syscall passes here) */
    lkl_u64 page_faults;        /* lkl_sv_trap / PF-via-sendsig entries */
    lkl_u64 exceptions;         /* hardware exceptions reported to Linux */
    lkl_u64 kicks;              /* kick-route resumes */
    lkl_u64 forwarded;          /* FreeBSD signals forwarded (or ignored without a hook) */
    lkl_u64 lifecycle;          /* positive actions handed to the hook / default policy */
    lkl_u64 ext_errors;         /* negative or invalid ext_user results */
    lkl_u64 no_task;            /* entries on a thread without a usable ktask */
    lkl_u64 dead_exits;         /* threads sent to exit1(SIGKILL) because the core is DEAD */
    lkl_u64 base_rejects;       /* fs/gs bases refused (>= TASK_SIZE) */
    lkl_u64 sel_rejects;        /* cs/ss/fs/gs selectors refused (neither the native 64-bit selector nor an LDT selector); the entry's value is kept */
    lkl_u64 compat_syscalls;    /* int80 calls entered from a compat-mode code segment */
    lkl_u64 segemu_done;        /* user #GP completed by the core + Linux (selectors 0x23 / 0x63, docs/KERNEL_LKL_SEGMENT_ABI.md section 11) */
    lkl_u64 segemu_declined;    /* decoded forms Linux declined (wrong selector, no TLS entry, bad frame): the normal fault path ran */
    lkl_u64 int80_served;       /* int80 calls dispatched to Linux's ia32 table */
    lkl_u64 int80_enosys;       /* Linux ia32 table returned ENOSYS */
    lkl_u64 segemu_redirect_count;  /* accepted 64-bit-mode far jump / iretq into 32-bit code */
    lkl_u64 segemu_redirect_cycles; /* TSC cycles in decoded redirect service, not native #GP entry */
    lkl_u64 kicks_deferred;     /* kicks that arrived inside an entry frame (delivered when it ended) */
    lkl_u64 sleep_eintr;        /* host sleeps interrupted by a FreeBSD signal (PCATCH) */
    lkl_u64 sleep_kills;        /* FreeBSD SIGKILL seen in a host sleep: Linux SIGKILL queued */
    lkl_u64 tail_kills;         /* FreeBSD SIGKILL seen when an entry ended: Linux SIGKILL queued, exit forced through Linux */
    lkl_u64 syscall_read0;      /* Linux syscall number 0 (read) entries: K2 acceptance counts reads served by Linux */
};
void lkl_vec_stats_get(struct lkl_vec_stats *out);

/* BOOT PERF adds per-entry histograms. Native fault phase sums may be
 * enabled separately without stamping successful syscalls.
 */
#define LKL_VEC_PERF_DETAIL 1u
#define LKL_VEC_PERF_FAULT  2u
void lkl_vec_perf_enable(unsigned int flags);
int  lkl_vec_perf_on(void);
void lkl_vec_fault_perf_get(lkl_u64 *calls, lkl_u64 *pre, lkl_u64 *ext, lkl_u64 *post);
void lkl_vec_perf_get(struct lkl_snap_perf *out);

/* Per-syscall-number timing of every entry into Linux while detailed PERF is on. Row nr < 512 = Linux syscall nr; 512 = a number >= 512 or an
 * ia32 entry; 513 = native fault entries; 514 = other entries.  wall = dispatch entry -> just before returning to user mode (everything the application waits for: transport, lease wait, Linux, result
 * write-back); wait = the lease wait inside it; linux = the lease hold of this entry.  Cycles are TSC.  Counters only, relaxed atomics; the slow ring keeps the last entries whose wall was at least
 * LKL_VEC_SLOW_TSC (the individual stalls, with their TSC for correlation with the lease and sampler lines). */
#define LKL_VEC_SYS_ROWS 515u
#define LKL_VEC_SLOW_RING 32u
#define LKL_VEC_SLOW_TSC (1ull << 25)           /* ~21 ms at 1.6 GHz */
struct lkl_vec_sysrow {
    lkl_u64 n, wall, wall_max, wait, wait_max, linux_c, linux_max, slow;
    lkl_u64 held_n, held_ns, held_max_ns, linux_held;   /* entries whose own Linux run time is known (profiling bit 3): that time (ns, the task's sum_exec_runtime delta, sleeps excluded), its max, and those entries' in-Linux cycles; linux_held - held = time blocked */
};
struct lkl_vec_slow {
    lkl_u64 tsc, wall, wait, linux_c, ext, pre_post;
    lkl_u32 row, kind;
};
struct lkl_vec_sysstats {
    struct lkl_vec_sysrow row[LKL_VEC_SYS_ROWS];
    lkl_u64 slow_n;                             /* entry i of the ring is slow[i % LKL_VEC_SLOW_RING] for i < slow_n */
    struct lkl_vec_slow slow[LKL_VEC_SLOW_RING];
};
void lkl_vec_sysstats_get(struct lkl_vec_sysstats *out);

/*
 * Per-stage latency histograms of the syscalls of a task named "sclat" (the microbenchmark, fixtures/sclat.c; docs/PS5_SYSCALL_TIMING.md), TSC cycles, log-linear buckets (4 per octave).
 * Classes: 0 getpid, 1 read, 2 write, 3 futex, 4 clock_gettime, 5 mmap, 6 munmap, 7 other.  Stages (one entry's span, in order): 0 pre (vec entry -> before the host call), 1 gap (-> the kernel
 * entry stamp), 2 lease (lease wait), 3 bind, 4 import, 5 prebody (audit/seccomp/ptrace enter), 6 body, 7 export, 8 unbind, 9 release (lkl_cpu_put + return), 10 post (-> vec record), 11 total.
 * lkl_vec_sclat_take copies and ZEROES the window (the profiler prints per-window percentiles).
 */
#define LKL_VEC_SCLAT_CLASSES 8u
#define LKL_VEC_SCLAT_STAGES 12u
#define LKL_VEC_SCLAT_BUCKETS 112u
struct lkl_vec_sclat {
    lkl_u32 n[LKL_VEC_SCLAT_CLASSES];
    lkl_u32 h[LKL_VEC_SCLAT_CLASSES][LKL_VEC_SCLAT_STAGES][LKL_VEC_SCLAT_BUCKETS];
};
void lkl_vec_sclat_enable(int on);
void lkl_vec_sclat_take(struct lkl_vec_sclat *out);
lkl_u64 lkl_vec_sclat_bucket_mid(lkl_u32 bucket);     /* the cycle value a bucket stands for (its middle) */

/* --- the vector (installed by lkl_vec_linux64_finish) --------------------------------- */
int  lkl_fetch_syscall_args(void *td);
int  lkl_fetch_syscall_args_stack(void *td, void *sa);
void lkl_set_syscall_retval(void *td, int error);
int  lkl_dispatch(void *td, void *uap);
int  lkl_sv_trap(void *td);
void lkl_sv_sendsig(void *catcher, void *ksi, void *mask);
void lkl_sv_thread_detach(void *td);                  /* sysentvec.sv_thread_detach (installed when the kabi has it) */

/* vec: sysentvec bytes of the clone, table: its sysent table (>= 1 entry).  Returns 0 or EINVAL
 * when the kabi lacks a required offset. */
int  lkl_vec_linux64_finish(lkl_u8 *vec, lkl_u8 *table, lkl_u32 nentries);

/* vfork parent (plan 3.5 FORK_CHILD with CLONE_VFORK): on the task's LKL stack, inside an entry frame, run
 * lkl_ext_user_vfork_wait(parent) (sleeps in Linux until the child's exec or exit completed the deferred vfork; the clone syscall
 * already returned the child's pid in regs->rax and it stays there) and run lkl_ext_user_resume for signal delivery, then apply the resulting action and write the
 * registers back.  Returns 0 = resume user mode (registers already written), 1 = the thread left.  Called from the
 * lifecycle hook, which then returns LKL_VEC_DONE (or LKL_VEC_NORETURN when this returned 1). */
int  lkl_vec_vfork_wait(void *td, struct lkl_ktask *kt, const struct lkl_vec_regs *regs);

/* Run `fn(arg)` inside an entry frame on the LKL stack of `kt` (same machinery as every Linux entry: DEAD/exit unwinding,
 * pcb_onfault).  Used by the orphan adopter, whose kthread has no trapframe.  Returns LKL_HOST_ENTRY_NORMAL (0) when fn ran
 * to completion, otherwise the host entry result (DEAD/EXIT).  kt needs a usable stack (stack_base/stack_size). */
int  lkl_vec_run_frame(struct lkl_ktask *kt, int (*fn)(void *), void *arg);
/* End a self-lend the thread made before a lease sleep (kt->pri_slept, LKL_PRI_CEILING) inside a frame that is not the dispatcher's main entry: the proc start / thread bodies, run_frame and the lifecycle
 * frames.  One relaxed load when nothing was lent; call it right after the frame returned, on every path that continues running the thread. */
void lkl_vec_pri_end(struct lkl_ktask *kt);

/* Record a Linux wake; true if the native kick needs to be queued to a
 * sleepable context, false if the running entry will deliver it on exit. */
int lkl_vec_kick_defer(struct lkl_ktask *kt);
/* Deliver a queued wake, in a context that can take PROC_LOCK. SIGRTMAX
 * reaches sv_sendsig, where the endpoint runs Linux return-to-user work. */
void lkl_vec_kick(struct lkl_ktask *kt);

/* Host sleeps of the calling thread (core/host host_wb_sleep, plan 3.4 'FreeBSD SIGKILL while sleeping in LKL').
 *   lkl_vec_sleep_priority()     the `priority` argument for _sleep(): PCATCH when the thread is an endpoint thread inside
 *                                an entry frame, not yet killed and no other signal is pending; else 0.  Reads only
 *                                (callable with the sleep interlock held).
 *   lkl_vec_sleep_interrupted()  call when that _sleep returned EINTR/ERESTART, AFTER dropping the interlock: if SIGKILL
 *                                is pending it queues the Linux SIGKILL (ops->kill_task) and from then on the thread
 *                                sleeps uninterruptibly until Linux returns EXIT. */
int  lkl_vec_sleep_priority(void);
void lkl_vec_sleep_interrupted(void);

/* --- trapframe <-> register image (exported for the endpoint slice and the host test) ---- */
/* Fill *out from the trapframe (and pcb bases).  orig_rax: syscall nr, or (u64)-1 for a trap. */
void lkl_vec_regs_from_tf(const void *tf, const void *pcb, lkl_u64 orig_rax, struct lkl_vec_regs *out);
/* Write Linux registers back after flags, segment and base validation; set PCB_FULL_IRET.
 * ia32_process is the target task's ABI, not its CS width: ELF32 FS0 stays a real null selector,
 * while ELF64/WoW64 retains the existing base-driven native FS. Returns the refused-field count. */
int  lkl_vec_regs_to_tf(void *tf, void *pcb, const struct lkl_vec_regs *in, unsigned ia32_process);

/* struct lkl_native_traps (kernel/arch/lkl/include/asm/ext_user.h) */
struct lkl_vec_traps {
    lkl_u64 dr[4], dr7;
    lkl_u64 direct_start, direct_len;
};
void lkl_vec_set_traps(const struct lkl_native_thread *id, const struct lkl_vec_traps *traps);    /* the calling thread's own */

/* FreeBSD signal / si_code / trap number -> Linux (pure helpers, unit tested). */
int  lkl_vec_signal_to_linux(int bsd_signo);
int  lkl_vec_code_to_linux(int bsd_signo, int bsd_code);
int  lkl_vec_trapno_to_linux(int bsd_trapno);

#endif /* LKL_VEC_H */
