// SPDX-License-Identifier: GPL-2.0
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/string.h>
#define CREATE_TRACE_POINTS
#include <trace/events/syscalls.h>

#include "observability_internal.h"

struct lkl_kobs_syscall_row {
	char comm[TASK_COMM_LEN];
	s64 nr;
	bool used;
	struct lkl_kobs_syscall_metric metric;
};
static_assert(TASK_COMM_LEN ==
	      sizeof(((struct lkl_kobs_syscall_export *)0)->comm));

static struct lkl_kobs_syscall_metric syscall_metrics[LKL_KOBS_SYSCALL_NR];
#define LKL_KOBS_SYSCALL_ROW_INDEX 256
static struct lkl_kobs_syscall_metric invalid_metric;
static struct lkl_kobs_syscall_row syscall_rows[LKL_KOBS_SYSCALL_ROWS];
static u16 syscall_row_index[LKL_KOBS_SYSCALL_ROW_INDEX];
static u16 syscall_row_count;
static u16 export_map[LKL_KOBS_SYSCALL_NR + LKL_KOBS_SYSCALL_TOP + 1];
static u16 export_count;
static u64 row_overflow;
static u64 unmatched;
static u64 active;
static u64 aggregation_ns;
static u64 aggregation_calls;

static bool metric_used(const struct lkl_kobs_syscall_metric *metric)
{
	return metric->attempted || metric->entered || metric->completed;
}

static u32 row_hash(const char comm[TASK_COMM_LEN], s64 nr)
{
	u32 hash = (u32)nr * 2654435761U;
	unsigned int index;

	for (index = 0; index < TASK_COMM_LEN; index++)
		hash = (hash ^ (u8)comm[index]) * 16777619U;
	return hash;
}

static int find_row(s64 nr)
{
	const char *comm = current->comm;
	u32 first = row_hash(comm, nr) % LKL_KOBS_SYSCALL_ROW_INDEX;
	u32 probe;

	for (probe = 0; probe < LKL_KOBS_SYSCALL_ROW_INDEX; probe++) {
		u32 slot = (first + probe) % LKL_KOBS_SYSCALL_ROW_INDEX;
		u16 stored = syscall_row_index[slot];
		struct lkl_kobs_syscall_row *row;

		if (!stored) {
			u16 index;

			if (syscall_row_count == LKL_KOBS_SYSCALL_ROWS) {
				row_overflow++;
				return -1;
			}
			index = syscall_row_count++;
			syscall_row_index[slot] = index + 1;
			row = &syscall_rows[index];
			row->used = true;
			row->nr = nr;
			memcpy(row->comm, comm, TASK_COMM_LEN);
			return index;
		}
		row = &syscall_rows[stored - 1];
		if (row->nr == nr && !memcmp(row->comm, comm, TASK_COMM_LEN))
			return stored - 1;
	}
	row_overflow++;
	return -1;
}

static struct lkl_kobs_syscall_metric *number_metric(s64 nr)
{
	if (nr >= 0 && nr < LKL_KOBS_SYSCALL_NR)
		return &syscall_metrics[nr];
	return &invalid_metric;
}

static u64 account_aggregation(u64 started)
{
	u64 finished = ktime_get_ns();

	aggregation_calls++;
	aggregation_ns += finished - started;
	return finished;
}

void lkl_kobs_syscall_attempt(long nr)
{
	struct lkl_kobs_syscall_metric *metric;
	u64 started;
	int row;

	if (!lkl_kobs_active())
		return;
	started = ktime_get_ns();
	row = find_row(nr);

	metric = number_metric(nr);
	metric->attempted++;
	if (row >= 0)
		syscall_rows[row].metric.attempted++;
	current->thread.kobs_syscall_nr = nr;
	current->thread.kobs_syscall_row = row;
	current->thread.kobs_syscall_rejected = false;
	(void)account_aggregation(started);
}

void lkl_kobs_syscall_rejected(void)
{
	if (lkl_kobs_active())
		current->thread.kobs_syscall_rejected = true;
}

static unsigned int duration_bin(u64 duration_ns)
{
	u64 microseconds;

	if (duration_ns < 1000)
		return 0;
	microseconds = duration_ns / 1000;
	return min_t(unsigned int, fls64(microseconds),
		LKL_KOBS_SYSCALL_BINS - 1);
}

static void complete_metric(struct lkl_kobs_syscall_metric *metric, long ret,
			    u64 duration_ns)
{
	unsigned int bin = duration_bin(duration_ns);

	metric->completed++;
	metric->service_ns += duration_ns;
	if (duration_ns > metric->maximum_ns)
		metric->maximum_ns = duration_ns;
	metric->bins[bin]++;
	if (ret == -EINTR || ret == -ERESTARTSYS || ret == -ERESTARTNOINTR ||
	    ret == -ERESTARTNOHAND || ret == -ERESTART_RESTARTBLOCK)
		metric->interrupted++;
	else if (ret < 0)
		metric->failed++;
	else
		metric->succeeded++;
}

