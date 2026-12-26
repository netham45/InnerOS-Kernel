#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/hash.h>
#include <linux/unaligned.h>
#include <linux/kasan.h>
#include <linux/memblock.h>
#include <linux/sched/stat.h>
#include <linux/workqueue.h>
#include <asm/host_ops.h>
#include <asm/cpu.h>
#include <asm/thread_info.h>
#include <asm/unistd.h>
#include <asm/sched.h>
#include <asm/vdso.h>
#include <asm/syscalls.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/wait.h>
#include <linux/init.h>
#include <linux/sched/rt.h>
#include <linux/sched/topology.h>
#include <linux/sched/task.h>
#ifdef CONFIG_LKL_SMP
#include <asm/external_tasks.h>
#include <asm/smp.h>
#include <asm/vcpu.h>
#endif

/* Patch 0366: opt-in, lease-keyed kthread courtesy. */
#ifndef CONFIG_LKL_SMP
static bool lkl_courtesy_lease __read_mostly;
static DECLARE_WAIT_QUEUE_HEAD(lkl_courtesy_wait);

static int __init lkl_courtesy_lease_setup(char *str)
{
	return !kstrtobool(str, &lkl_courtesy_lease);
}
__setup("lkl_courtesy_lease=", lkl_courtesy_lease_setup);
#endif

#ifdef CONFIG_LKL_SMP
enum lkl_carrier_bits {
	LKL_IDLE_WAITING	= BIT(0), /* clear = RUNNING */
	LKL_IDLE_CREDIT		= BIT(1),
	LKL_IDLE_NOMINATED	= BIT(2),
	LKL_IDLE_READY		= BIT(3),
	LKL_IDLE_RETIRE		= BIT(4),
	LKL_IDLE_CANCELLED	= BIT(5),
};
#endif

/*
 * This structure is used to get access to the "LKL CPU" that allows us to run
 * Linux code. Because we have to deal with various synchronization requirements
 * between idle thread, system calls, interrupts, "reentrancy", CPU shutdown,
 * imbalance wake up (i.e. acquire the CPU from one thread and release it from
 * another), we can't use a simple synchronization mechanism such as (recursive)
 * mutex or semaphore. Instead, we use a mutex and a bunch of status data plus a
 * semaphore.
 */
#ifdef CONFIG_LKL_SMP
struct lkl_cpu {
	/* The UP IRQ bitmap uses this latch; SMP posts directly to events. */
	bool irqs_pending;
	unsigned long events;
	unsigned int id;
	struct task_struct *idle_host;
	unsigned int carrier_wake;
	unsigned long deferred_idle_wakes;
	struct lkl_sem *target_sem;
	unsigned int target_sleepers;
	bool target_handoff, last_grant_targeted;
	unsigned int owner_state, owner_key;
	/* Oldest undelivered IRQ: SMP packs the attribution kind in bits 0..2. */
	u64 irq_pend_tsc;
	unsigned int irq_pend_owner;
	/* Strict grants reserve an otherwise unowned slot for a sleeper. */
	unsigned int handoffs;
	/*
	 * TSC at which the newest reservation was made, and how many arrivals
	 * have barged past it since a woken sleeper last took the CPU (see
	 * LKL_CPU_HANDOFF_EXPIRE_TSC).
	 */
	u64 handoff_tsc;
	unsigned int handoff_barges;
	/* no of times the current thread got the CPU */
	unsigned int count;
	/* Releasers between their owner clear and their last wake-up: they
	 * hold off the teardown of the primitives, as cpu_shutdown_gate does. */
	unsigned int releasing;
	/* Native TD plus LKL_OWNER_SLOW; zero TD means unowned. */
	unsigned long owner_word;
	int owner_pid;
	char owner_comm[16] __aligned(8);
	unsigned long owner_work_func;
	/*
	 * Always-on lease accounting (see lkl_cpu_acct_hold_begin()): TSC of
	 * the current hold's outermost acquisition, and the hold kind + 1
	 * declared by the entry point that took it (0 = none declared).
	 */
	u64 acct_start;
	unsigned int acct_hint;
	/* Return addresses of the lkl_cpu_get() that began the current hold. */
	unsigned long acct_pc, acct_caller_pc;
	/* Tasks that stepped aside here for a thread in line (lkl_cpu_courtesy_sleep). */
	wait_queue_head_t courtesy_wait;
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	u64 hold_start_ns;
	unsigned int profile_index;
#endif
} ____cacheline_aligned_in_smp;

