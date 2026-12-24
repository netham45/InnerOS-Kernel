/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _LKL_EXT_USER_H
#define _LKL_EXT_USER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct lkl_external_task;

/* 0362: approximate lock-free [current, peak, cap, refused user, kthread].
 * Values are cumulative since boot, read by the existing periodic acct dump. */
#define LKL_THREAD_CAP_ACCT_DECLARED_BY_KERNEL 1
int lkl_thread_cap_snapshot(uint64_t out[6]);

struct lkl_ext_user_regs {
	uint64_t r15, r14, r13, r12, rbp, rbx;
	uint64_t r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi;
	uint64_t orig_rax, rip, cs, rflags, rsp, ss;
	uint64_t fs_base, gs_base;
	uint64_t fs, gs;	/* selectors as Linux shows them (0 = base-driven); see arch/lkl/include/asm/ext_user.h */
};

#define LKL_EXT_USER_XSAVE_MAX_SIZE 16384U
#if defined(__GNUC__) || defined(__clang__)
#define LKL_EXT_USER_ALIGNED(n) __attribute__((aligned(n)))
#else
#define LKL_EXT_USER_ALIGNED(n)
#endif
struct lkl_ext_user_xstate {
	uint32_t size, reserved;
	uint64_t xfeatures;
	uint8_t data[LKL_EXT_USER_XSAVE_MAX_SIZE] LKL_EXT_USER_ALIGNED(64);
};

struct lkl_native_thread {
	void *td;
	uint32_t tid;
	int32_t pid;
	const void *cookie;
};

struct lkl_ext_user_xstate_ops {
	int (*get)(const struct lkl_native_thread *, struct lkl_ext_user_xstate *);
	int (*set)(const struct lkl_native_thread *, const struct lkl_ext_user_xstate *);
};
int lkl_ext_user_register_xstate_ops(struct lkl_external_task *,
	const struct lkl_ext_user_xstate_ops *, const struct lkl_native_thread *);
int lkl_ext_user_detach_vmspace(uint64_t mm_id, void *opaque);
int lkl_ext_user_lifecycle_abort(struct lkl_external_task *);
int lkl_ext_user_vfork_wait(struct lkl_external_task *);

enum lkl_ext_user_action {
	LKL_EXT_USER_RESUME = 0,
	LKL_EXT_USER_EXIT = 1,
	LKL_EXT_USER_EXEC_IMAGE_READY = 2,
	LKL_EXT_USER_NEW_THREAD = 3,
	LKL_EXT_USER_FORK_CHILD = 4,
};

/* LKL_EXT_USER_EXIT lifecycle flags. */
#define LKL_EXT_USER_EXIT_CORE_DUMP (1U << 0)
#define LKL_EXT_USER_EXEC_INPLACE (1U << 0)



/*
 * One-shot lifecycle payload.  child remains retained until the supervisor
 * acknowledges native publication with lkl_ext_user_lifecycle_started().
 */
struct lkl_ext_user_lifecycle {
	uint32_t action, flags;
	int32_t pid, tid;
	int32_t exit_code, exit_signal;
	uint64_t tls;
	struct lkl_external_task *child;
	struct lkl_ext_user_regs regs;
};

#define LKL_EXT_USER_PF_PRESENT (1U << 0)
#define LKL_EXT_USER_PF_WRITE (1U << 1)
#define LKL_EXT_USER_PF_USER (1U << 2)
#define LKL_EXT_USER_PF_RESERVED (1U << 3)
#define LKL_EXT_USER_PF_INSTRUCTION (1U << 4)
#define LKL_EXT_USER_PROT_READ (1U << 0)
#define LKL_EXT_USER_PROT_WRITE (1U << 1)
#define LKL_EXT_USER_PROT_EXEC (1U << 2)
#define LKL_EXT_USER_PROJECT_FILE_WORLD_READABLE (1U << 0)
#define LKL_EXT_USER_PROJECT_INVALIDATION_OPEN (1U << 1)
#define LKL_EXT_USER_PROJECT_FILE (1U << 2)
#define LKL_EXT_USER_PROJECT_SHARED (1U << 3)
#define LKL_EXT_USER_PROJECT_COW (1U << 4)
#define LKL_EXT_USER_PROJECT_FILE_MISALIGNED (1U << 5)
#define LKL_EXT_USER_PROJECT_EXEC_CONTENT (1U << 6)
#define LKL_EXT_USER_PROJECT_CONTENT_PRESERVED (1U << 7)
#define LKL_EXT_USER_PROJECT_YOUNG (1U << 8)

enum lkl_ext_user_projection_kind {
	LKL_EXT_USER_PROJECT_MAP = 1,
	LKL_EXT_USER_PROJECT_UNMAP = 2,
	LKL_EXT_USER_PROJECT_PROTECT = 3,
};
struct lkl_ext_user_projection {
	uint32_t kind, prot;
	uint32_t flags, reserved;
	uint64_t address, length, physical_offset, mm_id;
};

