/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_BUG_H
#define _ASM_LKL_BUG_H

#include <linux/compiler.h>

#ifdef CONFIG_BUG
/*
 * Same kernel log record and panic as the generic BUG(), plus a copy of the
 * location sent straight to the host print callback: a BUG is host
 * diagnostics and must not depend on the guest's console log level.
 */
void __noreturn lkl_arch_bug(const char *file, int line, const char *func);

#define HAVE_ARCH_BUG
#define BUG() do {						\
	lkl_arch_bug(__FILE__, __LINE__, __func__);		\
} while (0)
#endif

#include <asm-generic/bug.h>

#endif