static struct lkl_cpu lkl_cpus[NR_CPUS];

#define LKL_OWNER_SLOW 1UL

static inline lkl_thread_t lkl_cpu_owner_tid(const struct lkl_cpu *cpu)
{
	return READ_ONCE(cpu->owner_word) & ~LKL_OWNER_SLOW;
}

/*
 * cpu_lock serializes slow transitions, not Linux execution. The strict
 * any-token FIFO has one reserved slot per notification. The advisory
 * FIFO counts notifications independently, with no claim on a slot.
 */
static struct lkl_mutex *cpu_lock;
static struct lkl_sem *cpu_sem, *cpu_advisory_sem, *cpu_shutdown_sem;
static unsigned int cpu_sleepers, cpu_advisory_sleepers;
static unsigned int cpu_advisory_notified, cpu_advisory_turn;
/* All live registrations, including notifications not yet acknowledged. */
static unsigned int cpu_waiters_total;
static unsigned int cpu_max_waiters;
/* The CPUs whose tasks step aside for a thread in line (lkl_cpu_courtesy_sleep), until one has it (lkl_cpu_courtesy_wake). */
static unsigned long cpu_courtesy;

/*
 * Keep host primitives alive while accessors run or sleep. Shutdown adds a
 * sentinel to the reference count to reject new acquirers; actual destruction
 * waits for pre-existing references (including grants and posts) to drain.
 *
 * Every CPU shares this count, so a call without contention doesn't touch it:
 * an acquisition that takes a free token is covered by the ownership itself
 * (claim, then look for the sentinel), a release by its token's `releasing`.
 */
#define MAX_THREADS 1000000U
static unsigned int cpu_shutdown_gate ____cacheline_aligned_in_smp;

static unsigned int lkl_cpu_count __read_mostly = 1;

static int __init lkl_ncpus_setup(char *str)
{
	int count;

	if (kstrtoint(str, 0, &count))
		return -EINVAL;
	lkl_cpu_count = clamp(count, 1, NR_CPUS);
	return 0;
}
early_param("lkl_ncpus", lkl_ncpus_setup);

void __init lkl_cpu_finalize_count(void)
{
	lkl_cpu_count = min(lkl_cpu_count, lkl_vcpu_count());
	lkl_smp_init_cpu_maps();
}

unsigned int lkl_ncpus(void)
{
	return READ_ONCE(lkl_cpu_count);
}

static inline bool lkl_cpu_valid(int nr)
{
	return (unsigned int)nr < lkl_ncpus();
}

unsigned long lkl_cpu_owner(int nr)
{
	return lkl_cpu_valid(nr) ? lkl_cpu_owner_tid(&lkl_cpus[nr]) : 0;
}

unsigned long lkl_cpu_lease_owner(void)
{
	return lkl_cpu_owner(0);
}

static inline bool lkl_cpu_thread_equal(lkl_thread_t a, lkl_thread_t b)
{
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
	/* The FreeBSD 11/14 and PS5 host ops use the td pointer as the token:
	 * host_op_thread_self() returns curthread and thread_equal() is a == b.
	 * Avoid an indirect call on every held-token query. */
	return a == b;
#else
	return lkl_ops->thread_equal(a, b);
#endif
}

/* Foreign host callbacks can inspect the owner table, but must not read
 * td_emuldata: they never installed a current record.
 */
