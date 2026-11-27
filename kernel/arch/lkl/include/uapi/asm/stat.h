/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_LKL_STAT_H
#define _UAPI_ASM_LKL_STAT_H

#include <asm/posix_types.h>

/* Linux x86-64 struct stat: arch/x86/include/uapi/asm/stat.h:83-104. */
#define STAT_HAVE_NSEC 1
struct stat {
	__kernel_ulong_t st_dev;
	__kernel_ulong_t st_ino;
	__kernel_ulong_t st_nlink;
	unsigned int st_mode;
	unsigned int st_uid;
	unsigned int st_gid;
	unsigned int __pad0;
	__kernel_ulong_t st_rdev;
	__kernel_long_t st_size;
	__kernel_long_t st_blksize;
	__kernel_long_t st_blocks;
	__kernel_ulong_t st_atime;
	__kernel_ulong_t st_atime_nsec;
	__kernel_ulong_t st_mtime;
	__kernel_ulong_t st_mtime_nsec;
	__kernel_ulong_t st_ctime;
	__kernel_ulong_t st_ctime_nsec;
	__kernel_long_t __unused[3];
};

#define INIT_STRUCT_STAT_PADDING(st) do { \
	(st).__pad0 = 0; \
	(st).__unused[0] = 0; \
	(st).__unused[1] = 0; \
	(st).__unused[2] = 0; \
} while (0)

/*
 * LKL's asm-generic wrapper ABI also exposes the legacy stat64 calls even on
 * a 64-bit build. Keep their pre-existing asm-generic layout; native x86-64
 * syscalls use struct stat above.
 */
#if defined(__ARCH_WANT_STAT64) || defined(__ARCH_WANT_COMPAT_STAT64)
struct stat64 {
	unsigned long long st_dev;
	unsigned long long st_ino;
	unsigned int st_mode;
	unsigned int st_nlink;
	unsigned int st_uid;
	unsigned int st_gid;
	unsigned long long st_rdev;
	unsigned long long __pad1;
	long long st_size;
	int st_blksize;
	int __pad2;
	long long st_blocks;
	int st_atime;
	unsigned int st_atime_nsec;
	int st_mtime;
	unsigned int st_mtime_nsec;
	int st_ctime;
	unsigned int st_ctime_nsec;
	unsigned int __unused4;
	unsigned int __unused5;
};
#endif

/* Linux x86's original i386 stat ABI (syscall numbers 18/28/84). */
struct __old_kernel_stat {
	unsigned short st_dev, st_ino, st_mode, st_nlink, st_uid, st_gid, st_rdev;
	unsigned int st_size, st_atime, st_mtime, st_ctime;
};

#endif /* _UAPI_ASM_LKL_STAT_H */
