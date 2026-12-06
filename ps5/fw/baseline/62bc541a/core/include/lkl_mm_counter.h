#ifndef LKL_MM_COUNTER_H
#define LKL_MM_COUNTER_H

#include "lkl_core_abi.h"

/* A lease holder is the only writer to its token's cache line. Host-only
 * callbacks and standalone host models use the atomic overflow slot. */
extern int lkl_mm_counter_cpu(void) __attribute__((weak));
#define LKL_MM_COUNTER_CPUS LKL_BOOT_MAX_CPUS
static inline unsigned lkl_mm_counter_slot(void)
{
    int cpu = lkl_mm_counter_cpu ? lkl_mm_counter_cpu() : -1;
    return cpu >= 0 && (unsigned)cpu < LKL_MM_COUNTER_CPUS ? (unsigned)cpu : LKL_MM_COUNTER_CPUS;
}

static inline void lkl_mm_counter_add32(unsigned *field, unsigned slot, unsigned n)
{
    if (slot == LKL_MM_COUNTER_CPUS)
        __atomic_fetch_add(field, n, __ATOMIC_RELAXED);
    else
        *field += n;
}

#endif