static void syscall_enter_probe(void *ignore, struct pt_regs *regs, long nr)
{
	struct lkl_kobs_syscall_metric *metric;
	u64 started = ktime_get_ns();
	int row = current->thread.kobs_syscall_row;

	(void)ignore;
	(void)regs;
	if (current->thread.kobs_syscall_active) {
		unmatched++;
		active--;
	}
	if (current->thread.kobs_syscall_nr != nr)
		row = find_row(nr);
	metric = number_metric(nr);
	metric->entered++;
	if (row >= 0)
		syscall_rows[row].metric.entered++;
	current->thread.kobs_syscall_nr = nr;
	current->thread.kobs_syscall_row = row;
	current->thread.kobs_syscall_active = true;
	active++;
	current->thread.kobs_syscall_start_ns = account_aggregation(started);
}

static void syscall_exit_probe(void *ignore, struct pt_regs *regs, long ret)
{
	struct lkl_kobs_syscall_metric *metric;
	u64 now = ktime_get_ns();
	u64 duration;
	s64 nr;
	int row;

	(void)ignore;
	(void)regs;
	if (!current->thread.kobs_syscall_active) {
		if (current->thread.kobs_syscall_rejected) {
			current->thread.kobs_syscall_rejected = false;
			(void)account_aggregation(now);
			return;
		}
		unmatched++;
		(void)account_aggregation(now);
		return;
	}
	nr = current->thread.kobs_syscall_nr;
	row = current->thread.kobs_syscall_row;
	duration = now - current->thread.kobs_syscall_start_ns;
	metric = number_metric(nr);
	complete_metric(metric, ret, duration);
	if (row >= 0)
		complete_metric(&syscall_rows[row].metric, ret, duration);
	current->thread.kobs_syscall_active = false;
	active--;
	(void)account_aggregation(now);
}

void lkl_kobs_syscall_nonreturn(struct task_struct *task)
{
	struct lkl_kobs_syscall_metric *metric;
	u64 now;
	u64 duration;
	s64 nr;
	int row;

	if (!lkl_kobs_active() || !task->thread.kobs_syscall_active)
		return;
	now = ktime_get_ns();
	nr = task->thread.kobs_syscall_nr;
	row = task->thread.kobs_syscall_row;
	duration = now - task->thread.kobs_syscall_start_ns;
	metric = number_metric(nr);
	complete_metric(metric, 0, duration);
	if (row >= 0)
		complete_metric(&syscall_rows[row].metric, 0, duration);
	task->thread.kobs_syscall_active = false;
	active--;
	(void)account_aggregation(now);
}

int lkl_kobs_syscalls_init(void)
{
	int ret;

	ret = register_trace_sys_enter(syscall_enter_probe, NULL);
	if (ret)
		return ret;
	ret = register_trace_sys_exit(syscall_exit_probe, NULL);
	if (ret)
		unregister_trace_sys_enter(syscall_enter_probe, NULL);
	return ret;
}

void lkl_kobs_syscalls_exit(void)
{
	unregister_trace_sys_exit(syscall_exit_probe, NULL);
	unregister_trace_sys_enter(syscall_enter_probe, NULL);
}

u16 lkl_kobs_syscall_export_count(void)
{
	u16 count = 0;
	u16 index;
	unsigned int selected;
	bool chosen[LKL_KOBS_SYSCALL_ROWS] = { };

	for (index = 0; index < LKL_KOBS_SYSCALL_NR; index++)
		if (metric_used(&syscall_metrics[index]))
			export_map[count++] = index;
	if (metric_used(&invalid_metric))
		export_map[count++] = 0x7fff;
	for (selected = 0; selected < LKL_KOBS_SYSCALL_TOP; selected++) {
		u64 best_total = 0;
		int best = -1;

		for (index = 0; index < LKL_KOBS_SYSCALL_ROWS; index++) {
			if (!chosen[index] && syscall_rows[index].used &&
			    (best < 0 || syscall_rows[index].metric.service_ns >
			     best_total)) {
				best = index;
				best_total = syscall_rows[index].metric.service_ns;
			}
		}
		if (best < 0)
			break;
		chosen[best] = true;
		export_map[count++] = 0x8000 | best;
	}
	export_count = count;
	return count;
}

int lkl_kobs_syscall_export(u16 index, struct lkl_kobs_syscall_export *value)
{
	u16 entry;

	if (!value || index >= export_count)
		return -EINVAL;
	entry = export_map[index];
	memset(value, 0, sizeof(*value));
	if (entry & 0x8000) {
		struct lkl_kobs_syscall_row *row =
			&syscall_rows[entry & 0x7fff];

		memcpy(value->comm, row->comm, sizeof(value->comm));
		value->scope = 1;
		value->nr = row->nr;
		value->metric = row->metric;
	} else if (entry == 0x7fff) {
		value->nr = -1;
		value->metric = invalid_metric;
	} else {
		value->nr = entry;
		value->metric = syscall_metrics[entry];
	}
	return 0;
}

u64 lkl_kobs_syscall_row_overflow(void)
{
	return row_overflow;
}

u64 lkl_kobs_syscall_unmatched(void)
{
	return unmatched;
}

u32 lkl_kobs_syscall_active(void)
{
	return min_t(u64, active, U32_MAX);
}

u64 lkl_kobs_syscall_aggregation_ns(void)
{
	return aggregation_ns;
}

u64 lkl_kobs_syscall_aggregation_calls(void)
{
	return aggregation_calls;
}
