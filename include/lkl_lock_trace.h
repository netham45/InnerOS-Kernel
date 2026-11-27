#ifndef LKL_LOCK_TRACE_H
#define LKL_LOCK_TRACE_H

#include <stdint.h>

/* Opt-in recorder: normal PS5 boots must not spend time walking and
 * publishing passive stack frames on every host mutex and control wait. */
#define lkl_host_trace_event(...) ((void)0)
#define lkl_host_trace_dump(...) ((void)0)
#define LKL_HOST_TRACE_BEGIN(...) ((void)0)
#define LKL_HOST_TRACE_END(...) ((void)0)

#endif
