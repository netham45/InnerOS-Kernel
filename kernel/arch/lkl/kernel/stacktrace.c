// SPDX-License-Identifier: GPL-2.0-only
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <asm/thread_info.h>
#include <asm/host_ops.h>
#include <asm/lkl_stackwalk.h>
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
#ifdef CONFIG_PRINTK
static void lkl_stack_bounds(unsigned long frame, unsigned long *lo, unsigned long *hi)
{
	unsigned long size = 0, base = 0;

	if (lkl_ops && lkl_ops->thread_stack)
		base = (unsigned long)lkl_ops->thread_stack(&size);
	lkl_stack_window(frame, base, size, lo, hi);
}

/* Default OFF (core knob: lkl_cpu_prof_configure bit 16): the capture costs one bounded walk per uninterruptible sleep. */
bool lkl_sleep_stack_on;

void lkl_sleep_stack_enable(bool on)
{
	WRITE_ONCE(lkl_sleep_stack_on, on);
}

#ifdef CONFIG_PRINTK
/*
 * The stack of a task that is not running cannot be walked from another context (its frames are on a private core stack that only the running context's window covers: walking
 * them is the host panic described above).  Instead the context records its OWN stack, bounded and safe, at the moment it goes to sleep uninterruptibly (__switch_to ->
 * lkl_capture_sleep_stack, frame pointers) and /proc/pid/stack, sysrq-w and the hung-task detector print that record.  Before this /proc/pid/stack was empty and a task stuck
 * in D could not be located (g24 hwgl8c/R4o: vkcube).
 */
struct capture_ctx {
	struct task_struct *p;
	unsigned int n;
};

static int capture_frame(void *data, unsigned long addr)
{
	struct capture_ctx *c = data;

	if (c->n >= LKL_SLEEP_TRACE_MAX)
		return 1;
	c->p->thread.sleep_trace[c->n++] = addr;
	return 0;
}

void lkl_capture_sleep_stack(struct task_struct *p, unsigned long frame);
void lkl_capture_sleep_stack(struct task_struct *p, unsigned long frame)
{
#if defined(CONFIG_FRAME_POINTER) && !defined(__s390__)
	unsigned long lo, hi;
	struct capture_ctx c = { .p = p };

	lkl_stack_bounds(frame, &lo, &hi);
	lkl_stack_walk(frame, lo, hi, capture_frame, &c);
	p->thread.sleep_trace_n = c.n;
#else
	p->thread.sleep_trace_n = 0;
#endif
}

/* The recorded trace of a sleeping (uninterruptible) task; 0 entries when there is none (running, or never slept in D). */
static unsigned int lkl_sleep_stack(struct task_struct *p, unsigned long **trace)
{
	if (!(READ_ONCE(p->__state) & TASK_UNINTERRUPTIBLE))
		return 0;
	*trace = p->thread.sleep_trace;
	return min_t(unsigned int, p->thread.sleep_trace_n, LKL_SLEEP_TRACE_MAX);
}

static void lkl_show_sleep_stack(struct task_struct *task, const char *loglvl)
{
	unsigned long *trace = NULL;
	unsigned int i, n = lkl_sleep_stack(task, &trace);

	printk("%s Call Trace (sleep record):\n", loglvl);
	for (i = 0; i < n; i++)
		printk("%s #%02u [<0x%016lx>] %pS\n", loglvl, i, trace[i], (void *)trace[i]);
}
#endif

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

#ifdef CONFIG_STACKTRACE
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

void save_stack_trace_tsk(struct task_struct *tsk, struct stack_trace *trace)
{
	unsigned long *rec = NULL;
	unsigned int i, n;

	if (tsk == current) {
#if defined(CONFIG_FRAME_POINTER) && !defined(__s390__)
		unsigned long lo, hi, frame = (unsigned long)__builtin_frame_address(0);

		lkl_stack_bounds(frame, &lo, &hi);
		lkl_stack_walk(frame, lo, hi, trace_frame, trace);
#endif
		return;
	}
	n = lkl_sleep_stack(tsk, &rec);
	for (i = 0; i < n; i++)
		if (trace_frame(trace, rec[i]))
			break;
}
#endif

void show_regs(struct pt_regs *regs)
{
}

#ifdef CONFIG_STACKTRACE
void save_stack_trace(struct stack_trace *trace)
{
}
#endif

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
