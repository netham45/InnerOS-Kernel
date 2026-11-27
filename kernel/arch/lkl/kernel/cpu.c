#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/hash.h>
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

/* Patch 0366: opt-in, lease-keyed kthread courtesy. */
static bool lkl_courtesy_lease __read_mostly;
static DECLARE_WAIT_QUEUE_HEAD(lkl_courtesy_wait);

static int __init lkl_courtesy_lease_setup(char *str)
{
	return !kstrtobool(str, &lkl_courtesy_lease);
}
__setup("lkl_courtesy_lease=", lkl_courtesy_lease_setup);

/*
 * This structure is used to get access to the "LKL CPU" that allows us to run
 * Linux code. Because we have to deal with various synchronization requirements
 * between idle thread, system calls, interrupts, "reentrancy", CPU shutdown,
 * imbalance wake up (i.e. acquire the CPU from one thread and release it from
 * another), we can't use a simple synchronization mechanism such as (recursive)
 * mutex or semaphore. Instead, we use a mutex and a bunch of status data plus a
 * semaphore.
 */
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


/* ---- lease accounting: stalls, slices, phases, irqs, holds ---- */
#include "cpu_acct.inc"

/* ---- the CPU lease: get/try_get/put, owner change ---- */
#include "cpu_lease.inc"

/* ---- accounting snapshots and per-syscall step accounting ---- */
#include "cpu_snapshots.inc"

/* ---- host-op bracketing, lease peek, irq pump, courtesy, shutdown, init ---- */
#include "cpu_irq.inc"

/* Lease-owner check support (irq.c): the host thread that holds the CPU lease right now (0 = nobody), read without the lock. */
unsigned long lkl_cpu_lease_owner(void)
{
	return (unsigned long)READ_ONCE(cpu.owner);
}
