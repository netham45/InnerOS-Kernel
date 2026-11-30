/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_CACHE_H
#define _ASM_LKL_CACHE_H

#ifdef __x86_64__
/* Use the native line size for L1, SMP and internode alignment. */
#define L1_CACHE_SHIFT		6
#define L1_CACHE_BYTES		(1 << L1_CACHE_SHIFT)
#else
#include <asm-generic/cache.h>
#endif

#endif /* _ASM_LKL_CACHE_H */
