// SPDX-License-Identifier: GPL-2.0-only
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <asm/thread_info.h>
#include <linux/spinlock.h>
#include <linux/sysctl.h>
#include <asm/host_ops.h>
#include <asm/lkl_stackwalk.h>
#include <asm/lkl_nofault.h>
#include <asm/sections.h>
#include <linux/stacktrace.h>
#include <linux/sched/debug.h>
#ifdef LKL_STACK_SELFTEST
#include <linux/init.h>
#include <linux/kthread.h>
#include <linux/moduleparam.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#endif

/*
 * Overlay of arch/lkl/kernel/stacktrace.c: the walkers are BOUNDED to the stack the current context really runs on.
 *
 * Upstream walks the frame-pointer chain "while (stack && stack - frame <= THREAD_SIZE)" (a bound in struct stack_frame units, i.e. 16 x THREAD_SIZE bytes) and
 * stops only when a frame points at itself.  In this port every Linux context runs on a private core-allocated stack ([guard page | stack pages] in the kernel
 * map) entered through lkl_call_on_stack(); the outermost frames chain into the native FreeBSD thread's frames or end in garbage, and the walk dereferenced a
 * bogus frame pointer one page past the end of the window.  That is a kernel-mode access to a KVA with no mapping in a NOFAULT map entry, which FreeBSD
 * answers with panic("vm_fault_lookup: fault on nofault entry") - pcb_onfault cannot catch it.  Every dump_stack() (the OOM report, WARN_ON, BUG, lockdep)
 * was therefore a HOST panic (found by the Windows Steam stress run on 14.4 at 2 GiB RAM: out_of_memory -> dump_header -> dump_stack -> show_stack).
 *
 * The bounds come from host_ops->thread_stack() (the core publishes the private stack of the running context); frames must be 8-byte aligned, strictly
 * ascending and entirely inside [base, base + size); without a usable window the walk stays inside the page of the current frame (asm/lkl_stackwalk.h).
 */
#if defined(CONFIG_PRINTK) || defined(CONFIG_STACKTRACE) || defined(CONFIG_ARCH_STACKWALK)
static void lkl_stack_bounds(unsigned long frame, unsigned long *lo, unsigned long *hi)
{
	unsigned long size = 0, base = 0;

	if (lkl_ops && lkl_ops->thread_stack)
		base = (unsigned long)lkl_ops->thread_stack(&size);
	lkl_stack_window(frame, base, size, lo, hi);
}
#endif

#ifdef CONFIG_ARCH_STACKWALK
bool lkl_sleep_stack_on __read_mostly = IS_ENABLED(LKL_SLEEP_DIAG);

#ifdef CONFIG_SYSCTL
static struct ctl_table lkl_sleep_stack_sysctls[] = {
	{
		.procname = "lkl_sleep_stack",
		.data = &lkl_sleep_stack_on,
		.maxlen = sizeof(lkl_sleep_stack_on),
		.mode = 0644,
		.proc_handler = proc_dobool,
	},
};

static int __init lkl_sleep_stack_init(void)
{
	register_sysctl_init("kernel", lkl_sleep_stack_sysctls);
	return 0;
}
late_initcall(lkl_sleep_stack_init);
#endif

/* __schedule() increments one of these before handing off the task. */
static unsigned long lkl_task_switches(struct task_struct *p)
{
	return READ_ONCE(p->nvcsw) + READ_ONCE(p->nivcsw);
}

struct capture_ctx {
	unsigned long *trace;
	unsigned int n;
};

static bool lkl_return_in_text(unsigned long addr)
{
	return addr > (unsigned long)_stext && addr <= (unsigned long)_etext;
}

static int capture_frame(void *data, unsigned long addr)
{
	struct capture_ctx *c = data;

	if (!lkl_return_in_text(addr))
		return 1;
	c->trace[c->n++] = addr;
	return c->n == LKL_SLEEP_TRACE_MAX;
}

