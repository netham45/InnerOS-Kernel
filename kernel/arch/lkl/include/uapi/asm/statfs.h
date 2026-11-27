/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_LKL_STATFS_H
#define _UAPI_ASM_LKL_STATFS_H

/* Linux i386 has no 8-byte tail padding; keep the stock x86 compat ABI. */
#define ARCH_PACK_COMPAT_STATFS64 __attribute__((packed, aligned(4)))
#include <asm-generic/statfs.h>

#endif /* _UAPI_ASM_LKL_STATFS_H */
