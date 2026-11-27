/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_LKL_SIGNAL_H
#define _UAPI_ASM_LKL_SIGNAL_H

/* Native external workers execute the Linux x86-64 signal ABI. */
#define SA_RESTORER 0x04000000
#include <asm-generic/signal.h>

#endif /* _UAPI_ASM_LKL_SIGNAL_H */