/*
 * Called only for a real sleep, before the outgoing native thread drops its
 * Linux CPU. Its stack is not task->stack and a task stack ref does not pin
 * it. Save return addresses, not a pointer into the native stack: the host
 * can unwind an endpoint and reclaim/reuse its stack during DEAD teardown.
 */
void lkl_capture_sleep_stack(struct task_struct *p, unsigned long frame)
{
	struct capture_ctx c = { .trace = p->thread.sleep_trace };
	unsigned long lo, hi;

	lkl_stack_bounds(frame, &lo, &hi);
	lkl_stack_walk(frame, lo, hi, capture_frame, &c);
	p->thread.sleep_trace_switches = lkl_task_switches(p);
	WRITE_ONCE(p->thread.sleep_trace_n, c.n);
}

/* The most return addresses a sleeping task can show: the full capture (LKL_SLEEP_TRACE_MAX) or schedule()'s always-on record (LKL_SLEEP_PC_N). */
#define LKL_SLEEP_CHAIN_MAX (LKL_SLEEP_TRACE_MAX > LKL_SLEEP_PC_N ? LKL_SLEEP_TRACE_MAX : LKL_SLEEP_PC_N)

/* pi_lock excludes wakeups; the scheduler releases on_cpu after the copy. */
static bool lkl_task_asleep(struct task_struct *p)
{
	unsigned int state = READ_ONCE(p->__state);

	if (!state || state == TASK_WAKING || READ_ONCE(p->on_rq) ||
	    READ_ONCE(p->exit_state) || READ_ONCE(p->thread.ext_user_parked))
		return false;
#ifdef CONFIG_LKL_SMP
	if (smp_load_acquire(&p->on_cpu))
		return false;
#endif
	return true;
}

static unsigned int lkl_sleep_trace_count(struct task_struct *p)
{
	if (!lkl_task_asleep(p))
		return 0;
	/* A later sleep with capture off or a host jump cannot reuse a record. */
	if (p->thread.sleep_trace_switches != lkl_task_switches(p))
		return 0;
	return READ_ONCE(p->thread.sleep_trace_n);
}

/*
 * The innermost return addresses of the task's current sleep, copied into @entries (LKL_SLEEP_CHAIN_MAX); the caller holds pi_lock.
 * The full capture (lkl_sleep_stack_on) wins when it belongs to this sleep.  Without it (the production default: the capture costs work in every context switch) the
 * task still has thread.sleep_pc[]: schedule() rewrites them on every entry (kernel/sched/core.c lkl_note_sleep_site), and every sleep enters schedule(), so while the
 * task is asleep they are this sleep's frames.  That is what a hung-task report, /proc/<pid>/stack and wchan see.
 */
static unsigned int lkl_sleep_chain(struct task_struct *p, unsigned long *entries)
{
	unsigned int i, n = lkl_sleep_trace_count(p);

	if (n) {
		memcpy(entries, p->thread.sleep_trace, n * sizeof(*entries));
		return n;
	}
	if (!lkl_task_asleep(p))
		return 0;
	for (i = 0; i < LKL_SLEEP_PC_N; i++) {
		unsigned long pc = READ_ONCE(p->thread.sleep_pc[i]);

		if (!pc)
			break;
		entries[n++] = pc;
	}
	return n;
}

/* get_wchan() owns pi_lock. Return a PC within the first non-scheduler frame. */
unsigned long __get_wchan(struct task_struct *p)
{
	unsigned long entries[LKL_SLEEP_CHAIN_MAX];
	unsigned int i, n = lkl_sleep_chain(p, entries);

	for (i = 0; i < n; i++) {
		unsigned long ip = entries[i] - 1;

		if (!in_sched_functions(ip))
			return ip;
	}
	return 0;
}

static unsigned int lkl_read_sleep_stack(struct task_struct *p,
					 unsigned long *entries)
{
	unsigned long flags;
	unsigned int n;

	/* Remote dump_stack() callers may already hold this lock. */
	if (!raw_spin_trylock_irqsave(&p->pi_lock, flags))
		return 0;
	n = lkl_sleep_chain(p, entries);
	raw_spin_unlock_irqrestore(&p->pi_lock, flags);
	return n;
}