static int lkl_cpu_scan_owner(lkl_thread_t self)
{
	unsigned int nr;

	for (nr = 0; nr < lkl_ncpus(); nr++) {
		lkl_thread_t owner = lkl_cpu_owner_tid(&lkl_cpus[nr]);

		if (owner && lkl_cpu_thread_equal(owner, self))
			return nr;
	}
	return -1;
}

int lkl_cpu_self_host(void)
{
	if (!READ_ONCE(lkl_ops) || !READ_ONCE(lkl_smp_ops.version))
		return -1;
	return lkl_cpu_scan_owner(lkl_ops->thread_self());
}

static int lkl_cpu_find(lkl_thread_t self)
{
	struct thread_info *ti = current_thread_info();
	lkl_thread_t owner;
	unsigned int nr;

	/*
	 * Usually the current task's CPU is the held token. A handoff may,
	 * however, publish the new owner before the waking native thread
	 * installs that CPU's thread_info; its old slot may still name a task
	 * with tid == self on a different CPU. Neither a mismatched owner nor
	 * a missing slot proves that this thread owns no token.
	 */
	if (ti) {
		nr = READ_ONCE(ti->cpu);
		if (lkl_cpu_valid(nr)) {
			owner = lkl_cpu_owner_tid(&lkl_cpus[nr]);
			if (owner && lkl_cpu_thread_equal(owner, self))
				return nr;
		}
	} else if (lkl_thread_outside()) {
		/* Every call from user code asks here first: without this it
		 * reads the owner words all other CPUs keep writing. */
		return -1;
	}
	/* Only the unusual handoff/unknown-slot path scans other CPUs. */
	return lkl_cpu_scan_owner(self);
}

int lkl_cpu_self(void)
{
	/* DEAD may be raised by the core before any host ops were installed. */
	if (!READ_ONCE(lkl_ops) || !READ_ONCE(lkl_smp_ops.version))
		return -1;
	return lkl_cpu_find(lkl_ops->thread_self());
}

bool lkl_cpu_held_by_self(void)
{
	return lkl_cpu_self() >= 0;
}

/* Only a holder may access transient accounting; UP uses a constant index. */
static __always_inline struct lkl_cpu *lkl_cpu_this(void)
{
	int nr = lkl_cpu_self();

	return nr >= 0 ? &lkl_cpus[nr] : NULL;
}
/*
 * Owner attribution for the lease trace costs a task/comm copy per acquire
 * and a callback test per get/put; the lean perf build (-DLKL_PERF_LEAN=1)
 * compiles it out.  The callback is only ever installed by diagnostic builds.
 */
#if defined(LKL_PERF_LEAN) && LKL_PERF_LEAN
#define LKL_CPU_OWNER_TRACE 0
#else
#define LKL_CPU_OWNER_TRACE 1
#endif

#if LKL_CPU_OWNER_TRACE
static void lkl_cpu_record_owner_task(struct lkl_cpu *cpu)
{
	struct thread_info *ti = current_thread_info();
	struct work_struct *work;
	size_t i;

	if (!ti || !ti->task) {
		cpu->owner_pid = 0;
		cpu->owner_comm[0] = 0;
		cpu->owner_work_func = 0;
		return;
	}
	work = current_work();
	cpu->owner_work_func = work ? (unsigned long)READ_ONCE(work->func) : 0;
	cpu->owner_pid = READ_ONCE(ti->task->pid);
	for (i = 0; i < sizeof(cpu->owner_comm); i++)
		WRITE_ONCE(cpu->owner_comm[i], READ_ONCE(ti->task->comm[i]));
}

/* A diagnostic callback never waits for CPU ownership. */
#define LKL_CPU_TRACE(cpu, op, thread) do { \
	if (lkl_ops->cpu_lease_trace) \
		lkl_ops->cpu_lease_trace(op, thread, (cpu)->owner_pid, \
			(cpu)->owner_comm, \
			(unsigned long)__builtin_return_address(0), \
			0UL /* never __builtin_return_address(1): the caller may have no frame pointer */); \
} while (0)
#else
#define LKL_CPU_TRACE(cpu, op, thread) do { } while (0)
#endif

