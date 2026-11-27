/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _ASM_LKL_POSIX_TYPES_H
#define _ASM_LKL_POSIX_TYPES_H

/*
 * LKL runs the Linux x86-64 and i386 ABIs.  This is arch/x86/include/uapi/asm/posix_types_64.h verbatim: with the asm-generic defaults the old 16-bit
 * uid/gid types (sys_chown16, sys_setreuid16, ... of the i386 table, getgroups16/setgroups16's element size) are 32 bits wide, so a 16-bit "-1"
 * (0xFFFF, "leave unchanged") is no longer recognised by low2highuid() and becomes id 65535, and struct loop_info's __kernel_old_dev_t members
 * are 4 bytes instead of the 8 bytes x86-64 user space passes.
 */

typedef unsigned short __kernel_old_uid_t;
typedef unsigned short __kernel_old_gid_t;
#define __kernel_old_uid_t __kernel_old_uid_t

typedef unsigned long	__kernel_old_dev_t;
#define __kernel_old_dev_t __kernel_old_dev_t

#include <asm-generic/posix_types.h>

#endif /* _ASM_LKL_POSIX_TYPES_H */