struct walk_ctx {
	stack_trace_consume_fn consume;
	void *cookie;
};

static int consume_frame(void *arg, unsigned long addr)
{
	struct walk_ctx *ctx = arg;

	return !lkl_return_in_text(addr) || !ctx->consume(ctx->cookie, addr);
}

noinline void arch_stack_walk(stack_trace_consume_fn consume, void *cookie,
			      struct task_struct *task, struct pt_regs *regs)
{
	struct walk_ctx ctx = { consume, cookie };
	unsigned long frame = (unsigned long)__builtin_frame_address(0), lo, hi;

	if (task && task != current) {
		unsigned long entries[LKL_SLEEP_CHAIN_MAX];
		unsigned int i, n;

		if (regs)
			return;
		n = lkl_read_sleep_stack(task, entries);
		for (i = 0; i < n && consume(cookie, entries[i]); i++)
			;
		return;
	}

	lkl_stack_bounds(frame, &lo, &hi);
	if (regs) {
		if (user_mode(regs) || !lkl_return_in_text(regs->ip) ||
		    !consume(cookie, regs->ip))
			return;
		frame = regs->bp;
	}
	lkl_stack_walk(frame, lo, hi, consume_frame, &ctx);
}
#endif

#ifdef CONFIG_PRINTK
static void lkl_show_sleep_stack(struct task_struct *task, const char *loglvl)
{
#ifdef CONFIG_ARCH_STACKWALK
	unsigned long entries[LKL_SLEEP_CHAIN_MAX];
	unsigned int i, n = lkl_read_sleep_stack(task, entries);

	if (!n)
		return;
	printk("%s Call Trace (sleep):\n", loglvl);
	for (i = 0; i < n; i++)
		printk("%s #%02u [<0x%016lx>] %pB\n", loglvl, i, entries[i],
		       (void *)entries[i]);
#endif
}

#if defined(CONFIG_FRAME_POINTER) && !defined(__s390__)
/* Frame layout with frame pointers enabled: struct lkl_stack_frame (asm/lkl_stackwalk.h).  It works on every architecture LKL supports. */
struct show_ctx {
	const char *loglvl;
	unsigned int cnt;
};

static int show_frame(void *data, unsigned long addr)
{
	struct show_ctx *c = data;

	printk("%s #%02d [<0x%016lx>] %pS\n", c->loglvl, c->cnt++, addr, (void *)addr);
	return 0;
}

void show_stack(struct task_struct *task, unsigned long *sp,
		const char *loglvl)
{
	unsigned long lo, hi, frame = (unsigned long)__builtin_frame_address(0);
	struct show_ctx ctx = { .loglvl = loglvl };

	if (task != NULL && task != current) {
		lkl_show_sleep_stack(task, loglvl);
		return;
	}

	lkl_stack_bounds(frame, &lo, &hi);
	printk("%s Call Trace:\n", loglvl);
	lkl_stack_walk(frame, lo, hi, show_frame, &ctx);
}
#else
/* No frame pointers: scan the stack words above the current frame for kernel text addresses - confined to the same verified window as the frame-pointer walk
 * (asm/lkl_stackwalk.h lkl_stack_window: the host-published stack, else the current page), never up to a THREAD_SIZE alignment that the private stack need not have. */
struct scan_ctx {
	const char *loglvl;
	unsigned int cnt;
};

static int scan_word(void *data, unsigned long addr)
{
	struct scan_ctx *c = data;

	if (__kernel_text_address(addr))
		printk("%s #%02d [<0x%016lx>] %pS\n", c->loglvl, c->cnt++, addr, (void *)addr);
	return 0;
}

