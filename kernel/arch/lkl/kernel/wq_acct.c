// SPDX-License-Identifier: GPL-2.0
/*
 * wq_acct.c - workqueue time per work function (core profiler, PS5; switched with lkl_cpu_prof_configure bit 2, docs/PS5_FIRST_CORE_RUN.md "Lease hold ranking").
 *
 * Half of the CPU lease's held time runs in kworkers (m3bint8 profile): the stack of a sampled holder stops in process_one_work, the work function itself is not visible.  This
 * accounts every executed work item by its function with the stock workqueue tracepoints (CONFIG_TRACEPOINTS is on; no overlay of workqueue.c): workqueue_execute_start stamps the item
 * (keyed by the work pointer), and workqueue_execute_end adds the elapsed TSC to the function's row.
 * The UP lease or SMP profiling lock serializes writers; snapshots are approximate. `run` excludes
 * any work item that switched out of its worker; `wall` includes time spent sleeping.
 */
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <linux/workqueue.h>
#include <trace/events/workqueue.h>
#include <asm/cpu_acct.h>

#define WQ_RUN_SLOTS 128u	/* works executing at the same time (a blocked item stays here until it returns) */
#define WQ_MASK (WQ_RUN_SLOTS - 1u)

struct wq_run {
	const void *work;
#ifdef CONFIG_LKL_SMP
	const struct task_struct *worker;
#endif
	u64 t0;
	unsigned long nsw;
};

static struct lkl_wq_acct wq_tab = { .version = 1 };
static struct wq_run wq_run[WQ_RUN_SLOTS];
#ifdef CONFIG_LKL_SMP
/* In-flight entries follow workers across migration, so keep one table. */
static DEFINE_RAW_SPINLOCK(wq_acct_lock);
#define wq_lock(flags) raw_spin_lock_irqsave(&wq_acct_lock, flags)
#define wq_unlock(flags) raw_spin_unlock_irqrestore(&wq_acct_lock, flags)
#else
#define wq_lock(flags) ((void)sizeof(flags))
#define wq_unlock(flags) ((void)sizeof(flags))
#endif
static bool wq_on, wq_registered;

static u64 wq_tsc(void)
{
	return lkl_cpu_acct_tsc();
}

static void wq_start(void *data, struct work_struct *work)
{
	unsigned int i = ((unsigned long)work >> 4) & WQ_MASK, n;
	unsigned long flags;

	wq_lock(flags);

	for (n = 0; n < WQ_RUN_SLOTS; n++, i = (i + 1) & WQ_MASK)
		if (!wq_run[i].work) {
			wq_run[i].work = work;
#ifdef CONFIG_LKL_SMP
			wq_run[i].worker = current;
#endif
			wq_run[i].t0 = wq_tsc();
			wq_run[i].nsw = current->nvcsw + current->nivcsw;
			goto out;
		}
	wq_tab.run_overflow++;
out:
	wq_unlock(flags);
}

static void wq_end(void *data, struct work_struct *work, work_func_t func)
{
	unsigned int i = ((unsigned long)work >> 4) & WQ_MASK, n, r;
	struct lkl_wq_row *row = NULL;
	u64 dt;
	bool switched;
	unsigned long flags;

	wq_lock(flags);

	for (n = 0; n < WQ_RUN_SLOTS; n++, i = (i + 1) & WQ_MASK) {
		if (wq_run[i].work != work)
			continue;
#ifdef CONFIG_LKL_SMP
		if (wq_run[i].worker != current)
			continue;
#endif
		break;
	}
	if (n == WQ_RUN_SLOTS)
		goto out;
	dt = wq_tsc() - wq_run[i].t0;
	switched = wq_run[i].nsw != current->nvcsw + current->nivcsw;
	wq_run[i].work = NULL;
	for (r = 0; r < LKL_WQ_ROWS; r++) {
		if (wq_tab.row[r].func == (unsigned long)func) {
			row = &wq_tab.row[r];
			break;
		}
		if (!wq_tab.row[r].func) {
			wq_tab.row[r].func = (unsigned long)func;
			row = &wq_tab.row[r];
			break;
		}
	}
	if (!row) {
		wq_tab.row_overflow++;
		goto out;
	}
	row->n++;
	row->wall += dt;
	if (dt > row->max)
		row->max = dt;
	if (switched)
		row->n_switched++;
	else
		row->run += dt;
out:
	wq_unlock(flags);
}

static int __init lkl_wq_acct_init(void)
{
	if (!READ_ONCE(wq_on) || wq_registered)
		return 0;
	if (register_trace_workqueue_execute_start(wq_start, NULL) || register_trace_workqueue_execute_end(wq_end, NULL))
		return 0;
	wq_registered = true;
	return 0;
}
late_initcall(lkl_wq_acct_init);

void lkl_wq_acct_enable(int on)
{
	WRITE_ONCE(wq_on, on != 0);
}

int lkl_wq_acct_snapshot(struct lkl_wq_acct *out)
{
	const u64 *src = (const u64 *)&wq_tab;
	u64 *dst = (u64 *)out;
	unsigned int i;

	if (!out)
		return -EINVAL;
	for (i = 0; i < sizeof(wq_tab) / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
	return 0;
}
