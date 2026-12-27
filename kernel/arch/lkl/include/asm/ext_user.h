/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_EXT_USER_H
#define _ASM_LKL_EXT_USER_H

#include <linux/types.h>
#include <linux/stddef.h>
#ifdef CONFIG_LKL_EXT_USER_THP
#include <linux/errno.h>
#endif

/* Exclusive guest VA limit; every native projection must fit below it. */
#define LKL_EXT_USER_TASK_SIZE	0x00007ffffffff000UL
unsigned long lkl_ext_user_task_size(void);
struct lkl_external_task;
/* Read-only, lease-free query for an owned bound or pinned PREPARED handle; never a stale snapshot handle. */
int lkl_ext_user_ia32_task(struct lkl_external_task *handle);

struct task_struct;
unsigned long lkl_ext_user_task_size_of(const struct task_struct *task);
struct completion;
struct kernel_clone_args;
struct linux_binprm;



struct mm_struct;
/* Caller holds LKL's CPU lease; NULL mm means no external task is bound. */
int lkl_ext_user_bound_mm(struct mm_struct **mm);




/*
 * Native x86-64 user register image.  The first 21 u64 fields deliberately
 * have the same order and width as x86-64 struct pt_regs.  fs_base and
 * gs_base are architectural task state, but are not part of struct pt_regs.
 */
struct lkl_ext_user_regs {
	u64 r15;
	u64 r14;
	u64 r13;
	u64 r12;
	u64 rbp;
	u64 rbx;
	u64 r11;
	u64 r10;
	u64 r9;
	u64 r8;
	u64 rax;
	u64 rcx;
	u64 rdx;
	u64 rsi;
	u64 rdi;
	u64 orig_rax;
	u64 rip;

	u64 cs;
	u64 rflags;
	u64 rsp;
	u64 ss;
	u64 fs_base;
	u64 gs_base;
	/*
	 * %fs / %gs selectors as Linux shows them (sigcontext, ptrace): 0 = base-driven (the base is fs_base / gs_base), otherwise a user LDT selector
	 * (TI=1, RPL=3) naming an entry of the task's mm LDT (modify_ldt); then fs_base / gs_base is that descriptor's base.  The native side maps its own
	 * base-driven selectors (FreeBSD UFSSEL/UGSSEL) to 0.  cs and ss above are the REAL native selectors: the native 64-bit user selectors or an LDT
	 * selector (compat-mode code).  docs/KERNEL_LKL_SEGMENT_ABI.md section 6.1.
	 */
	u64 fs;
	u64 gs;
};
/*
 * Worker XSAVE transport.  size is the initialized byte count, xfeatures is
 * the XCR0-style feature mask represented by data, and data begins at the
 * architectural 64-byte alignment required by XSAVE.  data is as long as its
 * owner made it: a task's image holds the host's XSAVE size
 * (ext_user/xstate.c), a host's transport buffer LKL_EXT_USER_XSAVE_MAX_SIZE.
 */
#define LKL_EXT_USER_XSAVE_MAX_SIZE	16384U
struct lkl_ext_user_xstate {
	u32 size;
	u32 reserved;
	u64 xfeatures;
	u8 data[] __aligned(64);
};

/* Copied into the Linux task, not a pointer to a host endpoint record. */
struct lkl_native_thread {
	void *td;
	u32 tid;
	s32 pid;
	const void *cookie;
};

/*
 * What the core has to know about a thread's user code besides its registers.  The debug registers go into the CPU.  With syscall user dispatch the core
 * answers a system call itself (core/vec/vec_fast.c) only when it returns to [direct_start, direct_start + direct_len); Linux gets every other one.
 */
struct lkl_native_traps {
	u64 dr[4], dr7;
	u64 direct_start, direct_len;	/* 0, ~0: every caller */
};

/* Registered per endpoint. Signal-free entry never copies the XSAVE image. */
struct lkl_ext_user_xstate_ops {
	int (*get)(const struct lkl_native_thread *ctx, struct lkl_ext_user_xstate *out);
	int (*set)(const struct lkl_native_thread *ctx, const struct lkl_ext_user_xstate *in);
	void (*set_traps)(const struct lkl_native_thread *ctx, const struct lkl_native_traps *traps);	/* the calling thread's own */
};
int lkl_ext_user_register_xstate_ops(struct lkl_external_task *task,
	const struct lkl_ext_user_xstate_ops *ops, const struct lkl_native_thread *ctx);
/* Before the current task returns to user mode with other debug registers or another syscall user dispatch. */
void lkl_ext_user_sync_traps(void);
/* Native user time since the last sample (ns), with the observed host CPU. */
void lkl_external_task_note_user_ns(struct lkl_external_task *task, u64 ns, unsigned int cpu);
u64 lkl_external_task_take_user_ns(struct lkl_external_task *task);
/* The virtual CPU (lease token) the task last ran Linux code on; lease-free. */
unsigned int lkl_external_task_vcpu(struct lkl_external_task *task);

/*
 * Raw time fast path (core/vec/vec_fast.c): lease-free admission of the calling endpoint's task and the vvar pointers it reads.
 * `struct lkl_fast_bind` is mirrored by core/include/lkl_vdso_abi.h.  fast_bind returns 0 only when the task has no Linux entry
 * or return work of any kind (ptrace, seccomp, tracepoints, audit, SUD, pending signals/notify/resched/task work/lifecycle,
 * exiting); fast_recheck repeats that check and is the linearization point of the fast syscall.  Never blocks, never prints.
 */