/*
 * Always-on CPU-lease accounting.  Unlike the owner trace above it is not
 * gated by LKL_PERF_LEAN, PS5_HOTPATH, LKL_EXT_DIAGNOSTIC or the
 * cpu_lease_trace callback: it is a handful of plain adds on state that is
 * already protected, plus one rdtsc at the start and one at the end of each
 * hold (about 33 cycles each).
 *
 * A hold is one outermost ownership interval of the lease.  It begins when
 * cpu.owner goes from none to some (__cpu_try_get_lock() acquiring an
 * unowned CPU for lkl_cpu_get(), lkl_cpu_try_get() or lkl_cpu_try_run_irq())
 * and ends when the outermost release (__lkl_cpu_put() taking cpu.count to
 * zero) clears the owner.  Nested gets by the owner and lkl_cpu_change_owner()
 * hand-offs (the lease passing between host threads on a task
 * switch) happen inside one hold and neither split nor start a hold, so one
 * hold may span several host threads and run several Linux tasks.  gets
 * counts holds begun; holds[kind] and held_tsc[kind] count holds ended and
 * their begin-to-release TSC cycles, so a hold in flight is in gets only.
 *
 * The kind is decided when the hold ends.  The entry point that took the
 * lease may declare it (lkl_cpu_acct_hint(): external-task syscall, fault or
 * other entries, the interrupt path, the boot thread); otherwise the context
 * of the releasing task decides: interrupt context, the idle task, a kernel
 * thread, anything else (external-task bookkeeping).
 *
 * Waiters include all registered sleeps and unacknowledged notifications.
 * A get that blocked adds its blocked time to the statistics of the token
 * it eventually acquired.
 */
static unsigned int lkl_cpu_waiters(void)
{
	return READ_ONCE(cpu_waiters_total);
}
#else

struct lkl_cpu {
	/* lock that protects the CPU status data */
	struct lkl_mutex *lock;
	/*
	 * Since we must free the cpu lock during shutdown we need a
	 * synchronization algorithm between lkl_cpu_shutdown() and the CPU
	 * access functions since lkl_cpu_get() gets called from thread
	 * destructor callback functions which may be scheduled after
	 * lkl_cpu_shutdown() has freed the cpu lock.
	 *
	 * An atomic counter is used to keep track of the number of running
	 * CPU access functions and allow the shutdown function to wait for
	 * them.
	 *
	 * The shutdown functions adds MAX_THREADS to this counter which allows
	 * the CPU access functions to check if the shutdown process has
	 * started.
	 *
	 * This algorithm assumes that we never have more the MAX_THREADS
	 * requesting CPU access.
	 */
	#define MAX_THREADS 1000000
	unsigned int shutdown_gate;
	bool irqs_pending;
	/* TSC at which the oldest still undelivered deferred IRQ was posted. */
	u64 irq_pend_tsc;
	unsigned int irq_pend_owner;
	/* no of threads waiting the CPU */
	unsigned int sleepers;
	/*
	 * Releases that woke a sleeper and still reserve the unowned CPU for
	 * it.  Without the reservation a host thread that releases and
	 * immediately reacquires the CPU (a driver servicing back-to-back
	 * external syscalls) wins every race and starves the sleepers.
	 */
	unsigned int handoffs;
	/*
	 * TSC at which the newest reservation was made, and how many arrivals
	 * have barged past it since a woken sleeper last took the CPU (see
	 * LKL_CPU_HANDOFF_EXPIRE_TSC).
	 */
	u64 handoff_tsc;
	unsigned int handoff_barges;
	/* no of times the current thread got the CPU */
	unsigned int count;
	/* current thread that owns the CPU */
	lkl_thread_t owner;
	int owner_pid;
	char owner_comm[16];
	unsigned long owner_work_func;
#if defined(LKL_PF) && LKL_PF
	/* Published by the holder, never followed through a remote task pointer. */
	int pf_owner_pid;
	unsigned int pf_owner_state, pf_owner_key;
	char pf_owner_comm[16];
#endif
	/*
	 * Always-on lease accounting (see lkl_cpu_acct_hold_begin()): TSC of
	 * the current hold's outermost acquisition, and the hold kind + 1
	 * declared by the entry point that took it (0 = none declared).
	 */
	u64 acct_start;
	unsigned int acct_hint;
	/* Return addresses of the lkl_cpu_get() that began the current hold. */
	unsigned long acct_pc, acct_caller_pc;
#if defined(PS5_HOTPATH) && PS5_HOTPATH
	u64 hold_start_ns;
	unsigned int profile_index;
#endif
	/* semaphore for threads waiting the CPU */
	struct lkl_sem *sem;
	/* semaphore used for shutdown */
	struct lkl_sem *shutdown_sem;
} cpu;

