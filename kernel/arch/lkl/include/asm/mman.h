/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_MMAN_H
#define _ASM_LKL_MMAN_H

#include <uapi/asm/mman.h>

/* External-user syscalls use the x86-64 flag ABI; library hosts stay generic. */
#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL
#define MAP_32BIT 0x40
#endif

#endif /* _ASM_LKL_MMAN_H */
