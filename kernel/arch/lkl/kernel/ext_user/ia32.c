// SPDX-License-Identifier: GPL-2.0
/*
 * sys_ia32.c: Conversion between 32bit and 64bit native syscalls. Based on
 *             sys_sparc32
 *
 * Copyright (C) 2000		VA Linux Co
 * Copyright (C) 2000		Don Dugger <n0ano@valinux.com>
 * Copyright (C) 1999		Arun Sharma <arun.sharma@intel.com>
 * Copyright (C) 1997,1998	Jakub Jelinek (jj@sunsite.mff.cuni.cz)
 * Copyright (C) 1997		David S. Miller (davem@caip.rutgers.edu)
 * Copyright (C) 2000		Hewlett-Packard Co.
 * Copyright (C) 2000		David Mosberger-Tang <davidm@hpl.hp.com>
 * Copyright (C) 2000,2001,2002	Andi Kleen, SuSE Labs (x86-64 port)
 *
 * These routines maintain argument size conversion between 32bit and 64bit
 * environment. In 2.5 most of this should be moved to a generic directory.
 *
 * This file assumes that there is a hole at the end of user address space.
 *
 * Some of the functions are LE specific currently. These are
 * hopefully all marked.  This should be fixed.
 */

#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/signal.h>
#include <linux/syscalls.h>
#include <linux/times.h>
#include <linux/utsname.h>
#include <linux/mm.h>
#include <linux/uio.h>
#include <linux/poll.h>
#include <linux/personality.h>
#include <linux/stat.h>
#include <linux/rwsem.h>
#include <linux/compat.h>
#include <linux/vfs.h>
#include <linux/ptrace.h>
#include <linux/highuid.h>
#include <linux/sysctl.h>
#include <linux/slab.h>
#include <linux/sched/task.h>
#include <asm/mman.h>
#include <asm/types.h>
#include <linux/uaccess.h>
#include <linux/atomic.h>
#include <asm/ia32.h>
#include <asm/external_tasks.h>
#include <asm/statfs.h>
#include <uapi/linux/eventpoll.h>

/* These are Linux wire layouts, independent of this LP64 kernel's padding. */
static_assert(sizeof(struct compat_statfs64) == 84);
static_assert(__alignof__(struct compat_statfs64) == 4);
static_assert(offsetof(struct compat_statfs64, f_spare) == 68);
static_assert(sizeof(struct lkl_ia32_stat64) == 96);
static_assert(offsetof(struct lkl_ia32_stat64, st_size) == 44);
static_assert(offsetof(struct lkl_ia32_stat64, st_blocks) == 56);
static_assert(offsetof(struct lkl_ia32_stat64, st_ino) == 88);
static_assert(sizeof(struct compat_stat) == 64);
static_assert(__alignof__(compat_u64) == 4);
static_assert(sizeof(struct compat_flock64) == 24);
static_assert(offsetof(struct compat_flock64, l_start) == 4);
static_assert(sizeof(struct compat_rusage) == 72);
static_assert(sizeof(struct old_timeval32) == 8);
static_assert(sizeof(struct compat_sigaction) == 20);
static_assert(offsetof(struct compat_sigaction, sa_mask) == 12);
static_assert(sizeof(struct compat_ipc64_perm) == 36);
static_assert(sizeof(struct compat_semid64_ds) == 64);
static_assert(sizeof(struct compat_msqid64_ds) == 88);
static_assert(sizeof(struct compat_shmid64_ds) == 84);
static_assert(sizeof(struct epoll_event) == 12);
static_assert(offsetof(struct epoll_event, data) == 4);

#define AA(__x)		((unsigned long)(__x))

SYSCALL_DEFINE3(ia32_truncate64, const char __user *, filename,
		unsigned long, offset_low, unsigned long, offset_high)
{
	return ksys_truncate(filename,
			    ((loff_t) offset_high << 32) | offset_low);
}

SYSCALL_DEFINE3(ia32_ftruncate64, unsigned int, fd,
		unsigned long, offset_low, unsigned long, offset_high)
{
	return ksys_ftruncate(fd, ((loff_t) offset_high << 32) | offset_low);
}

/* warning: next two assume little endian */
SYSCALL_DEFINE5(ia32_pread64, unsigned int, fd, char __user *, ubuf,
		u32, count, u32, poslo, u32, poshi)
{
	return ksys_pread64(fd, ubuf, count,
			    ((loff_t)AA(poshi) << 32) | AA(poslo));
}

SYSCALL_DEFINE5(ia32_pwrite64, unsigned int, fd, const char __user *, ubuf,
		u32, count, u32, poslo, u32, poshi)
{
	return ksys_pwrite64(fd, ubuf, count,
			     ((loff_t)AA(poshi) << 32) | AA(poslo));
}


/*
 * Some system calls that need sign extended arguments. This could be
 * done by a generic wrapper.
 */