struct vdso_data;
struct lkl_fast_bind {
	const struct vdso_data *vd;	/* what the task's vvar page 0 shows: canonical, or its time-namespace page */
	const struct vdso_data *real;	/* the canonical page */
	u32 low_res_nsec;
	u32 pad;
};
int lkl_external_task_fast_bind(struct lkl_external_task *task, struct lkl_fast_bind *out);
int lkl_external_task_fast_recheck(struct lkl_external_task *task);

/*
 * Identity fast path (getpid 39, gettid 186, getppid 110, getuid 102, geteuid 107, getgid 104, getegid 108): the whole lease-free
 * attempt.  Returns LKL_FAST_IDENT_OK with the Linux syscall result in *ret, or a refusal class (everything untouched; the ordinary
 * entry then answers).  Protocol and proof: kernel/arch/lkl/kernel/ident_gate.h, docs/KERNEL_LKL_KPI.md "Identity fast path".
 * lkl_external_ident_enable() is the BOOT knob (LKL_BOOT_F_FASTIDENT); off = the lease hooks cost one load per grant.
 */
#define LKL_FAST_IDENT_OK	0
#define LKL_FAST_IDENT_POLICY	1	/* knob off / Linux policy or return work (seccomp, ptrace, audit, pending signal, ...) / invalid handle */
#define LKL_FAST_IDENT_BUSY	2	/* a lease hold is open: Linux is running */
#define LKL_FAST_IDENT_STALE	3	/* no snapshot for the current gate value: some Linux interval ran since the last publication */
#define LKL_FAST_IDENT_ACCT	4	/* uncharged native user time: the ordinary entry must charge it first */
int lkl_external_task_fast_ident(struct lkl_external_task *task, u32 nr, u64 *ret);

/*
 * Private FUTEX_WAKE fast path (docs/PS5_FUTEX_WAKE_FAST.md): futex(uaddr, FUTEX_WAKE_PRIVATE / FUTEX_WAKE_BITSET_PRIVATE) answered "0 woken" without the lease when the futex's hash bucket has
 * no waiter.  Returns LKL_FAST_FUTEX_OK with the result (0) in *ret, or a refusal class (everything untouched; the ordinary entry then does the wake).  The BOOT knob is
 * lkl_external_futex_fast_enable() (LKL_BOOT_F_FASTFUTEX).
 */
#define LKL_FAST_FUTEX_OK	0
#define LKL_FAST_FUTEX_POLICY	1	/* knob off / Linux policy or return work / invalid handle / no mm */
#define LKL_FAST_FUTEX_ACCT	4	/* uncharged native user time: the ordinary entry must charge it first */
#define LKL_FAST_FUTEX_NONEMPTY	5	/* the bucket has a waiter (this futex's, or an unrelated one sharing the bucket) */
#define LKL_FAST_FUTEX_ARGS	6	/* unaligned or out-of-range address: the ordinary entry answers the error */
int lkl_external_task_fast_futex_wake(struct lkl_external_task *task, unsigned long uaddr, u64 *ret);
int lkl_external_task_fast_futex_wait(struct lkl_external_task *task, unsigned long uaddr);	/* the same gates without the bucket probe: the caller reads the word and answers -EAGAIN (PS5_FUTEX_WAKE_FAST.md) */
#define LKL_FAST_FUTEX_BUSY	7	/* sched_yield: another task is runnable on the endpoint's runqueue, the ordinary entry yields to it */
int lkl_external_task_fast_yield(struct lkl_external_task *task);	/* lease-free sched_yield admission: OK = nothing else is runnable, the answer is 0 (PS5_FUTEX_WAKE_FAST.md) */
int lkl_external_futex_fast_supported(void);
void lkl_external_futex_fast_enable(int on);
void lkl_external_ident_enable(int on);
struct task_struct;
void lkl_external_ident_note_begin(struct task_struct *task);
void lkl_external_ident_note_end(struct lkl_external_task *handle, struct task_struct *task);	/* under the lease; asks for a publication at the final release */
extern u64 lkl_ident_gate;		/* cpu_lease.inc: the seqlock word of ident_gate.h */
extern int lkl_ident_on;		/* cpu_lease.inc: the BOOT knob */
void lkl_ident_publish_final(void);	/* external_handles.inc: called by the final lease release */
bool lkl_ext_ident_compute(u32 *v);	/* ext_user/entry.c: the current task's answers from the real syscall handlers */

/* Positive lkl_ext_user_syscall() results are supervisor lifecycle requests. */
enum lkl_ext_user_action {
	LKL_EXT_USER_RESUME = 0,
	LKL_EXT_USER_EXIT = 1,
	LKL_EXT_USER_EXEC_IMAGE_READY = 2,
	LKL_EXT_USER_NEW_THREAD = 3,
	LKL_EXT_USER_FORK_CHILD = 4,
};

/* LKL_EXT_USER_EXIT lifecycle flags. */
#define LKL_EXT_USER_EXIT_CORE_DUMP	(1U << 0)
/* Valid only for EXEC_IMAGE_READY; unchanged credentials and unshared old mm. */
#define LKL_EXT_USER_EXEC_INPLACE		(1U << 0)

/*
 * One pending lifecycle request.  take_lifecycle() transfers one retained
 * child handle to the supervisor; lifecycle_started() commits publication
 * only after the native process/thread and control channel are ready.
 */
