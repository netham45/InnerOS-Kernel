// SPDX-License-Identifier: GPL-2.0
/*
 * wq_acct.c - workqueue time per work function (core profiler, PS5; switched with lkl_cpu_prof_configure bit 2, docs/PS5_FIRST_CORE_RUN.md "Lease hold ranking").
 *
 * Half of the CPU lease's held time runs in kworkers (m3bint8 profile): the stack of a sampled holder stops in process_one_work, the work function itself is not visible.  This
 * accounts every executed work item by its function with the stock workqueue tracepoints (CONFIG_TRACEPOINTS is on; no overlay of workqueue.c): workqueue_execute_start stamps the item
 * (keyed by the work pointer, which is unique while it runs), workqueue_execute_end adds the elapsed TSC to the function's row.  Linux code runs under the CPU lease, so the probes and the
 * table are serialised by it (the reader copies them racily).  `run` = time of items that ran to the end without a context switch of the worker (pure CPU under the lease); `wall` = all
 * items, which also counts the time a blocked item slept (lease released meanwhile) - the difference is the blocking.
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
	u64 t0;
	unsigned long nsw;
};

static struct lkl_wq_acct wq_tab = { .version = 1 };
static struct wq_run wq_run[WQ_RUN_SLOTS];
static bool wq_on, wq_registered;

static u64 wq_tsc(void)
{
	return lkl_cpu_acct_tsc();
}

static void wq_start(void *data, struct work_struct *work)
{
	unsigned int i = ((unsigned long)work >> 4) & WQ_MASK, n;

	for (n = 0; n < WQ_RUN_SLOTS; n++, i = (i + 1) & WQ_MASK)
		if (!wq_run[i].work) {
			wq_run[i].work = work;
			wq_run[i].t0 = wq_tsc();
			wq_run[i].nsw = current->nvcsw + current->nivcsw;
			return;
		}
	wq_tab.run_overflow++;
}

static void wq_end(void *data, struct work_struct *work, work_func_t func)
{
	unsigned int i = ((unsigned long)work >> 4) & WQ_MASK, n, r;
	struct lkl_wq_row *row = NULL;
	u64 dt;
	bool switched;

	for (n = 0; n < WQ_RUN_SLOTS; n++, i = (i + 1) & WQ_MASK)
		if (wq_run[i].work == work)
			break;
	if (n == WQ_RUN_SLOTS)
		return;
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
		return;
	}
	row->n++;
	row->wall += dt;
	if (dt > row->max)
		row->max = dt;
	if (switched)
		row->n_switched++;
	else
		row->run += dt;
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
