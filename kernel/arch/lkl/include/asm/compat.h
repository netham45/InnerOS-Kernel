/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_COMPAT_H
#define _ASM_LKL_COMPAT_H
#include <linux/types.h>
#include <linux/sched.h>
#include <asm/processor.h>

/* Linux x86's i386 ABI overrides of asm-generic/compat.h. */
#define compat_mode_t compat_mode_t
typedef u16 compat_mode_t;
#define __compat_uid_t __compat_uid_t
typedef u16 __compat_uid_t;
typedef u16 __compat_gid_t;
#define compat_dev_t compat_dev_t
typedef u16 compat_dev_t;
#define compat_ipc_pid_t compat_ipc_pid_t
typedef u16 compat_ipc_pid_t;
#define __ARCH_NEED_COMPAT_FLOCK64_PACKED
#include <asm-generic/compat.h>
#define COMPAT_UTS_MACHINE "i686\0\0"
typedef u16 compat_nlink_t;
struct compat_stat {
	u32 st_dev;
	compat_ino_t st_ino;
	compat_mode_t st_mode;
	compat_nlink_t st_nlink;
	__compat_uid_t st_uid;
	__compat_gid_t st_gid;
	u32 st_rdev, st_size, st_blksize, st_blocks;
	u32 st_atime, st_atime_nsec, st_mtime, st_mtime_nsec;
	u32 st_ctime, st_ctime_nsec, __unused4, __unused5;
};
static inline bool in_compat_syscall(void)
{
	return current->thread.ia32_syscall;
}
#define in_compat_syscall in_compat_syscall
#define compat_need_64bit_alignment_fixup in_compat_syscall
#endif