SYSCALL_DEFINE6(ia32_fadvise64_64, int, fd, __u32, offset_low,
		__u32, offset_high, __u32, len_low, __u32, len_high,
		int, advice)
{
	return ksys_fadvise64_64(fd,
				 (((u64)offset_high)<<32) | offset_low,
				 (((u64)len_high)<<32) | len_low,
				 advice);
}

SYSCALL_DEFINE4(ia32_readahead, int, fd, unsigned int, off_lo,
		unsigned int, off_hi, size_t, count)
{
	return ksys_readahead(fd, ((u64)off_hi << 32) | off_lo, count);
}

SYSCALL_DEFINE6(ia32_sync_file_range, int, fd, unsigned int, off_low,
		unsigned int, off_hi, unsigned int, n_low,
		unsigned int, n_hi, int, flags)
{
	return ksys_sync_file_range(fd,
				    ((u64)off_hi << 32) | off_low,
				    ((u64)n_hi << 32) | n_low, flags);
}

SYSCALL_DEFINE5(ia32_fadvise64, int, fd, unsigned int, offset_lo,
		unsigned int, offset_hi, size_t, len, int, advice)
{
	return ksys_fadvise64_64(fd, ((u64)offset_hi << 32) | offset_lo,
				 len, advice);
}

SYSCALL_DEFINE6(ia32_fallocate, int, fd, int, mode,
		unsigned int, offset_lo, unsigned int, offset_hi,
		unsigned int, len_lo, unsigned int, len_hi)
{
	return ksys_fallocate(fd, mode, ((u64)offset_hi << 32) | offset_lo,
			      ((u64)len_hi << 32) | len_lo);
}

#ifdef CONFIG_IA32_EMULATION
/*
 * Another set for IA32/LFS -- x86_64 struct stat is different due to
 * support for 64bit inode numbers.
 */
static int cp_stat64(struct lkl_ia32_stat64 __user *ubuf, struct kstat *stat)
{
	typeof(ubuf->st_uid) uid = 0;
	typeof(ubuf->st_gid) gid = 0;
	SET_UID(uid, from_kuid_munged(current_user_ns(), stat->uid));
	SET_GID(gid, from_kgid_munged(current_user_ns(), stat->gid));
	if (!user_write_access_begin(ubuf, sizeof(struct lkl_ia32_stat64)))
		return -EFAULT;
	unsafe_put_user(huge_encode_dev(stat->dev), &ubuf->st_dev, Efault);
	unsafe_put_user(stat->ino, &ubuf->__st_ino, Efault);
	unsafe_put_user(stat->ino, &ubuf->st_ino, Efault);
	unsafe_put_user(stat->mode, &ubuf->st_mode, Efault);
	unsafe_put_user(stat->nlink, &ubuf->st_nlink, Efault);
	unsafe_put_user(uid, &ubuf->st_uid, Efault);
	unsafe_put_user(gid, &ubuf->st_gid, Efault);
	unsafe_put_user(huge_encode_dev(stat->rdev), &ubuf->st_rdev, Efault);
	unsafe_put_user(stat->size, &ubuf->st_size, Efault);
	unsafe_put_user(stat->atime.tv_sec, &ubuf->st_atime, Efault);
	unsafe_put_user(stat->atime.tv_nsec, &ubuf->st_atime_nsec, Efault);
	unsafe_put_user(stat->mtime.tv_sec, &ubuf->st_mtime, Efault);
	unsafe_put_user(stat->mtime.tv_nsec, &ubuf->st_mtime_nsec, Efault);
	unsafe_put_user(stat->ctime.tv_sec, &ubuf->st_ctime, Efault);
	unsafe_put_user(stat->ctime.tv_nsec, &ubuf->st_ctime_nsec, Efault);
	unsafe_put_user(stat->blksize, &ubuf->st_blksize, Efault);
	unsafe_put_user(stat->blocks, &ubuf->st_blocks, Efault);
	user_access_end();
	return 0;
Efault:
	user_write_access_end();
	return -EFAULT;
}

COMPAT_SYSCALL_DEFINE2(ia32_stat64, const char __user *, filename,
		       struct lkl_ia32_stat64 __user *, statbuf)
{
	struct kstat stat;
	int ret = vfs_stat(filename, &stat);

	if (!ret)
		ret = cp_stat64(statbuf, &stat);
	return ret;
}

COMPAT_SYSCALL_DEFINE2(ia32_lstat64, const char __user *, filename,
		       struct lkl_ia32_stat64 __user *, statbuf)
{
	struct kstat stat;
	int ret = vfs_lstat(filename, &stat);
	if (!ret)
		ret = cp_stat64(statbuf, &stat);
	return ret;
}