struct lkl_ext_user_lifecycle {
	u32 action;
	u32 flags;
	s32 pid;
	s32 tid;
	s32 exit_code;
	s32 exit_signal;
	u64 tls;
	struct lkl_external_task *child;
	struct lkl_ext_user_regs regs;
};

/* x86 page-fault error-code bits accepted by lkl_ext_user_page_fault(). */
#define LKL_EXT_USER_PF_PRESENT		(1U << 0)
#define LKL_EXT_USER_PF_WRITE		(1U << 1)
#define LKL_EXT_USER_PF_USER		(1U << 2)
#define LKL_EXT_USER_PF_RESERVED	(1U << 3)
#define LKL_EXT_USER_PF_INSTRUCTION	(1U << 4)

#define LKL_EXT_USER_PROT_READ		(1U << 0)
#define LKL_EXT_USER_PROT_WRITE		(1U << 1)
#define LKL_EXT_USER_PROT_EXEC		(1U << 2)
#ifdef CONFIG_LKL_EXT_USER_THP
/* Mirror core/mm/lkl_mm.h: low 32 bits report the native projection granule (4 KiB). */
#define LKL_EXT_USER_GRANULE_F_2M	(1ULL << 32)
/* The native MAP2M physical span cannot become a Sony 2 MiB leaf. */
#define LKL_EXT_USER_E_LEAF_INELIGIBLE	EMLINK
#endif

#define LKL_EXT_USER_PROJECT_FILE_WORLD_READABLE	(1U << 0)
#define LKL_EXT_USER_PROJECT_INVALIDATION_OPEN		(1U << 1)
#define LKL_EXT_USER_PROJECT_FILE		(1U << 2)
#define LKL_EXT_USER_PROJECT_SHARED		(1U << 3)
#define LKL_EXT_USER_PROJECT_COW		(1U << 4)
#define LKL_EXT_USER_PROJECT_FILE_MISALIGNED	(1U << 5)
#define LKL_EXT_USER_PROJECT_EXEC_CONTENT	(1U << 6)
#define LKL_EXT_USER_PROJECT_CONTENT_PRESERVED	(1U << 7)
/* MAP / MAP2M: Linux's entry is young.  The native entry starts with its accessed bit set only then, so re-projecting a page nobody touched (fault-around) does not
 * make it look used; a native entry that already maps the same frame with the same access is left as it is. */
#define LKL_EXT_USER_PROJECT_YOUNG		(1U << 8)

enum lkl_ext_user_projection_kind {
	LKL_EXT_USER_PROJECT_MAP = 1,
	LKL_EXT_USER_PROJECT_UNMAP = 2,
	LKL_EXT_USER_PROJECT_PROTECT = 3,
#ifdef CONFIG_LKL_EXT_USER_THP
	LKL_EXT_USER_PROJECT_MAP2M = 5,	/* core/mm/lkl_mm.h: LKL_MM_PROJECT_MAP2M */
#endif
};

/* physical_offset is meaningful for MAP and MAP2M: byte offset into LKL
 * RAM (never a hostshm window for MAP2M). mm_id is the authoritative mm. */
struct lkl_ext_user_projection {
	u32 kind;
	u32 prot;
	u32 flags;
	u32 reserved;
	u64 address;
	u64 length;
	u64 physical_offset;
	u64 mm_id;
};

/* Diagnostic PTE source: a ghost has a projected frame but no Linux PTE. */
#define LKL_EXT_USER_PAGE_SOURCE_GHOST 0
#define LKL_EXT_USER_PAGE_SOURCE_ANON 1
#define LKL_EXT_USER_PAGE_SOURCE_CACHE 2
#define LKL_EXT_USER_PAGE_SOURCE_SHARED 3
struct lkl_ext_user_page_state {
	u64 vma_start, vma_end;
	u64 vma_flags, file_size, file_offset;
	u64 file_inode, file_device;
	u64 physical_offset;
	u32 vma_prot, pte_prot;
	u32 pte_present, pte_source;
	u32 file_present;
	char file_path[224];
};
/* Diagnostic snapshot of the bound task's complete Linux VMA table. */
struct lkl_ext_user_vma_state {
	u64 start, end, file_offset;
	u32 prot, shared;
	char path[224];
};
int lkl_ext_user_vma_snapshot(struct lkl_external_task *,
			      struct lkl_ext_user_vma_state *, u32 capacity,
			      u32 *count);



struct lkl_ext_user_projection_ops {
	/* Low 32 bits: selected native granule. MAP2M support: bit 32. */
	int (*attach)(void *opaque, u64 mm_id, s32 pid, s32 tid,
		      u64 *projection_granule);
	int (*project)(void *opaque,
		       const struct lkl_ext_user_projection *operations,
		       u32 count);
	int (*release)(void *opaque, u64 mm_id);
	/* seq is aligned shared memory; compare while holding the vmproj lock. */
	int (*project_checked)(void *opaque,
			       const struct lkl_ext_user_projection *operations,
			       u32 count, const u64 *seq, u64 expected);
	/* Accessed bit: reads and clears the native accessed bit of every leaf entry in [address, address + length) of this projector.  1 = one of them was set,
	 * 0 = none (or nothing mapped), < 0 = bad arguments.  Called under a PTE lock (it never sleeps and takes no lock that can sleep) by a pinned projector. */
	int (*young)(void *opaque, u64 mm_id, u64 address, u64 length);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
	/* Append-only diagnostic ABI: size must cover this optional operation. */
	u32 size;
	int (*audit_next)(void *opaque, u64 start, u64 end,
			  u64 *address, u64 *native_pa, u32 *native_prot);
	int (*audit_frame)(u64 physical_offset, u64 *native_pa);
#endif
};
/* Both the kernel and host headers assert every callback slot; an appended
 * callback must update both layouts before either side can compile. */
