/*
 * ps5_risk.h - what each CPU has begun that can stop the whole console, for the heartbeat line (`pf core hb ... rk=`).
 *
 * One word per CPU, written only by that CPU at the start and the end of the call; 0 = nothing open.  The heartbeat names a call that has been open for a millisecond or longer: normally none is.
 */
#ifndef PS5_RISK_H
#define PS5_RISK_H

#include "ps5_fw.h"

#define PS5_RISK_FLUSH  1u          /* waiting until every CPU has dropped its translations of a range */
#define PS5_RISK_PASID  2u          /* giving a process's IOMMU number back: two calls into the hypervisor */
#define PS5_RISK_GPUREG 3u          /* reading the GPU's registers */

#define PS5_RISK_CPUS 16u
struct ps5_risk_cpu {
    volatile ps5_u64 word;          /* TSC << 4 | what */
    ps5_u64 pad[7];
};
/* null where ps5_risk.c isn't linked (the single-module host tests) */
extern struct ps5_risk_cpu ps5_risk[PS5_RISK_CPUS] __attribute__((weak, visibility("hidden"), aligned(64)));

#ifdef PS5_RISK_HOST_TEST
extern unsigned ps5_risk_test_cpu;
#endif

static inline volatile ps5_u64 *ps5_risk_begin(unsigned what)
{
    ps5_u32 cpu;

    if (ps5_risk == 0)
        return 0;
#ifdef PS5_RISK_HOST_TEST
    cpu = ps5_risk_test_cpu;
#else
    __asm__ volatile("movl %%gs:0x34, %0" : "=r"(cpu));
#endif
    ps5_risk[cpu % PS5_RISK_CPUS].word = __builtin_ia32_rdtsc() << 4 | what;
    return &ps5_risk[cpu % PS5_RISK_CPUS].word;
}

static inline void ps5_risk_end(volatile ps5_u64 *word)
{
    if (word != 0)
        *word = 0;
}

/* ` rk=<cpu>:<what>:<us>[,...]` for the calls open for a millisecond or longer; the length, 0 when there is none. */
int ps5_risk_format(char *buf, unsigned long len, ps5_u64 now, unsigned tsc_per_us) __attribute__((weak, visibility("hidden")));

#endif
