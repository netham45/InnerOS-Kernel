/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_LKL_VDSO_DATA_H
#define __ASM_LKL_VDSO_DATA_H

#include <linux/types.h>

struct arch_vdso_data {
	u64 tsc_base;
	u64 ns_base;
	u32 tsc_mult;
	u32 tsc_shift;
	u32 cpu;
	u32 node;
};

#endif /* __ASM_LKL_VDSO_DATA_H */
