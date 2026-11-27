#ifndef LKL_HOT_TRACE_H
#define LKL_HOT_TRACE_H

/*
 * One switch for per-event diagnostics (anything run per syscall, fault,
 * projection operation, owner-loop iteration or runner dispatch that only
 * exists to print, stamp or census).  Default off.
 *
 *   PS5_PERF_LEAN=1 (the console ELF): LKL_HOT_ON() is the constant 0, the
 *   guarded code is not compiled.
 *   otherwise (native builds): off unless LKL_TRACE_HOT=1 (environment or
 *   LKL_CONFIG_FILE); resolved once, then one relaxed load per use.
 *
 * Failure-first lines are not routed through this switch.
 */
#if PS5_PERF_LEAN
#define LKL_HOT_ON() (0)
#else
extern int lkl_hot_trace_state;		/* 0 unresolved, 1 on, -1 off */
int lkl_hot_trace_resolve(void);
#define LKL_HOT_ON() (__builtin_expect(lkl_hot_trace_state > 0, 0) || \
    (lkl_hot_trace_state == 0 && lkl_hot_trace_resolve() > 0))
#endif
#define LKL_HOT(stmt) do { if (LKL_HOT_ON()) { stmt; } } while (0)

#endif