#if defined(LKL_PF) && LKL_PF
/* Only the lease holder calls this: its own task cannot exit underneath it.
 * Readers outside the lease may see mixed fields, but never a dangling task. */
static void lkl_cpu_pf_task_snapshot(void)
{
	struct thread_info *ti = current_thread_info();
	struct task_struct *task = ti ? READ_ONCE(ti->task) : NULL;
	size_t i;

	if (!task) {
		WRITE_ONCE(cpu.pf_owner_pid, 0);
		WRITE_ONCE(cpu.pf_owner_state, 0);
		WRITE_ONCE(cpu.pf_owner_key, 0);
		WRITE_ONCE(cpu.pf_owner_comm[0], 0);
		return;
	}
	WRITE_ONCE(cpu.pf_owner_pid, READ_ONCE(task->pid));
	WRITE_ONCE(cpu.pf_owner_state, READ_ONCE(task->__state));
	WRITE_ONCE(cpu.pf_owner_key, READ_ONCE(task->thread.acct_key));
	for (i = 0; i < sizeof(cpu.pf_owner_comm); i++)
		WRITE_ONCE(cpu.pf_owner_comm[i], READ_ONCE(task->comm[i]));
}
#endif

static struct lkl_cpu_acct_mn cpu_acct_mn = { .version = 1 };

/* Called under cpu.lock only for the oldest pending IRQ in a batch. */
static __always_inline void lkl_cpu_mn_irq_pending(void)
{
	unsigned int kind = cpu.acct_hint;

	cpu.irq_pend_owner = cpu.count && kind &&
		kind <= LKL_CPU_ACCT_HOLD_KINDS ?
		kind - 1 : LKL_CPU_ACCT_HOLD_KINDS;
}
/*
 * Owner attribution for the lease trace costs a task/comm copy per acquire
 * and a callback test per get/put; the lean perf build (-DLKL_PERF_LEAN=1)
 * compiles it out.  The callback is only ever installed by diagnostic builds.
 */
#if defined(LKL_PERF_LEAN) && LKL_PERF_LEAN
#define LKL_CPU_OWNER_TRACE 0
#else
#define LKL_CPU_OWNER_TRACE 1
#endif

#if LKL_CPU_OWNER_TRACE
static void lkl_cpu_record_owner_task(void)
{
	struct thread_info *ti = current_thread_info();
	struct work_struct *work;
	size_t i;

	if (!ti || !ti->task) {
		cpu.owner_pid = 0;
		cpu.owner_comm[0] = 0;
		cpu.owner_work_func = 0;
		return;
	}
	work = current_work();
	cpu.owner_work_func = work ? (unsigned long)READ_ONCE(work->func) : 0;
	cpu.owner_pid = READ_ONCE(ti->task->pid);
	for (i = 0; i < sizeof(cpu.owner_comm); i++)
		WRITE_ONCE(cpu.owner_comm[i], READ_ONCE(ti->task->comm[i]));
}

/* A diagnostic callback never waits for CPU ownership. */
#define LKL_CPU_TRACE(op, thread) do { \
	if (lkl_ops->cpu_lease_trace) \
		lkl_ops->cpu_lease_trace(op, thread, cpu.owner_pid, \
			cpu.owner_comm, \
			(unsigned long)__builtin_return_address(0), \
			0UL /* never __builtin_return_address(1): the caller may have no frame pointer */); \
} while (0)
#else
#define LKL_CPU_TRACE(op, thread) do { } while (0)
#endif

