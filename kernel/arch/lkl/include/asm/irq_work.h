/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_IRQ_WORK_H
#define _ASM_LKL_IRQ_WORK_H

#ifdef CONFIG_LKL_SMP
static inline bool arch_irq_work_has_interrupt(void)
{
	return true;
}
#else
#include <asm-generic/irq_work.h>
#endif

#endif /* _ASM_LKL_IRQ_WORK_H */
