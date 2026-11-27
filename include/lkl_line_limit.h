#ifndef LKL_LINE_LIMIT_H
#define LKL_LINE_LIMIT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Failure lines stay unconditional, but a death storm must not turn into a
 * thousand lines a second: the console log ring applies backpressure and a
 * full ring puts the producing (owner) thread to sleep.  Each site keeps one
 * of these: the first LKL_LINE_LIMIT_BURST lines in every one-second window
 * are printed, the rest are counted and reported by one summary line at the
 * start of the next window.
 */
#define LKL_LINE_LIMIT_BURST 32U

struct lkl_line_limit {
	_Atomic uint64_t window_start_ns;
	_Atomic uint32_t count;
	_Atomic uint32_t suppressed;
};

/* Returns true when the line may be printed.  *summary is set to the number
 * of lines suppressed in the previous window (0 when none): print it. */
static inline bool
lkl_line_limit_allow(struct lkl_line_limit *limit, uint64_t now_ns,
    uint32_t *summary)
{
	uint64_t start = atomic_load_explicit(&limit->window_start_ns,
	    memory_order_relaxed);

	*summary = 0;
	if (now_ns == UINT64_MAX)
		return (true);
	if (now_ns - start >= UINT64_C(1000000000) &&
	    atomic_compare_exchange_strong_explicit(&limit->window_start_ns,
	    &start, now_ns, memory_order_relaxed, memory_order_relaxed)) {
		*summary = atomic_exchange_explicit(&limit->suppressed, 0,
		    memory_order_relaxed);
		atomic_store_explicit(&limit->count, 0, memory_order_relaxed);
	}
	if (atomic_fetch_add_explicit(&limit->count, 1,
	    memory_order_relaxed) < LKL_LINE_LIMIT_BURST)
		return (true);
	atomic_fetch_add_explicit(&limit->suppressed, 1, memory_order_relaxed);
	return (false);
}

static inline void
lkl_line_limit_report(FILE *trace, const char *site, uint32_t summary)
{
	if (summary != 0 && trace != NULL)
		fprintf(trace, "{\"event\":\"log_suppressed\",\"site\":\"%s\","
		    "\"lines\":%u}\n", site, summary);
}

#endif
