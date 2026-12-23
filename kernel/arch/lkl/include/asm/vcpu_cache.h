/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_VCPU_CACHE_H
#define _ASM_LKL_VCPU_CACHE_H

/* Which virtual CPUs share a cache, for /sys/devices/system/cpu/cpuN/cache (kernel/vcpu_proc.c; tests/vcpu_cache_host.c).  Virtual CPU i is host CPU i, and an L3 is
 * shared by `sharing` consecutive host CPUs counted from 0 (the PS5 has two: CPUs 0-7 and 8-15).  Below L3 a cache is reported private.  An L3 whose CPUID gives no
 * count is taken to be shared by all `ncpus` (at most 64). */
static inline unsigned long long lkl_vcpu_cache_mask(unsigned int level, unsigned int sharing, unsigned int cpu, unsigned int ncpus)
{
	const unsigned long long all = ncpus >= 64 ? ~0ULL : (1ULL << ncpus) - 1;

	if (level < 3)
		return 1ULL << cpu;
	if (!sharing || sharing >= ncpus)
		return all;
	return (((1ULL << sharing) - 1) << (cpu - cpu % sharing)) & all;
}

/* The cache's id: one per set of CPUs that share it. */
static inline unsigned int lkl_vcpu_cache_id(unsigned int level, unsigned int sharing, unsigned int cpu)
{
	if (level < 3)
		return cpu;
	return sharing ? cpu / sharing : 0;
}

#endif