/*
 * Always-on CPU-lease accounting.  Unlike the owner trace above it is not
 * gated by LKL_PERF_LEAN, PS5_HOTPATH, LKL_EXT_DIAGNOSTIC or the
 * cpu_lease_trace callback: it is a handful of plain adds on state that is
 * already protected, plus one rdtsc at the start and one at the end of each
 * hold (about 33 cycles each).
 *
 * A hold is one outermost ownership interval of the lease.  It begins when
 * cpu.owner goes from none to some (__cpu_try_get_lock() acquiring an
 * unowned CPU for lkl_cpu_get(), lkl_cpu_try_get() or lkl_cpu_try_run_irq())
 * and ends when the outermost release (__lkl_cpu_put() taking cpu.count to
 * zero) clears the owner.  Nested gets by the owner and lkl_cpu_change_owner()
 * hand-offs (the lease passing between host threads on a task
 * switch) happen inside one hold and neither split nor start a hold, so one
 * hold may span several host threads and run several Linux tasks.  gets
 * counts holds begun; holds[kind] and held_tsc[kind] count holds ended and
 * their begin-to-release TSC cycles, so a hold in flight is in gets only.
 *
 * The kind is decided when the hold ends.  The entry point that took the
 * lease may declare it (lkl_cpu_acct_hint(): external-task syscall, fault or
 * other entries, the interrupt path, the boot thread); otherwise the context
 * of the releasing task decides: interrupt context, the idle task, a kernel
 * thread, anything else (external-task bookkeeping).
 *
 * waiters = cpu.sleepers + cpu.handoffs: host threads that registered to
 * block for the lease and have not yet re-taken it, i.e. incremented before
 * blocking and decremented after waking.  It is sampled into waiters_hist at
 * every hold begin.  A get that had to block adds its blocked time (from just
 * before sem_down() to acquisition) to wait_tsc and counts one wait; blocked
 * time between the cpu.lock contention and the decision to sleep is not
 * included.
 *
 * All counters are updated with cpu.lock held (every begin and end path
 * already holds it); the hint is written by the lease owner and read under
 * cpu.lock by the releasing owner, hand-offs being ordered by cpu.lock.
 * lkl_ext_user_cpu_acct_snapshot() reads without any lock.
 */
static struct lkl_cpu_acct_snapshot cpu_acct = { .version = 1 };

/* Lease-owner check support (irq.c): the host thread that holds the CPU lease right now (0 = nobody), read without the lock. */
unsigned long lkl_cpu_lease_owner(void)
{
	return (unsigned long)READ_ONCE(cpu.owner);
}

unsigned int lkl_ncpus(void)
{
	return 1;
}

unsigned long lkl_cpu_owner(int nr)
{
	return nr == 0 ? lkl_cpu_lease_owner() : 0;
}

int lkl_cpu_self(void)
{
	lkl_thread_t self, owner;

	/* DEAD may be raised by the core before any host ops were installed. */
	if (!READ_ONCE(lkl_ops))
		return -1;
	self = lkl_ops->thread_self();
	owner = READ_ONCE(cpu.owner);
	return owner && lkl_ops->thread_equal(owner, self) ? 0 : -1;
}

bool lkl_cpu_held_by_self(void)
{
	return lkl_cpu_self() >= 0;
}

#endif


/* ---- lease accounting: stalls, slices, phases, irqs, holds ---- */
#include "cpu_acct.inc"

/* ---- the CPU lease: get/try_get/put, owner change ---- */
#include "cpu_lease.inc"

/* ---- accounting snapshots and per-syscall step accounting ---- */
#include "cpu_snapshots.inc"

/* ---- host-op bracketing, lease peek, irq pump, courtesy, shutdown, init ---- */
#include "cpu_irq.inc"
