#ifndef _ASM_LKL_PROCESSOR_H
#define _ASM_LKL_PROCESSOR_H

#include <asm/debugreg.h>
#include <asm/ext_user.h>
#ifdef CONFIG_LKL_SMP
#include <uapi/asm/host_ops.h>
#endif

struct mm_struct;
struct folio;
#include <asm/ptrace.h>
struct task_struct;

#ifdef CONFIG_LKL_SMP
void lkl_cpu_relax_irq(void);

/* The vCPU is a lease, not a permanently running host thread. */
bool lkl_vcpu_is_preempted(int cpu);
#define vcpu_is_preempted lkl_vcpu_is_preempted

static inline void cpu_relax(void)
{
	lkl_cpu_relax_irq();
	asm volatile("pause" ::: "memory");
}
#else
static inline void cpu_relax(void)
{
	unsigned long flags;

	/* since this is usually called in a tight loop waiting for some
	 * external condition (e.g. jiffies) lets run interrupts now to allow
	 * the external condition to propagate */
	local_irq_save(flags);
	local_irq_restore(flags);
}
#endif

#define current_text_addr() ({ __label__ _l; _l: &&_l; })

static inline unsigned long thread_saved_pc(struct task_struct *tsk)
{
	return 0;
}

static inline void prepare_to_copy(struct task_struct *tsk)
{
}

#ifdef CONFIG_ARCH_STACKWALK
unsigned long __get_wchan(struct task_struct *p);
#else
static inline unsigned long __get_wchan(struct task_struct *p)
{
	return 0;
}
#endif

static inline void flush_thread(void)
{
}

struct lkl_ext_user_fault_state {
	int signal;
	int code;
	u64 address;
	u32 trap_number;
	u32 error_code;
	bool pending;
	u32 logged;		/* fault signals this task took (mm_fault.inc lkl_kernel_fault_signal: its rate limit is per task) */
};

#ifdef CONFIG_ARCH_STACKWALK
/* The native sleeper owns its frame until this bounded snapshot is taken. */
#define LKL_SLEEP_TRACE_MAX 8
extern bool lkl_sleep_stack_on;
void lkl_capture_sleep_stack(struct task_struct *p, unsigned long frame);
#endif