#define LKL_PROJECTION_OPS_ABI_ASSERT(member, slot)			\
	_Static_assert(offsetof(struct lkl_ext_user_projection_ops, member) \
		       == (slot) * sizeof(void (*)(void)),		\
		       "projection callback offset: " #member);		\
	_Static_assert(sizeof(((struct lkl_ext_user_projection_ops *)0)->member) \
		       == sizeof(void (*)(void)),			\
		       "projection callback size: " #member)
LKL_PROJECTION_OPS_ABI_ASSERT(attach, 0);
LKL_PROJECTION_OPS_ABI_ASSERT(project, 1);
LKL_PROJECTION_OPS_ABI_ASSERT(release, 2);
LKL_PROJECTION_OPS_ABI_ASSERT(project_checked, 3);
LKL_PROJECTION_OPS_ABI_ASSERT(young, 4);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
_Static_assert(offsetof(struct lkl_ext_user_projection_ops, audit_next) == 48,
	       "audit callback offset");
_Static_assert(sizeof(struct lkl_ext_user_projection_ops) == 64,
	       "audit projection callback table size");
#else
_Static_assert(sizeof(struct lkl_ext_user_projection_ops) ==
	       5 * sizeof(void (*)(void)), "kernel projection callback table size");
#endif
#undef LKL_PROJECTION_OPS_ABI_ASSERT


/*
 * The caller must already own and bind task, exactly as for the existing
 * external-task API.  Zero means resume with the returned register image;
 * positive values are enum lkl_ext_user_action; negative values are errors
 * before a user register image can be resumed.  A syscall's Linux result is
 * always returned in regs->rax, not as the C return value.
 */
long lkl_ext_user_syscall(struct lkl_external_task *task,
			  struct lkl_ext_user_regs *regs);
long lkl_ext_user_resume(struct lkl_external_task *task,
			 struct lkl_ext_user_regs *regs);
long lkl_ext_user_fault(struct lkl_external_task *task, int signal, int code,
			u64 address, u32 trap_number, u32 error_code,
			struct lkl_ext_user_regs *regs);
/* A NULL fault denotes a syscall stop. Nonflag callers supply all buffers;
 * the kernel host ignores xstate_in/out (which may be NULL) and pulls lazily
 * through the registered endpoint callbacks only at the named FPU boundaries. */
struct lkl_ext_user_stop_fault {
	s32 signal, code;
	u64 address;
	u32 trap_number, error_code;
};
struct lkl_ext_user_signal_events {
	u64 deliveries, returns;
	/* Original stop action when flushing defers after lkl_ext_run. */
	u64 deferred_action;
};
#define LKL_SIGNAL_EVENTS_ABI_ASSERT(member, slot)			\
	_Static_assert(offsetof(struct lkl_ext_user_signal_events, member) \
		       == (slot) * sizeof(u64),			\
		       "signal event offset: " #member);			\
	_Static_assert(sizeof(((struct lkl_ext_user_signal_events *)0)->member) \
		       == sizeof(u64), "signal event size: " #member)
LKL_SIGNAL_EVENTS_ABI_ASSERT(deliveries, 0);
LKL_SIGNAL_EVENTS_ABI_ASSERT(returns, 1);
LKL_SIGNAL_EVENTS_ABI_ASSERT(deferred_action, 2);
_Static_assert(sizeof(struct lkl_ext_user_signal_events) == 3 * sizeof(u64),
	       "signal event table size");
#undef LKL_SIGNAL_EVENTS_ABI_ASSERT
long lkl_ext_user_stop(struct lkl_external_task *task,
		       struct lkl_ext_user_regs *regs,
		       const struct lkl_ext_user_stop_fault *fault,
		       const struct lkl_ext_user_xstate *xstate_in,
		       struct lkl_ext_user_xstate *xstate_out,
		       struct lkl_ext_user_signal_events *signals);
/* Caller owns exactly one CPU lease and the external task is bound. */
long lkl_ext_user_stop_cpu_held(struct lkl_external_task *task,
		       struct lkl_ext_user_regs *regs,
		       const struct lkl_ext_user_stop_fault *fault,
		       const struct lkl_ext_user_xstate *xstate_in,
		       struct lkl_ext_user_xstate *xstate_out,
		       struct lkl_ext_user_signal_events *signals);
long lkl_ext_user_syscall_fused(struct lkl_external_task *task,
		       struct lkl_ext_user_regs *regs,
		       const struct lkl_ext_user_xstate *xstate_in,
		       struct lkl_ext_user_xstate *xstate_out,
		       struct lkl_ext_user_signal_events *signals,
		       int *projection_pending, int *bind_result);
u64 lkl_ext_user_uaccess_generation(struct mm_struct *mm);
void lkl_ext_user_uaccess_reset(void);
#ifdef LKL_FUTEX_WORD_PROBE
int lkl_ext_user_probe_word(unsigned long address, u32 *word,
			    unsigned long *pfn);
#endif
void lkl_thread_cap_release(struct task_struct *task);
int lkl_ext_user_uaccess_profile_snapshot(u64 *bytes, u64 *pages);
/* Lockless atomic-access window counters (always counted): maps used it, violations = context switches seen inside it (must stay 0). */
int lkl_ext_user_lockless_profile_snapshot(u64 *maps, u64 *violations);
void lkl_ext_user_record_sigbus(int cause, u64 address, u32 why, u64 vm_flags, u64 pfn);	/* deferred print of a SIGBUS cause (ext_user/fault_log.h) */
void lkl_ext_user_record_map_refused(int error, u32 prot, u64 address);	/* deferred print of a refused projection MAP (ext_user/fault_log.h) */
int lkl_ext_user_entry_diag_snapshot(u64 *out14);	/* -EIO diagnostics of the entry path: counts[4], last syscall[4], last result[4], drops, suppressed (ext_user/diag_log.h) */
int lkl_ext_user_fault_log_snapshot(u64 *recorded, u64 *drops, u64 *suppressed);	/* deferred segfault report ring (ext_user/fault_log.h) */
/* Boot self-test of the rwsem count layout the lockless atomic path relies on; nonzero fails BOOT. */
int lkl_ext_user_uaccess_selftest(void);
/* Return true and count any attempt to use a raw pointer under a managed mm. */
bool lkl_ext_user_raw_pointer_forbidden(void);
u64 lkl_ext_user_uaccess_guard_rejections(void);

/* Cumulative native page-fault service accounting, TSC cycles. Counters are
 * updated with the CPU lease held (wait is added right after acquisition), so
 * a snapshot taken without the lease may span one in-flight fault. */
struct lkl_ext_user_fault_profile {
	u64 calls;		/* lkl_ext_user_page_fault{,_retry} entries */
	u64 wait_cycles;	/* entry -> CPU lease held (queueing) */
	u64 lease_cycles;	/* lease held, whole fault */
	u64 mm_fault_cycles;	/* handle_mm_fault total */
	u64 major_calls;	/* handle_mm_fault returned VM_FAULT_MAJOR */
	u64 major_cycles;	/*   cycles of those handle_mm_fault calls */
	u64 file_calls;		/* file-backed vma (any fault) */
	u64 write_calls;	/* write faults */
	u64 retries;		/* VM_FAULT_RETRY loops */
	u64 project_calls;	/* project_fault_page invocations */
	u64 project_cycles;	/* project_fault_page total (native apply) */
	u64 max_lease_cycles;
	/* project_fault_page by the faulting VMA's class: 0 anon writable, 1 anon
	 * read-only, 2 private file exec, 3 private file read-only, 4 private file
	 * writable, 5 shared, 6 other; calls and 16 KiB blocks sent. */
	u64 class_calls[8];
	u64 class_blocks[8];
	u64 class_cycles[8];	/* project_fault_page lease cycles by class (populate to project, mmap_lock held) */
	/* Split of wait_cycles and the hand-off (appended; every fault, TSC cycles).  wait_cycles = queue_cycles + bind_cycles. */
	u64 queue_cycles;	/* entry -> CPU lease acquired (lkl_cpu_get: queueing, sleeping on the lease semaphore, the wake) */
	u64 bind_cycles;	/* lease acquired -> bound to the Linux task (switch_to_host_task, user-time charge, ldt import): the lease is HELD */
	u64 release_cycles;	/* lkl_ext_user_end_acct: park + lease release (the wake of the next waiter is posted here) */
	u64 contended_calls;	/* queue_cycles > LKL_FAULT_CONTENDED_CYCLES (the lease was busy: this fault queued) */
	u64 handoff_calls;	/* contended faults whose lease arrived through a sleeping hand-off (hold end of the previous holder known) */
	u64 handoff_cycles;	/*   sum of (lease acquired - previous holder's hold end): sem_up + FreeBSD wake + schedule + lock take */
	u64 tail_cycles;	/* after the release: lkl_ext_user_resume_chained (register/xstate export) */
	u64 total_cycles;	/* lkl_kernel_page_fault entry -> return (everything above plus the code between them) */
	u64 queue_hist[24];	/* queue_cycles by b = significant bits (bucket b = [2^(b-1), 2^b)), 23 = larger */
};
#define LKL_FAULT_CONTENDED_CYCLES 2000ULL
int lkl_ext_user_fault_profile_snapshot(struct lkl_ext_user_fault_profile *out);
/* Where a native page fault's time goes (a separate snapshot: struct lkl_ext_user_fault_profile and its mirrors are sealed).  Only with -DLKL_FAULT_SPLIT=1 (the PS5 build).  Each group is four counters:
 * [base] calls below LKL_FSPLIT_SLOW_CYCLES, [base+1] their cycles, [base+2] calls at or above it, [base+3] their cycles (TSC).  A CPU-bound minor fault is far below 2^16 cycles; a fault that slept
 * (page lock / readahead in flight, mmap lock, reclaim, IO) is far above, so the slow groups are the sleeping time.  MINOR: handle_mm_fault returned without RETRY / MAJOR; RETRY: it dropped the
 * mmap lock and asked for a retry (waited for a locked page); MAJOR: it did IO (or swap-in); MMAP: the mmap_read_lock wait (each attempt); FAULT: the whole lease-held time of the fault (sleeps included). */
#define LKL_FSPLIT_MINOR 0
#define LKL_FSPLIT_RETRY 4
#define LKL_FSPLIT_MAJOR 8
#define LKL_FSPLIT_MMAP 12
#define LKL_FSPLIT_FAULT 16
/* Three plain counters follow the groups: [LKL_FSPLIT_VMA] faults whose handle_mm_fault ran under the per-VMA lock without RETRY / error (CONFIG_PER_VMA_LOCK, kill switch lkl_vma_lock=0),
 * [+1] those that fell back after VM_FAULT_RETRY, [+2] those that fell back for no other reason than: no VMA found under RCU, an access error, or an error return (redone under mmap_lock). */
#define LKL_FSPLIT_VMA 20
#define LKL_FSPLIT_N 23
#define LKL_FSPLIT_SLOW_CYCLES (1ULL << 16)
int lkl_ext_user_fault_split_snapshot(u64 *out, unsigned int n);	/* returns LKL_FSPLIT_N, copies min(n, N) counters */

/* Optional native-only access-ready shortcut; existing profile ABIs unchanged.
 * Counters are updated under the CPU lease; snapshots may straddle a fault.
 */
struct lkl_ext_user_native_ready_profile {
	u64 hits, misses;
};
int lkl_ext_user_native_ready_snapshot(
	struct lkl_ext_user_native_ready_profile *out);
/* Notifier START/END path counters [event][detail] (see mm_pte_notifier.inc); memory only. */
struct lkl_ext_user_inval_profile {
	u64 count[9][8];
};
int lkl_ext_user_inval_profile_snapshot(struct lkl_ext_user_inval_profile *out);
long lkl_ext_user_strncpy_from_user(char *dst, const char __user *src,
				    long count);
long lkl_ext_user_strnlen_user(const char __user *src, long count);
long lkl_ext_user_exec(struct lkl_external_task *task, const char *path,
		       const char *const argv[], const char *const envp[]);

/* True only while an external-user entry is executing on the current task. */
bool lkl_ext_user_active(void);
/*
 * True while current's user pointers require external-mm translation.
 */
bool lkl_ext_user_uaccess(void);
long lkl_ext_user_shutdown_requested(void);
int lkl_ext_user_set_xstate(struct lkl_external_task *task,
			    const struct lkl_ext_user_xstate *xstate);
int lkl_ext_user_get_xstate(struct lkl_external_task *task,
			    struct lkl_ext_user_xstate *xstate);
int lkl_ext_user_take_signal_events(struct lkl_external_task *task,
				    u64 *deliveries, u64 *returns);
int lkl_ext_user_take_lifecycle_cpu_held(struct lkl_external_task *task,
					struct lkl_ext_user_lifecycle *lifecycle);
int lkl_ext_user_take_lifecycle(struct lkl_external_task *task,
				struct lkl_ext_user_lifecycle *lifecycle);
int lkl_ext_user_lifecycle_started(struct lkl_external_task *task,
				   enum lkl_ext_user_action action);
/*
 * Undo a taken NEW_THREAD/FORK_CHILD record: rolls the prepared child back (lkl_external_task_rollback) and clears the
 * parent's pending lifecycle.  The parent must be bound to the calling thread; the child must be unbound.
 */
int lkl_ext_user_lifecycle_abort(struct lkl_external_task *task);
struct lkl_external_task *lkl_ext_user_current_task(void);
struct task_struct *lkl_ext_user_task_struct(struct lkl_external_task *task);
/* LEASE-FREE entry-phase marker (external_handles.inc): see lkl_external_task_phase_set. */
void lkl_external_task_phase_set(struct lkl_external_task *handle, u32 phase, u64 tsc);
int lkl_external_task_phase(struct lkl_external_task *handle, u64 *since);
/* Internal retained-handle lookup; caller must hold the LKL CPU. */
struct task_struct *lkl_ext_user_task_struct_unbound(
	struct lkl_external_task *task);
int lkl_ext_user_adopt_task(struct lkl_external_task *parent,
			    struct task_struct *child, u64 clone_flags,
			    struct lkl_external_task **child_out);
long lkl_ext_user_post_syscall(struct lkl_external_task *task,
			       struct lkl_ext_user_regs *regs);
long lkl_ext_user_post_exit(struct lkl_external_task *task);
int lkl_ext_user_begin(struct lkl_external_task *task);
void lkl_ext_user_end(struct lkl_external_task *task);
/* Direct kernel entries hold the sleepable CPU lease, with one native thread per task. */
int lkl_ext_user_begin_cpu_held(struct lkl_external_task *task);
void lkl_ext_user_end_cpu_held(struct lkl_external_task *task);
int lkl_ext_user_attach_vmspace_task_cpu_held(struct task_struct *task,
	void *opaque, bool prepared);
int lkl_ext_user_flush_projection_cpu_held(struct lkl_external_task *task);
u64 lkl_ext_user_mm_identity_cpu_held(struct mm_struct *mm);
bool lkl_ext_user_projection_registered(void);
int lkl_ext_user_project_page_cpu_held(struct lkl_external_task *task, u64 address);
long lkl_ext_user_page_fault_cpu_held(struct lkl_external_task *task,
	u64 address, u32 error_code, struct lkl_ext_user_regs *regs);
/* Call outside native proc/map locks before retiring a shared-mm endpoint. */
int lkl_ext_user_detach_vmspace(u64 mm_id, void *opaque);
int lkl_ext_user_task_exited(struct lkl_external_task *task);
int lkl_ext_user_copy_thread(struct task_struct *task,
			     const struct kernel_clone_args *args);
struct completion *lkl_ext_user_prepare_vfork(struct task_struct *task);
bool lkl_ext_user_defer_child_start(void);
/* Complete a deferred CLONE_VFORK parent only after stock mm_release(). */
int lkl_ext_user_vfork_complete(struct lkl_external_task *task);
/* Sleep (killable) until the child's stock mm_release has completed the deferred CLONE_VFORK, then consume it: 0, -EINVAL, -EINTR. */
int lkl_ext_user_vfork_wait(struct lkl_external_task *task);

/* The process runtime registers one immutable callback table, then binds each
 * Linux mm to its one native vmspace. CLONE_VM tasks bind the same opaque. */
int lkl_ext_user_register_projection_ops(
	const struct lkl_ext_user_projection_ops *ops);
#if defined(LKL_PROJ_AUDIT) && LKL_PROJ_AUDIT
int lkl_ext_user_register_projection_ops_audit(
	const struct lkl_ext_user_projection_ops *ops, u32 size);
#endif

/*
 * Native projection of the Linux mm's LDT (modify_ldt, docs/KERNEL_LKL_SEGMENT_ABI.md 6.1).  One immutable table registered by the process runtime.
 * apply(ctx, start, num, descs) overwrites entries [start, start+num) of the native LDT of the process that task runs in (ctx is the endpoint cookie
 * registered with lkl_ext_user_register_xstate_ops) with the given 8-byte hardware descriptors (all-zero = a null entry); it never clears entries it
 * was not given, so a concurrent thread of the process never sees a transient null.  Called with the CPU lease held, from the task's own entry.
 * Returns 0 or a negative errno; on failure the Linux write is not made.  Without a registered table modify_ldt writes return -ENOSYS.
 */
struct lkl_ext_user_ldt_ops {
	int (*apply)(void *ctx, u32 start, u32 num, const u64 *descs);
	u32 max_entries;	/* FreeBSD's machdep.max_ldt_segment as the loader read it (0 = unknown: 512); the native table size, never changed by us */
	u32 native_tls;	/* both native per-thread 32-bit FS/GS descriptor setters exist */
	u32 native_cs64, native_ss64;
};
int lkl_ext_user_register_ldt_ops(const struct lkl_ext_user_ldt_ops *ops);

/*
 * Native CPU statistics: a task spinning off-lease never reaches the Linux
 * tick or an entry-time charge. sample_user_time() notes its host statclock
 * delta using the same atomic baseline as the entry path. SMP also samples
 * host runnable state for Linux load average. The external task registry
 * pins the native owner across both callbacks.
 */
struct lkl_ext_user_cputime_ops {
	void (*sample_user_time)(unsigned long owner, struct lkl_external_task *task);	/* owner = the bound lkl_thread_t (the FreeBSD thread) */
#ifdef CONFIG_LKL_SMP
	int (*owner_runnable)(unsigned long owner);
#endif
};
int lkl_ext_user_register_cputime_ops(const struct lkl_ext_user_cputime_ops *ops);

/*
 * Host-wide memory barrier for membarrier(2).  The process's threads run natively on the host's CPUs while Linux is a one-CPU kernel, so sys_membarrier() cannot find the
 * CPUs to interrupt in Linux's own state: the core registers `host_barrier()` = an IPI round trip to every host CPU (FreeBSD smp_rendezvous with an empty action), serialising on
 * return.  Called with the CPU lease held from the membarrier syscall.  Registered with compiler atomics (lease-free, BOOT thread); no registration (the loader has no
 * smp_rendezvous import, the PS5 until bound) = membarrier(2) QUERY reports no command, every command -EINVAL.
 */
struct lkl_ext_user_membarrier_ops {
	void (*host_barrier)(void);
};
int lkl_ext_user_register_membarrier_ops(const struct lkl_ext_user_membarrier_ops *ops);

/*
 * Host CPU view of the guest (asm/vcpu.h).  `host_cpu()` = the host CPU the calling (endpoint) thread runs on, called inside its own entry with the CPU lease held;
 * `set_affinity(owner, mask)` applies sched_setaffinity's mask (bit i = host CPU i) to the native thread `owner` (a bound task's lkl_thread_t), 0 or a negative errno;
 * -ENOSYS = the host cannot confine threads (the guest then records the mask and does not enforce it).  Registered with compiler atomics (BOOT thread, lease-free);
 * without it getcpu reports CPU 0 and affinity is recorded only.
 */
struct lkl_ext_user_cpu_ops {
	unsigned int (*host_cpu)(void);
	int (*set_affinity)(unsigned long owner, u64 mask);
#ifdef CONFIG_LKL_SMP
	/* Snapshot the native numeric TID while the recorded owner is pinned.
	 * set_affinity then takes that TID (not a host pointer) and may sleep. */
	unsigned long (*owner_tid)(unsigned long owner);
#endif
};
int lkl_ext_user_register_cpu_ops(const struct lkl_ext_user_cpu_ops *ops);

/*
 * Segment emulation (docs/KERNEL_LKL_SEGMENT_ABI.md section 11, user ruling 2026-11-13).  The core decoded the single faulting instruction of a user #GP
 * (core/vec/vec_segemu_decode.h) and asks Linux to complete it for Linux's own selector numbers: 0x23 (32-bit code) and 0x63 (32-bit TLS %fs), mapped to LDT
 * aliases of the mm.  `ea` is the effective address of the memory operand (FARJMP32: m16:32; MOV_FS memory form: the 16-bit value), `value` the 16-bit
 * source of the register form, `len` the instruction length, `flags` bit 0 = the MOV_FS operand is in memory.  IRETQ reads its frame at the user rsp.
 * Result: 0 = done (the register image is the state to resume with), LKL_EXT_USER_SEGEMU_DECLINED = nothing was changed, take the normal fault path.
 */
enum { LKL_SEGEMU_FARJMP32 = 1, LKL_SEGEMU_IRETQ = 2, LKL_SEGEMU_MOV_FS = 3 };
#define LKL_SEGEMU_F_MEM	1u
#define LKL_SEGEMU_F_GS		2u	/* MOV_FS only: the destination is %gs (an ELF32 task) */
#define LKL_SEGEMU_F_COMPAT	4u	/* the fault was taken in compat-mode (32-bit) code: operands decoded with 32-bit addressing */
#define LKL_EXT_USER_SEGEMU_DECLINED	100
struct lkl_ext_user_segemu {
	u32 kind;
	u32 len;
	u32 flags;
	u32 pad;
	u64 ea;
	u64 value;
};
long lkl_ext_user_segemu(struct lkl_external_task *task, const struct lkl_ext_user_segemu *rq, struct lkl_ext_user_regs *regs);
/* Linux's user-mode SLDT emulation: whether this task's mm has an LDT. */
int lkl_ext_user_umip_ldt(struct lkl_external_task *task);

/*
 * Usermode helpers (kernel/kernel/umh.c, docs/KERNEL_LKL_KPI.md "Usermode helpers").  The core registers launch ops; call_usermodehelper then hands every helper to
 * the core, which runs it as a native endpoint and completes it.  `req` is allocated by the kernel and owned by the core until lkl_umh_done().
 *   launch(req)    called from the kworker with the CPU lease held: must only queue (no blocking, no Linux sleep).  0 = accepted, -errno = refused (the kernel
 *                  completes the helper with that error).
 *   lkl_umh_exec(child, req, argv, envp)   the core's helper start, with `child` (a task it cloned and bound) as the Linux context: the stock pre-exec work (init
 *                  credentials, sub_info->init), then the stock execve; same return as lkl_ext_user_exec().  argv/envp may be NULL.  Marks the task lkl_umh_exec for the
 *                  duration (a helper requested from this exec fails with -EAGAIN).
 *   lkl_umh_done(launcher, req, retval)   completes the helper (errno for a failed start, 0 after the exec for NO_WAIT/WAIT_EXEC, the wait status for WAIT_PROC); frees req.
 *                  `launcher` = the core's umh launcher task (bound by the caller): the wake-up of the waiting caller runs in its context.
 */
struct lkl_umh_req {
	void *info;			/* struct subprocess_info *, opaque to the core */
	const char *path;
	char **argv;
	char **envp;
	int wait;			/* UMH_NO_WAIT 0x00, UMH_WAIT_EXEC 0x01, UMH_WAIT_PROC 0x02 (| UMH_KILLABLE 0x04, UMH_FREEZABLE 0x08): linux/umh.h */
	int pad;
	void *core;			/* the core's own link (queue / wait table) */
};
struct lkl_ext_user_umh_ops {
	int (*launch)(struct lkl_umh_req *req);
};
int lkl_ext_user_register_umh_ops(const struct lkl_ext_user_umh_ops *ops);	/* NULL clears */
long lkl_umh_exec(struct lkl_external_task *handle, struct lkl_umh_req *req, const char *const argv[], const char *const envp[]);
void lkl_umh_done(struct lkl_external_task *launcher, struct lkl_umh_req *req, int retval);

/* Entry ABI tag supplied only by the native int80 gate. */
#define LKL_NR_IA32_TAG	0x100000000UL






int lkl_ext_user_attach_vmspace(struct lkl_external_task *task, void *opaque);
int lkl_ext_user_attach_vmspace_unbound(struct lkl_external_task *task,
					void *opaque);
int lkl_ext_user_flush_projection(struct lkl_external_task *task);
int lkl_ext_user_projection_pending(struct lkl_external_task *task);
int lkl_ext_user_projection_pending_cpu_held(struct lkl_external_task *task);
int lkl_ext_user_task_projection_pending(struct task_struct *task);




/* Project an already-present PTE without advancing task execution state. */
int lkl_ext_user_project_page(struct lkl_external_task *task, u64 address);
/* Child PREPARED image: parent owns the CPU and child mm is attached. */
int lkl_ext_user_project_page_mm_cpu_held(struct mm_struct *mm, u64 address);
long lkl_ext_user_page_fault(struct lkl_external_task *task, u64 address,
			     u32 error_code, struct lkl_ext_user_regs *regs);




int lkl_ext_user_copy_from_task(struct lkl_external_task *task,
				u64 address, void *to, u64 size, u64 *copied);
int lkl_ext_user_page_backing(struct lkl_external_task *task, u64 address,
			      u64 *physical_offset);
int lkl_ext_user_page_state(struct lkl_external_task *task, u64 address,
			    struct lkl_ext_user_page_state *state);



/* Implemented by the signal slice; entry calls this until exit work is clear. */
int lkl_ext_user_exit_to_user(struct lkl_external_task *task,
			      struct lkl_ext_user_regs *regs);
long lkl_ext_user_rt_sigreturn(struct lkl_external_task *task,
			       struct lkl_ext_user_regs *regs);
void lkl_ext_user_set_sync_fault(struct lkl_external_task *task, int signal,
				 int code, u64 address, u32 trap_number,
				 u32 error_code);

#endif /* _ASM_LKL_EXT_USER_H */