COMPAT_SYSCALL_DEFINE2(ia32_fstat64, unsigned int, fd,
		       struct lkl_ia32_stat64 __user *, statbuf)
{
	struct kstat stat;
	int ret = vfs_fstat(fd, &stat);
	if (!ret)
		ret = cp_stat64(statbuf, &stat);
	return ret;
}

COMPAT_SYSCALL_DEFINE4(ia32_fstatat64, unsigned int, dfd,
		       const char __user *, filename,
		       struct lkl_ia32_stat64 __user *, statbuf, int, flag)
{
	struct kstat stat;
	int error;

	error = vfs_fstatat(dfd, filename, &stat, flag);
	if (error)
		return error;
	return cp_stat64(statbuf, &stat);
}

/*
 * Linux/i386 didn't use to be able to handle more than
 * 4 system call parameters, so these system calls used a memory
 * block for parameter passing..
 */

struct mmap_arg_struct32 {
	unsigned int addr;
	unsigned int len;
	unsigned int prot;
	unsigned int flags;
	unsigned int fd;
	unsigned int offset;
};

COMPAT_SYSCALL_DEFINE1(ia32_mmap, struct mmap_arg_struct32 __user *, arg)
{
	struct mmap_arg_struct32 a;

	if (copy_from_user(&a, arg, sizeof(a)))
		return -EFAULT;

	if (a.offset & ~PAGE_MASK)
		return -EINVAL;

	return ksys_mmap_pgoff(a.addr, a.len, a.prot, a.flags, a.fd,
			       a.offset>>PAGE_SHIFT);
}

/*
 * The 32-bit clone ABI is CONFIG_CLONE_BACKWARDS
 */
COMPAT_SYSCALL_DEFINE5(ia32_clone, unsigned long, clone_flags,
		       unsigned long, newsp, int __user *, parent_tidptr,
		       unsigned long, tls_val, int __user *, child_tidptr)
{
	struct kernel_clone_args args = {
		.flags		= (clone_flags & ~CSIGNAL),
		.pidfd		= parent_tidptr,
		.child_tid	= child_tidptr,
		.parent_tid	= parent_tidptr,
		.exit_signal	= (clone_flags & CSIGNAL),
		.stack		= newsp,
		.tls		= tls_val,
	};

	return kernel_clone(&args);
}
#endif /* CONFIG_IA32_EMULATION */

/* LKL only supplies the entry transport; all family conversion above is Linux's. */
#include "ldt.h"
#include "ia32.h"
#include <asm/vcpu.h>

#define sys_modify_ldt lkl_x64_modify_ldt
#define sys_iopl lkl_x64_iopl
#define sys_ioperm lkl_x64_ioperm
#define sys_set_thread_area lkl_ia32_set_thread_area
#define sys_get_thread_area lkl_ia32_get_thread_area
#define compat_sys_sigreturn lkl_ia32_sigreturn
#define compat_sys_rt_sigreturn lkl_ia32_rt_sigreturn
/* FreeBSD owns CPUID/TSC instruction-control state; no per-task Linux control hook. */
#define compat_sys_arch_prctl sys_ni_syscall
asmlinkage long compat_sys_old_getrlimit(unsigned int resource,
					struct compat_rlimit __user *rlim);
#define sys_alarm lkl_ia32_alarm
/* The CPUs the guest reports are the host's (asm/vcpu.h), not Linux's one. */
#define compat_sys_sched_getaffinity lkl_compat_sys_sched_getaffinity
#define compat_sys_sched_setaffinity lkl_compat_sys_sched_setaffinity
#define sys_getcpu lkl_sys_getcpu

static long lkl_ia32_alarm(unsigned long seconds)
{
	return lkl_task_alarm((unsigned int)seconds);
}


typedef long (*lkl_ia32_fn)(unsigned long, unsigned long, unsigned long,
	unsigned long, unsigned long, unsigned long);
#define __SYSCALL(nr, symbol) [nr] = (lkl_ia32_fn)symbol,
#define __SYSCALL_NORETURN(nr, symbol) __SYSCALL(nr, symbol)
#define __SYSCALL_WITH_COMPAT(nr, symbol, compat) __SYSCALL(nr, compat)
#define __SYSCALL_COMPAT_NORETURN(nr, symbol, compat) __SYSCALL(nr, compat)
static lkl_ia32_fn const lkl_ia32_table[] = {
#include "syscall_table_32.h"
};
#undef __SYSCALL
#undef __SYSCALL_WITH_COMPAT
#undef __SYSCALL_NORETURN
#undef __SYSCALL_COMPAT_NORETURN

long lkl_ia32_invoke(struct pt_regs *regs, unsigned long nr)
{
	if (nr >= ARRAY_SIZE(lkl_ia32_table))
		return -ENOSYS;
	return lkl_ia32_table[nr]((u32)regs->bx, (u32)regs->cx, (u32)regs->dx,
		(u32)regs->si, (u32)regs->di, (u32)regs->bp);
}
