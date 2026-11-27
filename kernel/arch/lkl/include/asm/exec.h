/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_EXEC_H
#define _ASM_LKL_EXEC_H

#if defined(CONFIG_LKL_HOST_FREEBSD_KERNEL) && defined(CONFIG_MMU)
unsigned long arch_align_stack(unsigned long sp);
#else
#include <asm-generic/exec.h>
#endif

#endif /* _ASM_LKL_EXEC_H */