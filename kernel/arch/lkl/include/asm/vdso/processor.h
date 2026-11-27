/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_LKL_VDSO_PROCESSOR_H
#define __ASM_LKL_VDSO_PROCESSOR_H

#if !defined(__ASSEMBLY__) && defined(BUILD_VDSO)
static __always_inline void cpu_relax(void)
{
	asm volatile("rep; nop" ::: "memory");
}

struct getcpu_cache;
notrace long __vdso_getcpu(unsigned int *cpu, unsigned int *node,
			   struct getcpu_cache *unused);
#endif

#endif /* __ASM_LKL_VDSO_PROCESSOR_H */