void show_stack(struct task_struct *task, unsigned long *sp,
		const char *loglvl)
{
	unsigned long addr = 0, lo, hi;
	struct scan_ctx ctx = { .loglvl = loglvl };

	if (task != NULL && task != current) {
		lkl_show_sleep_stack(task, loglvl);
		return;
	}

	lkl_stack_bounds((unsigned long)&addr, &lo, &hi);
	printk("%s Call Trace:\n", loglvl);
	lkl_stack_scan((unsigned long)&addr, lo, hi, scan_word, &ctx);
}
#endif
#endif

#if defined(CONFIG_STACKTRACE) && !defined(CONFIG_ARCH_STACKWALK)
static int trace_frame(void *data, unsigned long addr)
{
	struct stack_trace *t = data;

	if (t->nr_entries >= t->max_entries)
		return 1;
	if (t->skip > 0) {
		t->skip--;
		return 0;
	}
	t->entries[t->nr_entries++] = addr;
	return 0;
}

void save_stack_trace(struct stack_trace *trace)
{
#if defined(CONFIG_FRAME_POINTER) && !defined(__s390__)
	unsigned long lo, hi, frame = (unsigned long)__builtin_frame_address(0);

	lkl_stack_bounds(frame, &lo, &hi);
	lkl_stack_walk(frame, lo, hi, trace_frame, trace);
#endif
}

void save_stack_trace_tsk(struct task_struct *tsk, struct stack_trace *trace)
{
	if (tsk == current)
		save_stack_trace(trace);
}
#endif

/* Overrides the __weak hook of mm/maccess.c (asm/lkl_nofault.h: no fixup here, a bad kernel-mode load kills the guest). */
bool copy_from_kernel_nofault_allowed(const void *unsafe_src, size_t size)
{
	return lkl_nofault_addr_ok((unsigned long)unsafe_src, size);
}

void show_regs(struct pt_regs *regs)
{
}

#ifdef LKL_STACK_SELFTEST
/*
 * Boot-time self test of the bounded walk in every context dump_stack() can run in (compiled OUT unless the kernel is built with KCFLAGS=-DLKL_STACK_SELFTEST - a private test build only, never the shipped kernel; then enabled with the kernel
 * command line `lkl_stack_selftest=1`, e.g. K6_EXTRA_CMDLINE): an initcall (the boot task), a kthread, a timer callback (softirq) and a workqueue item each print a full dump_stack().  The host test
 * (tests/core_stackwalk_host.c) covers the policy; this covers that the window the HOST publishes (host_ops->thread_stack) is right for each real context, i.e.
 * every trace has frames and the guest survives.
 */
static bool lkl_stack_selftest;
core_param(lkl_stack_selftest, lkl_stack_selftest, bool, 0444);

static void lkl_stack_selftest_report(const char *ctx)
{
	pr_info("lkl_stack_selftest: dump_stack from %s\n", ctx);
	dump_stack();
}

static int lkl_stack_selftest_kthread(void *unused)
{
	lkl_stack_selftest_report("a kthread");
	return 0;
}

static void lkl_stack_selftest_timer_fn(struct timer_list *t)
{
	lkl_stack_selftest_report("a timer callback");
}

static void lkl_stack_selftest_work_fn(struct work_struct *w)
{
	lkl_stack_selftest_report("a workqueue item");
}

static DEFINE_TIMER(lkl_stack_selftest_timer, lkl_stack_selftest_timer_fn);
static DECLARE_WORK(lkl_stack_selftest_work, lkl_stack_selftest_work_fn);

static int __init lkl_stack_selftest_init(void)
{
	if (!lkl_stack_selftest)
		return 0;
	lkl_stack_selftest_report("an initcall (boot task)");
	kthread_run(lkl_stack_selftest_kthread, NULL, "lkl-stk-test");
	mod_timer(&lkl_stack_selftest_timer, jiffies + 2);
	schedule_work(&lkl_stack_selftest_work);
	return 0;
}
late_initcall(lkl_stack_selftest_init);
#endif /* LKL_STACK_SELFTEST */