struct vm_area_struct;
struct thread_struct {
	struct pt_regs regs;
	struct lkl_ext_user_xstate *xstate;	/* own allocation, not in task_struct (ext_user/xstate.c) */
	struct lkl_ext_user_xstate_ops xstate_ops;
	struct lkl_native_thread xstate_ctx;
	int xstate_error;
	bool native_traps_stale;	/* debugregs changed, or a new native thread: lkl_ext_user_sync_traps() */
	struct lkl_native_traps native_traps;	/* what the native thread was given */
	struct lkl_debugregs debugregs;
	u64 fs_base;
	u64 gs_base;
	const void *pipe_wrote, *pipe_read;	/* the pipes this thread wrote to and read from last: compared, never followed (fs/pipe.c) */
	bool read_file;		/* it has read a file since it last wrote to a pipe */
	bool asks_reader;	/* what it wrote to a pipe last came right after a file read */
	bool awaited;		/* its next sleep is for the answer to that */
	u64 answers_until;	/* until then it is one that gives such answers (sched_clock()) */
	u16 fs_sel, gs_sel;	/* Linux-visible selectors (0 = base-driven; 0x63 / 0x6b / 0x73 = TLS slot 0 / 1 / 2), see struct lkl_ext_user_regs */
	u16 fs_nat, gs_nat;	/* the native selectors last handed to the register image for them (a different one in the next image is the program's own load) */
	u8 fs_hint, gs_hint;	/* 1 + the TLS slot last loaded into %fs / %gs by the program (0 = none): set_thread_area maps a native index to it when the register has since been reloaded (stock Wine zeroes %fs after reading it) */
	u16 cs64, ss64;		/* the native 64-bit user cs/ss, learned from the register image whenever it is not an LDT selector */
	bool ia32_process;	/* ELF address width; independent of the current code segment */
	bool ia32_syscall;	/* entry ABI (also int80 issued by an ELF64 task) */
	u64 tls[3];		/* Linux's TLS array: set_thread_area entries 12..14 (hardware descriptors; 0 = empty) */
	u16 tls_alias[3];	/* LDT index of the alias of slot k (0 = none): a descriptor the native flat FS/GS cannot stand in for is loaded through it (ext_user/ldt.c) */
	u64 ldt_applied;	/* serial of the mm LDT last projected to this task's native process (0 = none) */
	u32 ldt_applied_n;	/* entries that projection covered (so a shrink zeroes the tail) */
	struct vm_area_struct *fault_vma;	/* the VMA a native page fault is projecting under the per-VMA read lock (no mmap_lock): ext_user/mm_fault.inc lkl_kernel_vma_at; NULL otherwise */
	struct lkl_ext_user_fault_state fault;
	u64 cr2;
#ifdef CONFIG_ARCH_STACKWALK
	unsigned long sleep_trace[LKL_SLEEP_TRACE_MAX];
	unsigned long sleep_trace_switches;
	u8 sleep_trace_n;
#endif
	u64 pf_last;		/* page number of this thread previous write fault on an anonymous/shmem mapping (sequential prefault, ext_user/mm_fault.inc) */
	u8 pf_run;		/* consecutive sequential write faults */
	struct lkl_ext_user_lifecycle lifecycle;
	u64 ext_user_signal_deliveries;
	u64 ext_user_signal_returns;
	struct task_struct *lifecycle_child_task;
	long ext_user_action;
	struct lkl_ext_user_regs *ext_user_regs;
	bool ext_user_is_syscall;
#if defined(LKL_PF) && LKL_PF
	struct lkl_pf_sys_stages *pf_sys;	/* owned by this native syscall frame */
#endif
	bool lkl_umh_exec;	/* this task is the core's usermode-helper child between lkl_umh_child_prepare() and the end of its exec: a helper it requests fails fast (umh.c) */
	const struct lkl_ext_user_segemu *ext_user_segemu;	/* set for one lkl_ext_run: a decoded #GP to complete (ldt.c lkl_segemu_apply) */
	/* Lease accounting (cpu_acct.h): task key + 1 (0 = none) and the
	 * cycles this task has spent switched out. */
	u16 acct_key;
	u64 acct_off_start, acct_off_total;
#if defined(LKL_PF) && LKL_PF
	u64 pf_seen_window;	/* +1 so zero means no recorded identity */
#endif
	u32 map_shortage_retries;	/* consecutive page faults of this task answered -EAGAIN (the host had no page for the native mapping): bounded, then SIGBUS */
	/* Patch 0338: do_exit step being executed (1..20, see kernel/exit.c;
	 * 0 = not exiting) and the three innermost return addresses of the
	 * last schedule() the task entered (caller chain of its sleep), for
	 * the stuck-task snapshot.  Plain stores by the task itself. */
	u8 exit_stage;
	/* The innermost return addresses of the last schedule() and, with the diagnostic knob, the TSC at which the task entered it (census
	 * blocked_since_ms).  Plain stores by the task itself.  KCFLAGS=-DLKL_SLEEP_DIAG=1 (default OFF: it adds work to every context switch) keeps
	 * twelve frames and the timestamp.  Hung-task detection also keeps twelve frames and no timestamp: they are the stack a hung-task report, /proc/<pid>/stack
	 * and wchan print for a task asleep without the full capture (kernel/arch/lkl/kernel/stacktrace.c lkl_sleep_chain); the six extra frames cost a few
	 * loads per schedule().  Otherwise six frames and no timestamp. */
#if defined(LKL_SLEEP_DIAG) || defined(CONFIG_DETECT_HUNG_TASK)
#define LKL_SLEEP_PC_N 12
#else
#define LKL_SLEEP_PC_N 6
#endif
	unsigned long sleep_pc[LKL_SLEEP_PC_N];
#ifdef LKL_SLEEP_DIAG
	u64 sleep_tsc;
#endif
	struct lkl_external_task *ext_user_task;
	bool ext_user_active;
	u64 vcpu_mask;		/* sched_setaffinity's virtual CPU mask (asm/vcpu.h); 0 = every virtual CPU */
	u64 sigstat_sent[8];	/* sigstat.c: send time (ns, 0 = none) per tracked signal while it is pending; written only with the stats on */
	bool ext_user_parked;	/* runnable, on the runqueue, and running USER code outside the lease (lkl_sched_park/unpark, kernel/sched/core.c): it needs no Linux context switch until its next entry */
	struct lkl_external_task *ident_handle;	/* identity fast path: set by lkl_ext_user_end_cpu_held when the task wants a fresh snapshot, consumed and cleared at the final lease release; meaningful only while this task holds the lease */
	bool ext_user_uaccess;
	bool lkl_hostcall;	/* inside lkl_syscall(): the host passes kernel/host pointers (kernel/arch/lkl/kernel/ext_user/uaccess_policy.h) */
	struct mm_struct *ext_user_atomic_miss_mm;	/* identity token (never dereferenced): the mm of this task's last failed atomic user access; its next sleeping access on that mm passes the barrier (uaccess_fair.h) */
	/* uaccess.c: kernel addresses of virtio-gpu window pages that this task's sleepable accesses resolved, for its atomic retries (kaddr is never dereferenced unless mm_id and generation still match) */
#define LKL_WINDOW_KADDR_SLOTS 4
	struct lkl_window_kaddr {
		struct mm_struct *mm;
		u64 mm_id;
		u64 generation;
		unsigned long pfn;
		void *kaddr;
		bool writable;
	} ext_user_window[LKL_WINDOW_KADDR_SLOTS];
	unsigned int ext_user_window_next;
#ifdef LKL_FUTEX_WORD_PROBE
	/* Exact atomic get_user() value during one sampled futex_waitv. */
	unsigned long futex_probe_addr;
	u32 futex_probe_word;
	u64 futex_probe_waits, futex_probe_eagain;
	bool futex_probe_active, futex_probe_seen;
#endif
#ifdef CONFIG_LKL_SMP
	u64 detached_since_ns;
	atomic64_t pending_user_ns;
	atomic64_t pending_kernel_ns;
	bool ext_direct_blocked;	/* protected by pi_lock */
	/* Linux publishes requested under rq/pi_lock; native thread locking
	 * serializes applied across direct wake and user-return. */
	struct lkl_host_priority host_priority;
	void *host_priority_handle;
	u64 host_priority_generation;
	struct lkl_uaccess_cache {
		struct mm_struct *mm;
		struct page *page;	/* not held: only good after a check of the PTE (ext_user/uaccess.c) */
		u64 mm_id;
		unsigned long base;
		u64 generation;
		bool writable;
	} ext_user_uaccess_cache;
#endif
	bool lifecycle_pending;
	bool lifecycle_taken;
	bool ext_user_exec_inplace;
#ifdef CONFIG_LKL_OBSERVABILITY
	u64 kobs_syscall_start_ns;
	s64 kobs_syscall_nr;
	s16 kobs_syscall_row;
	bool kobs_syscall_active;
	bool kobs_syscall_rejected;
#endif
};