/* Diagnostic PTE source: a ghost has a projected frame but no Linux PTE. */
#define LKL_EXT_USER_PAGE_SOURCE_GHOST 0
#define LKL_EXT_USER_PAGE_SOURCE_ANON 1
#define LKL_EXT_USER_PAGE_SOURCE_CACHE 2
#define LKL_EXT_USER_PAGE_SOURCE_SHARED 3
struct lkl_ext_user_page_state {
	uint64_t vma_start, vma_end;
	uint64_t vma_flags, file_size, file_offset;
	uint64_t file_inode, file_device;
	uint64_t physical_offset;
	uint32_t vma_prot, pte_prot;
	uint32_t pte_present, pte_source;
	uint32_t file_present;
	char file_path[224];
};
/* Diagnostic snapshot of the bound task's complete Linux VMA table. A NULL
 * records pointer with zero capacity returns the required record count. */
struct lkl_ext_user_vma_state {
	uint64_t start, end, file_offset;
	uint32_t prot, shared;
	char path[224];
};
int lkl_ext_user_vma_snapshot(struct lkl_external_task *,
			     struct lkl_ext_user_vma_state *, uint32_t capacity,
			     uint32_t *count);



struct lkl_ext_user_projection_ops {
	int (*attach)(void *, uint64_t, int32_t, int32_t, uint64_t *);
	int (*project)(void *, const struct lkl_ext_user_projection *, uint32_t);
	int (*release)(void *, uint64_t);
	int (*project_checked)(void *, const struct lkl_ext_user_projection *,
			       uint32_t, const uint64_t *, uint64_t);
	int (*young)(void *, uint64_t, uint64_t, uint64_t);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
	uint32_t size;
	int (*audit_next)(void *, uint64_t, uint64_t, uint64_t *,
			  uint64_t *, uint32_t *);
	int (*audit_frame)(uint64_t, uint64_t *);
#endif
};
/* Mirror the kernel's offset/size checks for every callback slot. */
#ifdef __cplusplus
#define LKL_PROJECTION_OPS_STATIC_ASSERT static_assert
#else
#define LKL_PROJECTION_OPS_STATIC_ASSERT _Static_assert
#endif
#define LKL_PROJECTION_OPS_ABI_ASSERT(member, slot)			\
	LKL_PROJECTION_OPS_STATIC_ASSERT(offsetof(struct lkl_ext_user_projection_ops, member) \
		       == (slot) * sizeof(void (*)(void)),		\
		       "projection callback offset: " #member);		\
	LKL_PROJECTION_OPS_STATIC_ASSERT(sizeof(((struct lkl_ext_user_projection_ops *)0)->member) \
		       == sizeof(void (*)(void)),			\
		       "projection callback size: " #member)
LKL_PROJECTION_OPS_ABI_ASSERT(attach, 0);
LKL_PROJECTION_OPS_ABI_ASSERT(project, 1);
LKL_PROJECTION_OPS_ABI_ASSERT(release, 2);
LKL_PROJECTION_OPS_ABI_ASSERT(project_checked, 3);
LKL_PROJECTION_OPS_ABI_ASSERT(young, 4);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
LKL_PROJECTION_OPS_STATIC_ASSERT(sizeof(struct lkl_ext_user_projection_ops) ==
	       64, "audit projection callback table size");
#else
LKL_PROJECTION_OPS_STATIC_ASSERT(sizeof(struct lkl_ext_user_projection_ops) ==
	       5 * sizeof(void (*)(void)), "projection callback table size");
#endif
#undef LKL_PROJECTION_OPS_ABI_ASSERT
#undef LKL_PROJECTION_OPS_STATIC_ASSERT


long lkl_ext_user_syscall(struct lkl_external_task *,
			  struct lkl_ext_user_regs *);
long lkl_ext_user_resume(struct lkl_external_task *,
			 struct lkl_ext_user_regs *);
long lkl_ext_user_fault(struct lkl_external_task *, int, int, uint64_t,
			uint32_t, uint32_t, struct lkl_ext_user_regs *);
/* A NULL fault denotes a syscall stop; all output buffers are required. */
struct lkl_ext_user_stop_fault {
	int32_t signal, code;
	uint64_t address;
	uint32_t trap_number, error_code;
};
struct lkl_ext_user_signal_events {
	uint64_t deliveries, returns;
	uint64_t deferred_action;
};
#ifdef __cplusplus
#define LKL_SIGNAL_EVENTS_STATIC_ASSERT static_assert
#else
#define LKL_SIGNAL_EVENTS_STATIC_ASSERT _Static_assert
#endif
#define LKL_SIGNAL_EVENTS_ABI_ASSERT(member, slot)			\
	LKL_SIGNAL_EVENTS_STATIC_ASSERT(offsetof(struct lkl_ext_user_signal_events, member) \
		       == (slot) * sizeof(uint64_t),		\
		       "signal event offset: " #member);			\
	LKL_SIGNAL_EVENTS_STATIC_ASSERT(sizeof(((struct lkl_ext_user_signal_events *)0)->member) \
		       == sizeof(uint64_t), "signal event size: " #member)
LKL_SIGNAL_EVENTS_ABI_ASSERT(deliveries, 0);
LKL_SIGNAL_EVENTS_ABI_ASSERT(returns, 1);
LKL_SIGNAL_EVENTS_ABI_ASSERT(deferred_action, 2);
LKL_SIGNAL_EVENTS_STATIC_ASSERT(sizeof(struct lkl_ext_user_signal_events) ==
			       3 * sizeof(uint64_t), "signal event table size");
#undef LKL_SIGNAL_EVENTS_ABI_ASSERT
#undef LKL_SIGNAL_EVENTS_STATIC_ASSERT
long lkl_ext_user_stop(struct lkl_external_task *,
		       struct lkl_ext_user_regs *,
		       const struct lkl_ext_user_stop_fault *,
		       const struct lkl_ext_user_xstate *,
		       struct lkl_ext_user_xstate *,
		       struct lkl_ext_user_signal_events *);
/* Bind, run an ordinary syscall stop, and unbind under one CPU lease. */
long lkl_ext_user_syscall_fused(struct lkl_external_task *,
		       struct lkl_ext_user_regs *,
		       const struct lkl_ext_user_xstate *,
		       struct lkl_ext_user_xstate *,
		       struct lkl_ext_user_signal_events *,
		       int *projection_pending, int *bind_result);
long lkl_ext_user_exec(struct lkl_external_task *, const char *,
		       const char *const [], const char *const []);
int lkl_ext_user_set_xstate(struct lkl_external_task *,
			    const struct lkl_ext_user_xstate *);
int lkl_ext_user_get_xstate(struct lkl_external_task *,
			    struct lkl_ext_user_xstate *);
int lkl_ext_user_take_signal_events(struct lkl_external_task *,
				    uint64_t *deliveries, uint64_t *returns);
int lkl_ext_user_take_lifecycle(struct lkl_external_task *,
				struct lkl_ext_user_lifecycle *);
int lkl_ext_user_lifecycle_started(struct lkl_external_task *,
				   enum lkl_ext_user_action);
/* Returns -EAGAIN until the CLONE_VFORK child's stock mm_release completes. */
int lkl_ext_user_vfork_complete(struct lkl_external_task *);
int lkl_ext_user_register_projection_ops(
	const struct lkl_ext_user_projection_ops *);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
int lkl_ext_user_register_projection_ops_audit(
	const struct lkl_ext_user_projection_ops *, uint32_t size);
#endif




int lkl_ext_user_attach_vmspace(struct lkl_external_task *, void *);
int lkl_ext_user_attach_vmspace_unbound(struct lkl_external_task *, void *);
int lkl_ext_user_flush_projection(struct lkl_external_task *);
/* Lock-free pending-op count for the caller's bound, live mm; negative on error. */
int lkl_ext_user_projection_pending(struct lkl_external_task *);







/* Project an already-present PTE without advancing task execution state. */
int lkl_ext_user_project_page(struct lkl_external_task *, uint64_t);



long lkl_ext_user_page_fault(struct lkl_external_task *, uint64_t, uint32_t,
			     struct lkl_ext_user_regs *);




int lkl_ext_user_copy_from_task(struct lkl_external_task *, uint64_t,
				void *, uint64_t, uint64_t *);
int lkl_ext_user_page_backing(struct lkl_external_task *, uint64_t,
			      uint64_t *);
int lkl_ext_user_page_state(struct lkl_external_task *, uint64_t,
			    struct lkl_ext_user_page_state *);

/*
 * Always-on kernel CPU-lease and lifecycle accounting: cumulative TSC cycles
 * (plain rdtsc, the same invariant TSC as the caller's), no locks, in every
 * build.  A hold is one outermost CPU-lease ownership interval (a hand-off
 * between host threads inside it does not split it).  holds[]/held_tsc[] are
 * indexed by kind: 0 external-task syscall, 1 fault/projection/resume,
 * 2 other external-task entry, 3 interrupt, 4 kernel thread, 5 idle task.
 * waiters_hist[] counts the waiters (host threads blocked for the lease) seen
 * at each hold start: 0, 1, 2, 3-4, 5-8, 9-16, 17-32, 33+.  The exec/exit
 * pairs are counts and cycles of managed mms: exec_replace is begin_new_exec
 * through the mm swap, exec_image the whole execve (includes exec_replace),
 * exit is do_exit, mm_teardown exit_mmap (included in exit and in
 * exec_replace when it tears down the old mm).
 */
#define LKL_CPU_ACCT_KINDS_DECLARED_BY_KERNEL 1
struct lkl_cpu_acct_snapshot {
	uint64_t version;	/* 1 */
	uint64_t gets, waits, wait_tsc, max_waiters;
	uint64_t holds[6], held_tsc[6];
	uint64_t waiters_hist[8];
	uint64_t exec_replace_count, exec_replace_tsc;
	uint64_t exec_image_count, exec_image_tsc;
	uint64_t exit_count, exit_tsc;
	uint64_t mm_teardown_count, mm_teardown_tsc;
};
/* Lock-free copy of the counters; returns 0. */
int lkl_ext_user_cpu_acct_snapshot(struct lkl_cpu_acct_snapshot *out);

/*
 * TSC stamps of the last fused syscall / fault / resume entry made through a
 * task handle: host call entry (before taking the CPU lease), lease held,
 * lease about to be released.  A fault entry's stamps span its trailing
 * resume.  Read them on the thread that made the entry, right after it
 * returned.  Returns 0, or -LKL_EINVAL for a bad handle.
 */
struct lkl_ext_acct_stamps {
	uint64_t enter_tsc, acquired_tsc, released_tsc;
};
int lkl_external_task_acct_stamps(struct lkl_external_task *task,
				  struct lkl_ext_acct_stamps *out);

/*
 * Who takes the CPU lease for the EXT_OTHER holds (kind 2, and holds no entry
 * point classified that end in a plain task context): per acquirer, the
 * number of holds and their held TSC cycles.  The acquirer is the return
 * address of the hold's outermost lkl_cpu_get() (pc) and that function's own
 * return address (caller_pc), so wrappers such as lkl_ext_user_begin() are
 * attributed to their user; pc == 0 marks holds begun by try_get / interrupt
 * entry, pc == caller_pc == ~0 the overflow of the fixed site table.  Fills
 * up to max entries (unordered, the overflow entry last) and returns how many
 * (negative errno on bad arguments).  *base = address of lkl_cpu_get(): the
 * host reports pc - base and resolves it offline as symbol(lkl_cpu_get) +
 * delta.  Lock-free; counts are cumulative since boot.
 */
struct lkl_cpu_acct_site {
	uint64_t pc, caller_pc;
	uint64_t holds, held_tsc;
};
int lkl_cpu_acct_ext_other_sites(struct lkl_cpu_acct_site *out,
				 unsigned int max, unsigned long *base);

/*
 * Where a syscall lease hold goes: cumulative TSC cycles of the six steps of
 * every external-task syscall hold (fused or plain) whose body ran, split by
 * body length: class 0 = body shorter than 65536 TSC cycles ("short"
 * syscalls), class 1 = the rest (blocking or slow).  Steps in order:
 *   0 bind     lease acquired -> task bound and switched to
 *   1 import   -> xstate and register image imported
 *   2 enter    -> syscall body entered (seccomp/audit/hooks)
 *   3 body     syscall body
 *   4 export   body returned -> signals/xstate exported, uaccess reset
 *   5 release  -> unbind etc., just before the lease is released
 * count[c] holds were measured; cycles[c][s] is their cumulative step time.
 * Lock-free copy; returns 0.
 */
#define LKL_CPU_ACCT_STEPS_DECLARED_BY_KERNEL 1
struct lkl_cpu_acct_steps {
	uint64_t version;	/* 1 */
	uint64_t count[2];
	uint64_t cycles[2][6];
};
int lkl_cpu_acct_syscall_steps(struct lkl_cpu_acct_steps *out);


#define LKL_CPU_ACCT_SWITCH_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_SWITCH_SPLIT 1
struct lkl_cpu_acct_switch {
	uint64_t version;	/* 1 */
	uint64_t count[3];
	uint64_t wake_tsc[3];
	uint64_t sched_tsc[3];
	uint64_t tail_tsc[3];
	/* Jump path only, split of sched_tsc: schedule() core up to
	 * __switch_to / __switch_to glue (change_owner + sem_up) / longjmp back
	 * + sem_down, for the jump_split_count binds that took the plain
	 * __switch_to path. */
	uint64_t jump_split_count;
	uint64_t jump_pre_tsc, jump_glue_tsc, jump_post_tsc;
};
int lkl_cpu_acct_switch_steps(struct lkl_cpu_acct_switch *out);

/*
 * Time-source call counts since boot (approximate, racy plain adds):
 * sched_clock() calls (scheduler clock) and clocksource reads (ktime_get
 * and friends).  tsc_mode is 1 once sched_clock() runs on the calibrated
 * TSC, i.e. without a host clock_gettime() system call.  Returns 0.
 */
#define LKL_CPU_ACCT_CLOCK_DECLARED_BY_KERNEL 1
struct lkl_cpu_acct_clock {
	uint64_t version;	/* 1 */
	uint64_t sched_clock_calls, clock_read_calls, tsc_mode;
};
int lkl_cpu_acct_clock_snapshot(struct lkl_cpu_acct_clock *out);

/*
 * True lease occupancy and the long holders (patch 0308).  While the lease
 * is held, the task that is current runs Linux code; a task that sleeps is
 * not running, even if other tasks run inside the same lease hold.  The
 * lease owner's time is sliced at every task switch and at the outermost
 * release and charged to the running task's key: 0..511 the syscall number
 * of an external-task syscall (clamped to 511), or LKL_CPU_ACCT_KEY_*.
 * run_tsc[key] is exclusive on-CPU cycles with the lease held (sleeps
 * excluded), segs[key] the number of slices.  Bind/import/export time of a
 * syscall entry is charged to KEY_EXTOTHER.
 */
#define LKL_CPU_ACCT_HOLD_PROF_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_KEYS 520
#define LKL_CPU_ACCT_KEY_FAULT 512
#define LKL_CPU_ACCT_KEY_EXTOTHER 513
#define LKL_CPU_ACCT_KEY_KTHREAD 514
#define LKL_CPU_ACCT_KEY_IDLE 515
/* Stages of a syscall/fault entry's hold: bind (lease acquired -> task bound
 * and switched in), import (xstate/regs import -> body entered), export (body
 * returned -> signals/xstate exported, projection flush), unbind (-> lease
 * release).  Faults use KEY_FAULT for everything after bind. */
#define LKL_CPU_ACCT_KEY_BIND 516
#define LKL_CPU_ACCT_KEY_IMPORT 517
#define LKL_CPU_ACCT_KEY_EXPORT 518
#define LKL_CPU_ACCT_KEY_UNBIND 519
struct lkl_cpu_acct_runs {
	uint64_t version;	/* 1 */
	uint64_t run_tsc[LKL_CPU_ACCT_KEYS];
	uint64_t segs[LKL_CPU_ACCT_KEYS];
};
int lkl_cpu_acct_runs_snapshot(struct lkl_cpu_acct_runs *out);

/*
 * Slices charged to KEY_EXTOTHER (generic external-task entries: clone, exec,
 * wait, file/mapping ops, projection maintenance...), by the acquirer site of
 * the hold (struct lkl_cpu_acct_site as for lkl_cpu_acct_ext_other_sites():
 * pc/caller_pc relative to *base = &lkl_cpu_get; holds = slices, held_tsc =
 * on-CPU cycles).  Returns the entry count.
 */
#define LKL_CPU_ACCT_EXT_RUNS_DECLARED_BY_KERNEL 1
int lkl_cpu_acct_ext_runs(struct lkl_cpu_acct_site *out, unsigned int max,
			  unsigned long *base);

/*
 * Hold duration histogram per hold kind (0 syscall, 1 fault, 2 ext_other,
 * 3 irq, 4 kthread, 5 idle): bucket b counts holds whose cycle count has b
 * significant bits, i.e. [2^(b-1), 2^b).  max_* describe the longest hold:
 * cycles, kind, running-task key at release, task switches inside it;
 * switches = task switches inside all holds.
 */
#define LKL_CPU_ACCT_HIST_BUCKETS 48
struct lkl_cpu_acct_holdhist {
	uint64_t version;	/* 1 */
	uint64_t count[6][LKL_CPU_ACCT_HIST_BUCKETS];
	uint64_t tsc[6][LKL_CPU_ACCT_HIST_BUCKETS];
	uint64_t max_tsc, max_kind, max_key, max_switches;
	uint64_t switches;
};
int lkl_cpu_acct_holdhist_snapshot(struct lkl_cpu_acct_holdhist *out);
/* Guest allocation frontier into never-used LKL RAM: offset of the highest cleared page from the RAM base (0 before any clear). Lock-free read. */
void lkl_ext_user_clear_frontiers(unsigned long *out);


#define LKL_CPU_ACCT_PH_SLOTS 136
#define LKL_CPU_ACCT_PH_RQ_SWITCH_WINDOW 56 /* SMP: sem_up(next) to runqueue unlock (count, wall_tsc, max_tsc) */
struct lkl_cpu_acct_phases {
	uint64_t version;	/* 1 */
	uint64_t count[LKL_CPU_ACCT_PH_SLOTS];
	uint64_t wall_tsc[LKL_CPU_ACCT_PH_SLOTS];
	uint64_t off_tsc[LKL_CPU_ACCT_PH_SLOTS];
	/* Longest single instance of each phase and its work size (pages,
	 * ops...; phase specific, 0 when not recorded). */
	uint64_t max_tsc[LKL_CPU_ACCT_PH_SLOTS];
	uint64_t max_aux[LKL_CPU_ACCT_PH_SLOTS];
	/* Sum of aux over all instances (clone_dupmm/clone_copypte: PTEs
	 * installed in the child). */
#define LKL_CPU_ACCT_AUXSUM_DECLARED_BY_KERNEL 1
	uint64_t aux_sum[LKL_CPU_ACCT_PH_SLOTS];
};
int lkl_cpu_acct_phases_snapshot(struct lkl_cpu_acct_phases *out);

/*
 * Lease idle while waiters exist (patch 0310): intervals from a release that
 * leaves a sleeping waiter or a handoff reservation to the next acquisition.
 * [0] = the woken, reserved sleeper took it, [1] = another thread did.
 * hist[who][b]: intervals whose TSC cycle count has b significant bits.
 * barges = acquisitions that took the lease despite an (expired) reservation.
 */
#define LKL_CPU_ACCT_IDLE_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_IDLE_BUCKETS 40
struct lkl_cpu_acct_idle {
	uint64_t version;	/* 1 */
	uint64_t count[2];
	uint64_t tsc[2];
	uint64_t hist[2][LKL_CPU_ACCT_IDLE_BUCKETS];
	uint64_t barges;
};
int lkl_cpu_acct_idle_snapshot(struct lkl_cpu_acct_idle *out);

/*
 * What ran inside the long lease holds (patch 0312).  A hold is long when it
 * lasts at least LKL_CPU_ACCT_LONG_HOLD_TSC cycles.  hold[] keeps the 32
 * longest long holds (unsorted, tsc == 0 marks an empty slot), each with a
 * breakdown of its on-CPU slices by (key, comm of the running task), biggest
 * first, the remainder folded into an entry with key 0xffff.  key is a
 * syscall number (< 512) or LKL_CPU_ACCT_KEY_*.  agg[] adds every long hold
 * together by (key, comm) (tsc == 0 marks an empty slot).
 */
#define LKL_CPU_ACCT_LONGHOLDS_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_LONG_HOLD_TSC (1ULL << 20)
#define LKL_CPU_ACCT_LONGHOLDS 32
#define LKL_CPU_ACCT_LONGHOLD_ENTS 12
#define LKL_CPU_ACCT_LONGAGG 128
struct lkl_cpu_acct_lh_ent {
	uint64_t tsc;
	uint32_t key, slices;
	char comm[16];
};
struct lkl_cpu_acct_longhold {
	uint64_t tsc;
	uint32_t kind, switches, nslices, dropped;
	uint64_t end_tsc;
	struct lkl_cpu_acct_lh_ent ent[LKL_CPU_ACCT_LONGHOLD_ENTS];
};
struct lkl_cpu_acct_longagg {
	uint64_t tsc, slices;
	uint32_t key, holds;
	char comm[16];
};
struct lkl_cpu_acct_longholds {
	uint64_t version;	/* 1 */
	uint64_t long_count, long_tsc, all_count, all_tsc;
	struct lkl_cpu_acct_longhold hold[LKL_CPU_ACCT_LONGHOLDS];
	struct lkl_cpu_acct_longagg agg[LKL_CPU_ACCT_LONGAGG];
};
int lkl_cpu_acct_longholds_snapshot(struct lkl_cpu_acct_longholds *out);

/*
 * Hardirq handlers and softirq vectors (patch 0314): runs, cycles and the
 * longest single run per softirq vector (0 HI 1 TIMER 2 NET_TX 3 NET_RX
 * 4 BLOCK 5 IRQ_POLL 6 TASKLET 7 SCHED 8 HRTIMER 9 RCU) and per hardirq number
 * (slot 63 = all higher numbers); irq_exit_* is irq_exit() including the
 * softirqs it runs inline.
 */
#define LKL_CPU_ACCT_IRQS_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_SIRQS 10
#define LKL_CPU_ACCT_IRQS 64
struct lkl_cpu_acct_irqs {
	uint64_t version;	/* 1 */
	uint64_t sirq_count[LKL_CPU_ACCT_SIRQS];
	uint64_t sirq_tsc[LKL_CPU_ACCT_SIRQS];
	uint64_t sirq_max[LKL_CPU_ACCT_SIRQS];
	uint64_t irq_count[LKL_CPU_ACCT_IRQS];
	uint64_t irq_tsc[LKL_CPU_ACCT_IRQS];
	uint64_t irq_max[LKL_CPU_ACCT_IRQS];
	uint64_t irq_exit_count, irq_exit_tsc, irq_exit_max;
	/* IRQs deferred because the lease was busy or reserved: wait from the
	 * trigger to the delivery at the next lease release. */
	uint64_t defer_count, defer_tsc, defer_max;
};
int lkl_cpu_acct_irqs_snapshot(struct lkl_cpu_acct_irqs *out);

#define LKL_CPU_ACCT_MN_DECLARED_BY_KERNEL 1
/* ALL37 opt-in stage snapshot; all TSC fields use raw cycles. */
#define LKL_CPU_ACCT_MN_IRQ_OWNERS 7
struct lkl_cpu_acct_mn {
	uint64_t version;
	uint64_t exec_wait_count, exec_wait_tsc, exec_wait_max;
	uint64_t exec_siblings_total, exec_siblings_max;
	uint64_t irq_count[LKL_CPU_ACCT_MN_IRQ_OWNERS];
	uint64_t irq_tsc[LKL_CPU_ACCT_MN_IRQ_OWNERS];
	uint64_t irq_max[LKL_CPU_ACCT_MN_IRQ_OWNERS];
};
int lkl_cpu_acct_mn_snapshot(struct lkl_cpu_acct_mn *out);
uint64_t lkl_external_task_mn_exec_signal_tsc(
	struct lkl_external_task *handle);

/*
 * Host-thread preemption while holding the lease (patch 0317).  With the
 * host's thread_cputime op, a hold that begins and ends on one host thread
 * is sampled at both ends (two clock_gettime(CLOCK_THREAD_CPUTIME_ID) calls
 * under the lease): wall minus thread CPU time over a long hold is time the
 * thread was off a core or blocked in the host.  Holds that change host
 * threads are only counted.  lkl_cpu_acct_cputime_enable(0) turns sampling off.
 * hist[b] counts long holds whose lost time has b significant bits in
 * microseconds (bucket 0 = under 1 us).
 */
#define LKL_CPU_ACCT_PREEMPT_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_PREEMPT_HIST 24
#define LKL_CPU_ACCT_PREEMPT_WORST 8
#define LKL_CPU_ACCT_PREEMPT_OPS 40
struct lkl_cpu_acct_preempt_ev {
	uint64_t wall_ns, cpu_ns;
	uint32_t kind, key, switches, pad;
};
struct lkl_cpu_acct_preempt {
	uint64_t version;	/* 1 */
	uint64_t enabled;
	uint64_t sampled_holds, multi_thread_holds;
	uint64_t sampled_wall_ns, sampled_cpu_ns;
	uint64_t long_holds, long_wall_ns, long_cpu_ns, long_preempted_ns;
	uint64_t hist[LKL_CPU_ACCT_PREEMPT_HIST];
	struct lkl_cpu_acct_preempt_ev worst[LKL_CPU_ACCT_PREEMPT_WORST];
	/* Host calls (phases of lkl_cpu_acct_phases: 12 op_project, 13
	 * op_inval_end, 14 op_release, 15 op_overlap, 16 op_attach) made after
	 * a hold has run 2^23 cycles: calls, wall ns, ns the host thread was
	 * off a core inside the call, longest gap (patch 0320). */
#define LKL_CPU_ACCT_PREEMPT_OPS_DECLARED_BY_KERNEL 1
	uint64_t op_calls[LKL_CPU_ACCT_PREEMPT_OPS];
	uint64_t op_wall_ns[LKL_CPU_ACCT_PREEMPT_OPS];
	uint64_t op_lost_ns[LKL_CPU_ACCT_PREEMPT_OPS];
	uint64_t op_max_lost_ns[LKL_CPU_ACCT_PREEMPT_OPS];
};
int lkl_cpu_acct_preempt_snapshot(struct lkl_cpu_acct_preempt *out);

/* Per-slice CPU time (patch 0325); see asm/cpu_acct.h in the kernel tree. */
#define LKL_CPU_ACCT_SLICES_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_SLICE_HIST 24
struct lkl_cpu_acct_slices {
	uint64_t version;
	uint64_t enabled;
	uint64_t slices[LKL_CPU_ACCT_KEYS];
	uint64_t gap_tsc[LKL_CPU_ACCT_KEYS];
	uint64_t run_tsc[LKL_CPU_ACCT_KEYS];
	uint64_t cpu_ns[LKL_CPU_ACCT_KEYS];
	uint64_t lost_ns[LKL_CPU_ACCT_KEYS];
	uint64_t max_lost_ns[LKL_CPU_ACCT_KEYS];
	uint64_t unmeasured[LKL_CPU_ACCT_KEYS];
	uint64_t unmeasured_tsc[LKL_CPU_ACCT_KEYS];
	uint64_t gap_hist[LKL_CPU_ACCT_SLICE_HIST];
	uint64_t lost_hist[LKL_CPU_ACCT_SLICE_HIST];
};
int lkl_cpu_acct_slices_snapshot(struct lkl_cpu_acct_slices *out);
/* Slice stall classifier (patch 0341): see asm/cpu_acct.h in the kernel tree. */
#define LKL_CPU_ACCT_STALL_DECLARED_BY_KERNEL 1
#define LKL_CPU_ACCT_STALL_WORST 16
struct lkl_cpu_acct_stall_worst {
	uint64_t lost_ns, run_ns;
	uint32_t key, cpu0, cpu1, pad;
	uint64_t d_nvcsw, d_nivcsw, d_minflt, d_majflt, d_blocks;
};
struct lkl_cpu_acct_stalls {
	uint64_t version;
	uint64_t enabled;
	uint64_t threshold_ns;
	uint64_t big[LKL_CPU_ACCT_KEYS];
	uint64_t big_lost_ns[LKL_CPU_ACCT_KEYS];
	uint64_t involuntary[LKL_CPU_ACCT_KEYS];
	uint64_t voluntary[LKL_CPU_ACCT_KEYS];
	uint64_t faulted[LKL_CPU_ACCT_KEYS];
	uint64_t none[LKL_CPU_ACCT_KEYS];
	uint64_t migrated[LKL_CPU_ACCT_KEYS];
	uint64_t class_lost_ns[4];
	uint64_t worst_n;
	struct lkl_cpu_acct_stall_worst worst[LKL_CPU_ACCT_STALL_WORST];
};
void lkl_cpu_acct_stall_enable(int on, unsigned long long threshold_ns);
int lkl_cpu_acct_stalls_snapshot(struct lkl_cpu_acct_stalls *out);
void lkl_cpu_acct_cputime_enable(int on);
#define LKL_CPU_LEASE_PEEK_DECLARED_BY_KERNEL 1
/*
 * Lock-free peek at the lease (patch 0330): who holds it, for how long, and
 * where the current hold began (return addresses of the outermost
 * lkl_cpu_get(); symbolize with nm on liblkl.a), plus the task that is
 * current. Takes neither a token nor its lock, so it works when a token
 * is wedged. Values may be stale or torn. The original peek reports a
 * compatibility view; the indexed peek reports a specific logical CPU.
 */
struct lkl_cpu_lease_peek {
	uint64_t version;
	uint64_t owner;		/* host thread id of the owner, 0 = free */
	uint64_t count;
	uint64_t sleepers, reserved /* was spinners (the lease spin code is gone); always 0 */, handoffs;
	uint64_t held_ms;		/* age of the current hold */
	uint64_t hold_hint;		/* hold kind + 1 declared at the acquire */
	uint64_t pc, caller_pc;	/* lkl_cpu_get() return addresses of the hold */
	uint64_t switches;		/* task switches inside the hold so far */
	int32_t cur_pid;
	uint32_t cur_state;
	uint32_t cur_key;
	uint32_t pad;
	char cur_comm[16];
	/* Host call in flight (patch 0333): see asm/cpu_acct.h. */
	uint64_t hostop_ph, hostop_ip, hostop_a, hostop_b, hostop_ms;
};
#define LKL_CPU_LEASE_PEEK_HOSTOP_DECLARED_BY_KERNEL 1
int lkl_cpu_lease_peek(struct lkl_cpu_lease_peek *out);
int lkl_cpu_lease_peek_cpu(int cpu, struct lkl_cpu_lease_peek *out);
unsigned long lkl_cpu_lease_owner(void);
#define LKL_EXTERNAL_STUCK_DECLARED_BY_KERNEL 1
/*
 * Stuck / traced external tasks (patch 0330): tasks that are ptraced, stopped
 * or have a signal pending while not runnable, with the state needed to see
 * why they never make progress.  Snapshot takes the CPU lease.
 */
#define LKL_EXTERNAL_STUCK_MAX 48
struct lkl_external_stuck_task {
	int32_t pid, tgid, tracer;
	uint32_t state;		/* task->__state */
	uint64_t jobctl;
	uint32_t ptrace;	/* task->ptrace */
	uint32_t thread_flags;	/* thread_info flags (low 32 bits) */
	uint32_t handle_state;	/* enum lkl_external_task_state */
	uint32_t flags;		/* 1 ext_user_active, 2 notifier set, 4 exec_detach_pending,
				 * 8 wait_cancel_pending, 16 syscall_active, 32 sigpending,
				 * 64 ext_user_is_syscall, 128 fatal signal pending
				 * (SIGKILL queued / group exit; patch 0331) */
	int32_t syscall_number;
	uint32_t pad;
	uint64_t off_ms;	/* time since last switched out (0 = running) */
	
	uint64_t enter_ms_ago, release_ms_ago, notify_ms_ago;
	uint32_t notify_count, notify_missing, notify_acked, pad2;
	char comm[16];
	/* Patch 0335 (stuck-task extension), all plain reads.  task_flags =
	 * t->flags (PF_EXITING 0x4, PF_KTHREAD, ...), signal_flags =
	 * t->signal->flags (SIGNAL_GROUP_EXIT 0x8, SIGNAL_GROUP_COREDUMP...),
	 * exit_state (EXIT_ZOMBIE 0x20, EXIT_DEAD 0x10), nr_threads / live of the
	 * thread group, mm_users (-1 no mm), the low words of the thread's
	 * pending / shared pending / blocked signal sets, host_tid = the host
	 * thread that runs the task (pthread id; sample its stack from the host),
	 * sibling_of = pid of the stuck task this row is another thread of (0 =
	 * a stuck task itself).  Sibling rows include exited zombies. */
	uint32_t task_flags, signal_flags, exit_state;
	int32_t nr_threads, live, mm_users, sibling_of;
	uint64_t sig_pending, sig_shared_pending, sig_blocked, host_tid;
	/* Patch 0338: do_exit step (1..20, kernel/exit.c; 0 = not exiting) and
	 * the three innermost return addresses of the schedule() the task last
	 * entered, relative to the struct's sleep_base (0 = unknown). */
	uint32_t exit_stage, pad3;
	uint64_t sleep_pc[3];
};
#define LKL_STUCK_SLEEP_DECLARED_BY_KERNEL 1
#define LKL_STUCK_EXT_DECLARED_BY_KERNEL 1
struct lkl_external_stuck {
	uint64_t version;
	uint64_t scanned, count;
	uint64_t lockfree;	/* 1: lease busy, list walked without it */
	uint64_t sleep_base;	/* address of lkl_cpu_get: sleep_pc values are relative to it */
	struct lkl_external_stuck_task tasks[LKL_EXTERNAL_STUCK_MAX];
};
int lkl_external_stuck_snapshot(struct lkl_external_stuck *out,
				unsigned int min_off_ms);
/* Bounded, CPU-held census of every retained external Linux guest task,
 * including runnable, sleeping, and zombie children of wait4 callers. */
#define LKL_EXTERNAL_GUEST_CENSUS_MAX 1024
struct lkl_external_guest_task {
	int32_t pid, tgid, ppid, syscall_number;
	uint32_t state, exit_state, handle_state, flags;
	uint32_t notify_count, notify_missing;
	uint32_t blocked_since_ms;
	uint32_t lock_waiters;
	uint64_t pending_signals, shared_signals;
	int32_t lock_owner_pid;
	uint32_t lock_owner_state;
	uint64_t mm_id;
	int64_t sleep_pc[12];
	char comm[16];
};
struct lkl_external_guest_census {
	uint64_t version, scanned, count, overflow, sleep_base, valid;
	struct lkl_external_guest_task tasks[LKL_EXTERNAL_GUEST_CENSUS_MAX];
};
int lkl_external_guest_census_snapshot(struct lkl_external_guest_census *out);

#ifdef __cplusplus
}
#endif
#endif /* _LKL_EXT_USER_H */