#define INIT_THREAD { }
#ifdef CONFIG_LKL_SMP
void lkl_sched_host_priority_changed(struct task_struct *p);
void lkl_sched_host_priority_apply(struct task_struct *p);
void lkl_sched_host_priority_init(struct task_struct *p);
int lkl_sched_host_priority_alloc(struct task_struct *p);
void lkl_sched_host_priority_free(struct task_struct *p);
#endif

#define task_pt_regs(tsk) (&(tsk)->thread.regs)

unsigned long lkl_ext_user_task_size(void);

/*
 * The library-call ABI still passes ordinary host pointers to the kernel.
 * Bound only native external-user tasks, whose Linux mm is projected into
 * the native endpoint's user address range.
 */
#define TASK_SIZE		(lkl_ext_user_active() ? \
				 lkl_ext_user_task_size() : ~0UL)
#define TASK_SIZE_MAX		(lkl_ext_user_active() ? \
				 LKL_EXT_USER_TASK_SIZE : ~0UL)
#ifndef CONFIG_MMU
#define TASK_UNMAPPED_BASE	0
#else
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
#define HAVE_ARCH_PICK_MMAP_LAYOUT 1
#define HAVE_ARCH_UNMAPPED_AREA
#define HAVE_ARCH_UNMAPPED_AREA_TOPDOWN
#define TASK_UNMAPPED_BASE	(lkl_ext_user_active() ? \
				 PAGE_ALIGN(TASK_SIZE / 3) : \
				 CONFIG_LKL_TASK_UNMAPPED_BASE)
#else
#define TASK_UNMAPPED_BASE	CONFIG_LKL_TASK_UNMAPPED_BASE
#endif
#define LKL_EXT_USER_STACK_TOP	(TASK_SIZE - 16 * PAGE_SIZE)
#define STACK_TOP		(lkl_ext_user_active() ? \
				 LKL_EXT_USER_STACK_TOP : \
				 CONFIG_LKL_MEMORY_START - 16 * PAGE_SIZE)
/* exec allocates arguments before choosing the new ELF personality.  The
 * temporary stack must be above both ABIs: relocate_vma_down cannot move up. */
#define STACK_TOP_MAX		(lkl_ext_user_active() ? \
				 LKL_EXT_USER_TASK_SIZE - 16 * PAGE_SIZE : \
				 STACK_TOP)

void start_thread(struct pt_regs *regs, unsigned long entry,
		  unsigned long stack);
#endif // CONFIG_MMU

/*
 * force_sig_seccomp() reports si_call_addr = KSTK_EIP(current); Chromium's
 * SIGSYS trap handler rejects the signal ("Sanity checks are failing after
 * receiving SIGSYS") unless it equals the interrupted RIP. External user
 * tasks keep the guest registers in thread.regs (lkl_ext_regs_to_pt()).
 */
#define KSTK_EIP(tsk)	((tsk)->thread.regs.ip)
#define KSTK_ESP(tsk)	((tsk)->thread.regs.sp)

#endif
