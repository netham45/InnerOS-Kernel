// SPDX-License-Identifier: GPL-2.0
#include <linux/atomic.h>
#include <asm/sigstat.h>
#include <linux/audit.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/irqflags.h>
#include <linux/kernel_stat.h>
#include <linux/kernel.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/seccomp.h>
#include <linux/signal.h>
#include <linux/syscalls.h>
#include <linux/syscall_user_dispatch.h>
#include <linux/spinlock.h>
#ifdef LKL_FUTEX_WORD_PROBE
#include <linux/futex.h>
#include <linux/init.h>
#include <linux/ktime.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#endif
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#define CREATE_TRACE_POINTS
#include <trace/events/syscalls.h>
#undef CREATE_TRACE_POINTS

#include <asm/cpu.h>
#include <asm/vcpu.h>
#include <asm/external_tasks.h>
#include <asm/ext_user.h>
#include <asm/ext_user_cpu_held.h>
#include <asm/ext_user_mm.h>
#include <asm/host_ops.h>
#include <asm/processor.h>
#include <asm/sched.h>
#include <asm/syscall.h>
#include <asm/syscalls.h>

#include "../../../../kernel/entry/common.h"
#include "layout.h"
#include "ldt.h"
#include "xstate.h"
#include "ia32.h"
#include "../ident_gate.h"
#include "../observability_internal.h"

#if defined(LKL_PF) && LKL_PF
#include <linux/kdev_t.h>
#include <linux/magic.h>
#include <linux/sched/clock.h>
#include <asm/lkl_pf.h>
#include <asm/vdso.h>
enum {
#define PF_KIND(name, value, desc) name = value,
#include <lkl_pf_kinds_sys.h>
#undef PF_KIND
};

static u64 sys_pf_active_stamp(u64 cycles)
{
	u64 now = lkl_pf_tsc_ns(cycles);

	return lkl_pf_on(now) ? now : 0;
}

static void sys_pf_cycles(struct lkl_pf_sys_stages *pf, enum lkl_pf_sys_stage stage,
			  u64 start, u64 end)
{
	u64 ns;

	if (!pf || !start || start > end)
		return;
	ns = lkl_tsc_cycles_to_ns(end - start);
	/* A real sub-ns interval may round to zero. Check a nonzero
	 * reference duration before replacing the unavailable slot. */
	if (!ns && !lkl_tsc_cycles_to_ns(PF_TSC_KHZ))
		return;
	lkl_pf_sys_duration(pf, stage, ns);
}

/* Same charge as the detached scheduler, but read-only: no rq lock or
 * clock update. Subtract user time because native-user charges are folded
 * into sum_exec_runtime by lkl_flush_native_time_locked(). */
static u64 sys_pf_guest_runtime(struct task_struct *task)
{
#ifdef CONFIG_LKL_SMP
	u64 runtime;

	if (lkl_thread_detached_task(raw_smp_processor_id()) != task)
		return U64_MAX;
	runtime = READ_ONCE(task->se.sum_exec_runtime) - READ_ONCE(task->utime);
	return runtime + atomic64_read(&task->thread.pending_kernel_ns) +
		sched_clock() - task->thread.detached_since_ns;
#else
	return U64_MAX;
#endif
}

/* Called in process context before the handler or from a poll/select path
 * that already owns the parsed fd set. Does not fault in user memory. */
void lkl_pf_fd(int fd, u64 now, u32 tid);
void lkl_pf_fd(int fd, u64 now, u32 tid)
{
	struct fd ref;
	struct file *file;
	struct inode *inode;
	unsigned int type, cls = 0;
	u64 obj;

	if (fd < 0)
		return;
	ref = fdget(fd);
	file = fd_file(ref);
	if (!file) {
		lkl_pf_rec(SYS_FD, tid, now, now, fd, 0, 0);
		return;
	}
	inode = file_inode(file);
	type = inode->i_mode & S_IFMT;
	obj = (unsigned long)file;
	if (type == S_IFIFO) {
		cls = 1;
		obj = (unsigned long)file->private_data;
	} else if (type == S_IFSOCK) {
		cls = 2;
		obj = (unsigned long)file->private_data;
	} else if (type == S_IFCHR && imajor(inode) == 226) { /* Linux DRM major */
		cls = 4;
		obj = new_encode_dev(inode->i_rdev);
	} else if (inode->i_sb->s_magic == ANON_INODE_FS_MAGIC) {
		const char *name = file->f_path.dentry->d_name.name;

		if (!strcmp(name, "[eventfd]"))
			cls = 3;
		else if (!strcmp(name, "[eventpoll]"))
			cls = 5;
		if (cls)
			obj = (unsigned long)file->private_data;
	}
	lkl_pf_rec(SYS_FD, tid, now, now, (u64)cls << 48 | (u64)type << 32 | (u32)fd,
		   inode->i_ino, obj);
	fdput(ref);
}

static bool sys_pf_scalar_fd(unsigned long nr, bool ia32)
{
	if (ia32) {
		switch (nr) {
		case 3: case 4:		/* read, write */
		case 54:		/* ioctl */
		case 145: case 146:	/* readv, writev */
		case 180: case 181:	/* pread64, pwrite64 */
		case 255: case 256:	/* epoll_ctl, epoll_wait */
		case 319:		/* epoll_pwait */
		case 333: case 334:	/* preadv, pwritev */
		case 337: case 345:	/* recvmmsg, sendmmsg */
		case 369: case 370: case 371: case 372: /* sendto/msg, recvfrom/msg */
		case 378: case 379:	/* preadv2, pwritev2 */
		case 417:		/* recvmmsg_time64 */
		case 441:		/* epoll_pwait2 */
			return true;
		default:
			return false;
		}
	}
	switch (nr) {
	case 0: case 1:		/* read, write */
	case 16:		/* ioctl */
	case 17: case 18: case 19: case 20: /* pread64, pwrite64, readv, writev */
	case 44: case 45: case 46: case 47: /* sendto, recvfrom, sendmsg, recvmsg */
	case 232: case 233:	/* epoll_wait, epoll_ctl */
	case 281:		/* epoll_pwait */
	case 295: case 296:	/* preadv, pwritev */
	case 299: case 307:	/* recvmmsg, sendmmsg */
	case 327: case 328:	/* preadv2, pwritev2 */
	case 441:		/* epoll_pwait2 */
		return true;
	default:
		return false;
	}
}
#endif

/*
 * The -EIO diagnostics of this file are counted (and, where the lease is held, recorded for a deferred print), never printed from the entry path:
 * diag_log.h explains the rules.
 */
#define LKL_DIAG_PRINTK(...)	pr_emerg(__VA_ARGS__)
#include "diag_log.h"

static struct lkl_diag_ring lkl_diag_ring;
static DEFINE_RAW_SPINLOCK(lkl_diag_lock);
/* Plain u64, __atomic_* at every access: lkl_ext_diag_count() runs WITHOUT the CPU lease (the -EIO paths) and SNAPSHOT ext-user reads them lease-free; atomic64_t is the generic UP
 * version (local_irq_save/restore of the one global irqs_enabled flag) and would flip it under the lease holder (check_irqs_on BUG; KPI 'Host-called Linux helpers'). */
static u64 lkl_diag_count[LKL_DIAG_STAGES];
static u64 lkl_diag_last_nr[LKL_DIAG_STAGES], lkl_diag_last_result[LKL_DIAG_STAGES];

/* The work item: process context, outside any lease hold. */
static void lkl_diag_work_fn(struct work_struct *work)
{
	static struct lkl_diag_rec rec;	/* a work item never runs concurrently with itself */
	unsigned long flags;

	for (;;) {
		int more;

		raw_spin_lock_irqsave(&lkl_diag_lock, flags);
		more = lkl_diag_ring_pop(&lkl_diag_ring, &rec);
		raw_spin_unlock_irqrestore(&lkl_diag_lock, flags);
		if (!more)
			return;
		if (!printk_ratelimit()) {
			raw_spin_lock_irqsave(&lkl_diag_lock, flags);
			__atomic_store_n(&lkl_diag_ring.suppressed, lkl_diag_ring.suppressed + 1, __ATOMIC_RELAXED);	/* under the ring lock; read lock-free by the snapshot */
			raw_spin_unlock_irqrestore(&lkl_diag_lock, flags);
			continue;
		}
		lkl_diag_rec_emit(&rec);
	}
}
static DECLARE_WORK(lkl_diag_work, lkl_diag_work_fn);

/* Any context, lease or not: a counter and the last event's syscall number / result.  No Linux state is touched. */
static void lkl_ext_diag_count(u32 stage, u64 nr, s64 result)
{
	__atomic_add_fetch(&lkl_diag_count[stage], 1, __ATOMIC_RELAXED);
	__atomic_store_n(&lkl_diag_last_nr[stage], nr, __ATOMIC_RELAXED);
	__atomic_store_n(&lkl_diag_last_result[stage], (u64)result, __ATOMIC_RELAXED);
}

/* Lease held (task context): the counter plus one record for the deferred printer. */
static void lkl_ext_diag_record(u32 stage, struct task_struct *task, s64 result, s64 action)
{
	struct lkl_diag_rec rec = {
		.syscall = (unsigned long)task->thread.regs.orig_ax, .result = result, .action = action,
		.pid = task_pid_vnr(task), .stage = stage,
	};
	unsigned long flags;
	int stored;

	lkl_ext_diag_count(stage, rec.syscall, result);
	raw_spin_lock_irqsave(&lkl_diag_lock, flags);
	stored = lkl_diag_ring_push(&lkl_diag_ring, &rec);
	raw_spin_unlock_irqrestore(&lkl_diag_lock, flags);
	if (stored)
		schedule_work(&lkl_diag_work);
}

/*
 * SNAPSHOT ext-user (core/entry/snap_kernel.c): out[0..3] = -EIO count per stage, out[4..7] = syscall number of the last event per stage,
 * out[8..11] = its result, out[12] = records lost (ring full), out[13] = records skipped by printk_ratelimit().
 */
int lkl_ext_user_entry_diag_snapshot(u64 *out)
{
	u32 i;

	if (!out)
		return -EINVAL;
	for (i = 0; i < LKL_DIAG_STAGES; i++) {
		out[i] = __atomic_load_n(&lkl_diag_count[i], __ATOMIC_RELAXED);
		out[4 + i] = __atomic_load_n(&lkl_diag_last_nr[i], __ATOMIC_RELAXED);
		out[8 + i] = __atomic_load_n(&lkl_diag_last_result[i], __ATOMIC_RELAXED);
	}
	/* Lease-free: no ring lock (a raw_spin_lock_irqsave flips irqs_enabled).  The two counters are aligned u64 words written under the lock by the lease holder. */
	out[12] = __atomic_load_n(&lkl_diag_ring.drops, __ATOMIC_RELAXED);
	out[13] = __atomic_load_n(&lkl_diag_ring.suppressed, __ATOMIC_RELAXED);
	return 0;
}

#define LKL_X64_NR_MMAP 9U
#define LKL_X64_NR_MUNMAP 11U
#define LKL_X64_NR_MREMAP 25U
#define LKL_X64_NR_MSYNC 26U
#define LKL_X64_NR_FSYNC 74U
#define LKL_X64_NR_FDATASYNC 75U
#define LKL_X64_NR_RT_SIGRETURN 15U
#define LKL_X64_NR_EXIT 60U
#define LKL_X64_NR_ARCH_PRCTL 158U
#define LKL_X64_NR_SYNC 162U
#define LKL_X64_NR_EXIT_GROUP 231U
#define LKL_X64_NR_SYNCFS 306U

#define LKL_X64_ARCH_SET_GS 0x1001
#define LKL_X64_ARCH_SET_FS 0x1002
#define LKL_X64_ARCH_GET_FS 0x1003
#define LKL_X64_ARCH_GET_GS 0x1004
#define LKL_X64_ARCH_GET_CPUID 0x1011
#define LKL_X64_ARCH_SET_CPUID 0x1012

#define LKL_X64_XFEATURE_FPSSE 3ULL
#define LKL_X64_FXSAVE_SIZE 512U
#define LKL_X64_XSAVE_MIN_SIZE 576U
#define LKL_X64_XSAVE_HEADER_OFFSET 512U
#define LKL_X64_MXCSR_OFFSET 24U
#define LKL_X64_MXCSR_MASK_OFFSET 28U
#define LKL_X64_FCW_OFFSET 0U
#define LKL_X64_MXCSR_DEFAULT 0x1f80U
#define LKL_X64_MXCSR_MASK_DEFAULT 0x0000ffbfU
#define LKL_X64_FCW_DEFAULT 0x037fU

struct lkl_x64_xsave_header {
	u64 xstate_bv;
	u64 xcomp_bv;
	u64 reserved[6];
};

static long lkl_x64_unsupported(unsigned long a0, unsigned long a1,
	unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5)
{
	return -ENOSYS;
}

static long lkl_x64_arch_prctl(unsigned long code, unsigned long address,
	unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5)
{
	struct thread_struct *thread = &current->thread;

	switch (code) {
	case LKL_X64_ARCH_SET_FS:
		thread->fs_base = address;
		thread->fs_sel = 0;	/* Linux: setting the base selects base-driven mode (fsindex = 0) */
		return 0;
	case LKL_X64_ARCH_SET_GS:
		thread->gs_base = address;
		thread->gs_sel = 0;
		return 0;
	case LKL_X64_ARCH_GET_FS:
		return put_user(thread->fs_base, (u64 __user *)address);
	case LKL_X64_ARCH_GET_GS:
		return put_user(thread->gs_base, (u64 __user *)address);
	case LKL_X64_ARCH_GET_CPUID:
		return 1;	/* CPUID is never faulting here: arch/x86 get_cpuid_mode() = !TIF_NOCPUID */
	case LKL_X64_ARCH_SET_CPUID:
		/* arch/x86 set_cpuid_mode(): -ENODEV when the CPU has no CPUID faulting.  The guest's CPUID executes natively and FreeBSD has no per-thread CPUID faulting
		 * (MSR_MISC_FEATURES_ENABLES would have to follow every context switch), so this is the CPU-without-the-feature answer. */
		return -ENODEV;
	default:
		return -EINVAL;
	}
}

static long lkl_x64_mmap(unsigned long address, unsigned long length,
	unsigned long prot, unsigned long flags, unsigned long fd,
	unsigned long offset)
{
	if (offset & ~PAGE_MASK)
		return -EINVAL;
	return sys_mmap_pgoff(address, length, prot, flags, fd,
			      offset >> PAGE_SHIFT);
}

static long lkl_x64_rt_sigreturn(unsigned long a0, unsigned long a1,
	unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5)
{
	return lkl_ext_user_rt_sigreturn(current->thread.ext_user_task,
		(struct lkl_ext_user_regs *)&current->thread.regs);
}

static long lkl_x64_alarm(unsigned long seconds, unsigned long a1,
	unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5)
{
	(void)a1;
	(void)a2;
	(void)a3;
	(void)a4;
	(void)a5;
	return lkl_task_alarm((unsigned int)seconds);
}

/* The x86-only entry points have no generic SYSCALL_DEFINE metadata. */
SYSCALL_METADATA(_mmap, 6, unsigned long, addr, unsigned long, len,
		 unsigned long, prot, unsigned long, flags, unsigned long, fd,
		 unsigned long, off);
SYSCALL_METADATA(_arch_prctl, 2, int, option, unsigned long, arg2);
SYSCALL_METADATA(_rt_sigreturn, 0);
SYSCALL_METADATA(_modify_ldt, 3, int, func, void __user *, ptr,
		 unsigned long, bytecount);
SYSCALL_METADATA(_iopl, 1, unsigned int, level);
SYSCALL_METADATA(_ioperm, 3, unsigned long, from, unsigned long, num,
		 int, turn_on);

/* Architecture-only x86 calls use LKL's native-user implementations. */
#define sys_modify_ldt lkl_x64_modify_ldt
#define sys_iopl lkl_x64_iopl
#define sys_ioperm lkl_x64_ioperm
#define sys_arch_prctl lkl_x64_arch_prctl
#undef sys_alarm
#define sys_alarm lkl_x64_alarm
#undef sys_mmap
#define sys_mmap lkl_x64_mmap
#undef sys_rt_sigreturn
#define sys_rt_sigreturn lkl_x64_rt_sigreturn
/* The CPUs the guest reports are the host's (asm/vcpu.h), not Linux's one. */
#define sys_sched_getaffinity lkl_sys_sched_getaffinity
#define sys_sched_setaffinity lkl_sys_sched_setaffinity
#define sys_getcpu lkl_sys_getcpu

#define __SYSCALL(nr, symbol) [nr] = (lkl_x64_syscall_fn)(symbol),
#define __SYSCALL_NORETURN(nr, symbol) __SYSCALL(nr, symbol)
#define __SYSCALL_WITH_COMPAT(nr, symbol, compat) __SYSCALL(nr, symbol)
#define __SYSCALL_COMPAT_NORETURN(nr, symbol, compat) __SYSCALL(nr, symbol)
const lkl_x64_syscall_fn sys_call_table[__NR_lkl_x64_syscalls] = {
	[0 ... __NR_lkl_x64_syscalls - 1] = lkl_x64_unsupported,
#include "syscall_table.h"
};
#undef __SYSCALL
#undef __SYSCALL_NORETURN
#undef __SYSCALL_WITH_COMPAT
#undef __SYSCALL_COMPAT_NORETURN

static_assert(sizeof(struct pt_regs) == 21 * sizeof(u64));
static_assert(offsetof(struct pt_regs, orig_ax) == 15 * sizeof(u64));
static_assert(offsetof(struct lkl_ext_user_regs, orig_rax) ==
	      offsetof(struct pt_regs, orig_ax));
static_assert(offsetof(struct lkl_ext_user_regs, rip) ==
	      offsetof(struct pt_regs, ip));
static_assert(offsetof(struct lkl_ext_user_regs, rsp) ==
	      offsetof(struct pt_regs, sp));

static void lkl_ext_regs_to_pt(struct pt_regs *to,
			       const struct lkl_ext_user_regs *from)
{
	memcpy(to, from, sizeof(*to));
}

static void lkl_ext_regs_from_pt(struct lkl_ext_user_regs *to,
				 const struct pt_regs *from,
				 const struct thread_struct *thread)
{
	memcpy(to, from, sizeof(*from));
	to->fs_base = thread->fs_base;
	to->gs_base = thread->gs_base;
	lkl_ldt_export(container_of(thread, struct task_struct, thread), to);
}

static void lkl_ext_init_xstate(struct thread_struct *thread)
{
	u16 fcw = LKL_X64_FCW_DEFAULT;
	u32 mxcsr = LKL_X64_MXCSR_DEFAULT;
	u32 mask = LKL_X64_MXCSR_MASK_DEFAULT;

	if (thread->xstate->size)
		return;
	lkl_xstate_clear(thread->xstate);
	thread->xstate->size = LKL_X64_FXSAVE_SIZE;
	thread->xstate->xfeatures = LKL_X64_XFEATURE_FPSSE;
	memcpy(thread->xstate->data + LKL_X64_FCW_OFFSET, &fcw, sizeof(fcw));
	memcpy(thread->xstate->data + LKL_X64_MXCSR_OFFSET, &mxcsr, sizeof(mxcsr));
	memcpy(thread->xstate->data + LKL_X64_MXCSR_MASK_OFFSET, &mask,
	       sizeof(mask));
}

static int lkl_ext_validate_xstate(const struct lkl_ext_user_xstate *xstate)
{
	const struct lkl_x64_xsave_header *header;
	unsigned int i;
	{
		u32 mxcsr, mxcsr_mask;

		memcpy(&mxcsr, xstate->data + LKL_X64_MXCSR_OFFSET,
		       sizeof(mxcsr));
		memcpy(&mxcsr_mask, xstate->data + LKL_X64_MXCSR_MASK_OFFSET,
		       sizeof(mxcsr_mask));
		if (!mxcsr_mask)
			mxcsr_mask = LKL_X64_MXCSR_MASK_DEFAULT;
		if (mxcsr & ~mxcsr_mask)
			return -EINVAL;
	}

	if (xstate->reserved ||
	    (xstate->size != LKL_X64_FXSAVE_SIZE &&
	     (xstate->size < LKL_X64_XSAVE_MIN_SIZE ||
	      xstate->size > lkl_xstate_capacity)) ||
	    !xstate->xfeatures ||
	    (xstate->xfeatures & LKL_X64_XFEATURE_FPSSE) !=
	     LKL_X64_XFEATURE_FPSSE)
		return -EINVAL;
	if (xstate->size == LKL_X64_FXSAVE_SIZE)
		return xstate->xfeatures == LKL_X64_XFEATURE_FPSSE ? 0 : -EINVAL;
	header = (const void *)(xstate->data + LKL_X64_XSAVE_HEADER_OFFSET);
	if (header->xcomp_bv || header->xstate_bv & ~xstate->xfeatures)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(header->reserved); i++)
		if (header->reserved[i])
			return -EINVAL;
	return 0;
}

static int lkl_ext_xstate_result(struct task_struct *task, int ret)
{
	/* A ptracer may inspect another task's FP state while that task is
	 * stopped in a syscall.  Report the failure to the ptracer, not to the
	 * tracee's unrelated syscall continuation. */
	ret = ret > 0 ? -EIO : ret;
	if (task == current && task->thread.ext_user_active)
		task->thread.xstate_error = ret;
	return ret;
}

int lkl_ext_user_pull_xstate(struct task_struct *task)
{
	int ret;

	if (!task)
		return -EINVAL;
	lkl_ext_init_xstate(&task->thread);
	if (task->thread.xstate_ops.get) {
		ret = task->thread.xstate_ops.get(&task->thread.xstate_ctx,
						task->thread.xstate);
		if (ret)
			return lkl_ext_xstate_result(task, ret);
	}
	return lkl_ext_xstate_result(task,
		lkl_ext_validate_xstate(task->thread.xstate));
}

int lkl_ext_user_push_xstate(struct task_struct *task)
{
	int ret;

	if (!task)
		return -EINVAL;
	ret = lkl_ext_validate_xstate(task->thread.xstate);
	if (!ret && task->thread.xstate_ops.set)
		ret = task->thread.xstate_ops.set(&task->thread.xstate_ctx,
						task->thread.xstate);
	return lkl_ext_xstate_result(task, ret);
}

void lkl_ext_user_sync_traps(void)
{
	struct thread_struct *t = &current->thread;
	struct lkl_native_traps *n = &t->native_traps;
	const bool dispatch = test_thread_flag(TIF_SYSCALL_USER_DISPATCH);

	memcpy(n->dr, t->debugregs.addr, sizeof(n->dr));
	n->dr7 = t->debugregs.dr7;
	n->direct_start = dispatch ? current->syscall_dispatch.offset : 0;
	n->direct_len = dispatch ? current->syscall_dispatch.len : ~0ULL;
	t->native_traps_stale = false;
	if (t->xstate_ops.set_traps)
		t->xstate_ops.set_traps(&t->xstate_ctx, n);
}

int lkl_ext_user_register_xstate_ops(struct lkl_external_task *handle,
	const struct lkl_ext_user_xstate_ops *ops, const struct lkl_native_thread *ctx)
{
	struct task_struct *task;
	int ret;

	if (!handle || !ops || !ops->get || !ops->set || !ctx)
		return -EINVAL;
	task = lkl_ext_user_task_struct(handle);
	if (!task)
		return -EPERM;
	/* Rebinding an existing endpoint must not restore a stale cached image. */
	if (task->thread.xstate_ops.get) {
		ret = lkl_ext_user_pull_xstate(task);
		if (ret)
			return ret;
	}
	lkl_ext_init_xstate(&task->thread);
	ret = lkl_ext_validate_xstate(task->thread.xstate);
	if (!ret)
		ret = ops->set(ctx, task->thread.xstate);
	if (ret)
		return lkl_ext_xstate_result(task, ret);
	task->thread.xstate_ops = *ops;
	task->thread.xstate_ctx = *ctx;
	task->thread.native_traps_stale = true;
	ret = lkl_ldt_sync_slow(task);
	if (ret)
		return lkl_ext_xstate_result(task, ret);
	return lkl_ext_xstate_result(task, 0);
}

int lkl_ext_user_begin_cpu_held(struct lkl_external_task *handle)
{
	struct task_struct *task;
	struct lkl_sysprof_pending *prof;
	lkl_ext_user_check_uapi_layouts();
	task = lkl_ext_user_task_struct(handle);
	if (!task)
		return -EPERM;
	if (task->thread.ext_user_active)
		return -EBUSY;
	/*
	 * A newly-cloned task runs schedule_tail() during this first switch.
	 * Publish external uaccess before the switch so CHILD_SETTID is copied
	 * through the child's Linux page tables rather than dereferenced by the
	 * host process.
	 */
	task->thread.ext_user_active = true;
	lkl_external_ident_note_begin(task);
	task->thread.ext_user_task = handle;
	prof = lkl_external_task_sysprof_slot(handle);
	if (prof)		/* always-on syscall stage profile (asm/sysprof.h): the bind stage split at switch_to_host_task */
		prof->sw0 = lkl_cpu_acct_tsc();
	if (!READ_ONCE(task->exit_state))
		switch_to_host_task(task);
	if (prof)
		prof->sw1 = lkl_cpu_acct_tsc();
	lkl_ext_user_uaccess_reset();
	task->thread.xstate_error = 0;
	{
		/* user time the native thread ran since its previous entry, noted by the host */
		u64 user_ns = lkl_external_task_take_user_ns(handle);
#ifdef CONFIG_LKL_SMP
		if (user_ns)
			atomic64_add(user_ns, &task->thread.pending_user_ns);
		if (lkl_native_time_due(task))
			lkl_flush_native_time(task);
#else

		if (user_ns)
			lkl_account_native_user_time(task, user_ns);	/* utime + runtime + the thread group's CPUCLOCK_SCHED sample (kernel/time/posix-cpu-timers.c) */
#endif
#line 434
	}
	return 0;
}

int lkl_ext_user_begin(struct lkl_external_task *handle)
{
	int ret = lkl_cpu_get();

	if (ret < 0)
		return ret;
	lkl_cpu_acct_hint(LKL_CPU_ACCT_HOLD_EXT_OTHER);
	ret = lkl_ext_user_begin_cpu_held(handle);
	if (ret)
		lkl_cpu_put();
	return ret;
}

void lkl_ext_user_end_cpu_held(struct lkl_external_task *handle)
{
	struct task_struct *task = lkl_ext_user_task_struct(handle);
	lkl_ext_user_uaccess_reset();

	if (task) {
		lkl_external_ident_note_end(handle, task);
		task->thread.ext_user_active = false;
		task->thread.ext_user_task = NULL;
		lkl_sched_park(task);	/* back to user code: runnable but needs no Linux context until the next bind */
	}
}

void lkl_ext_user_end(struct lkl_external_task *handle)
{
	lkl_ext_user_end_cpu_held(handle);
	lkl_cpu_put();
}

/*
 * Sub-step stamps of a syscall lease hold (see lkl_cpu_acct_steps_commit()),
 * kept in the handle: [0] lease acquired, [1] bind/switch_to_host_task done,
 * [2] xstate/register import done, [3] syscall body entered, [4] body
 * returned (zero = no body ran), [5] signal/xstate export and uaccess resets
 * done; the committer adds [6], the lease release.  [1] also arms the
 * record by clearing [4], so a hold whose body never returned commits nothing.
 */
static __always_inline void lkl_ext_acct_step_begin(u64 *step, u64 bound)
{
	if (step) {
		step[0] = lkl_cpu_acct_acquired_tsc();
		step[1] = bound;
#if defined(LKL_PF) && LKL_PF
		step[3] = 0;
#endif
		step[4] = 0;
		/* The bind stage ends here; import runs until the body. */
		lkl_cpu_acct_stage(current, LKL_CPU_ACCT_KEY_IMPORT, step[1]);
	}
}

/*
 * lkl_ext_user_begin() for the syscall/fault entries: also classifies the
 * CPU hold (@kind) and stamps the handle with the TSC of the host call's
 * entry and of the lease acquisition (acquired_tsc shares the hold's own
 * start reading: no extra rdtsc).  lkl_ext_user_end_acct() adds the release
 * stamp.  Other begin/end users leave the stamps untouched.
 */
int lkl_ext_user_begin_acct(struct lkl_external_task *handle,
			    enum lkl_cpu_acct_hold_kind kind)
{
	struct lkl_ext_acct_stamps *stamps;
	u64 enter = lkl_cpu_acct_tsc();
	u64 acquired, bound;
	int ret;

	/* Lease-free phase marker for the core's endpoint probe (lkl_external_task_phase_set; ps5: ept stuck): 1 = waiting in lkl_cpu_get(), 2 = lease held, binding, 3 = in the body, 4 = done. */
	lkl_external_task_phase_set(handle, 1, enter);
	ret = lkl_cpu_get();

	if (ret < 0) {
		lkl_external_task_phase_set(handle, 4, lkl_cpu_acct_tsc());
		return ret;
	}
	{
		struct lkl_sysprof_pending *prof = lkl_external_task_sysprof_slot(handle);

		if (prof)		/* always-on syscall stage profile (asm/sysprof.h): the acquisition tail is the first part of the bind stage */
			prof->got = lkl_cpu_acct_tsc();
	}
	lkl_cpu_acct_hint(kind);
	acquired = lkl_cpu_acct_acquired_tsc();
	lkl_external_task_phase_set(handle, 2, acquired);
	ret = lkl_ext_user_begin_cpu_held(handle);
	if (ret) {
		lkl_external_task_phase_set(handle, 4, lkl_cpu_acct_tsc());
		lkl_cpu_put();
		return ret;
	}
	bound = lkl_cpu_acct_tsc();
	lkl_external_task_phase_set(handle, 3, bound);
	if (kind == LKL_CPU_ACCT_HOLD_SYSCALL)
		lkl_ext_acct_step_begin(lkl_external_task_acct_steps_slot(handle), bound);
	else if (kind == LKL_CPU_ACCT_HOLD_FAULT)
		lkl_cpu_acct_stage(current, LKL_CPU_ACCT_KEY_FAULT, bound);
	stamps = lkl_external_task_acct_slot(handle);
	if (stamps) {
		stamps->enter_tsc = enter;
		stamps->acquired_tsc = acquired;
		stamps->released_tsc = 0;
	}
	return 0;
}

void lkl_ext_user_end_acct(struct lkl_external_task *handle)
{
	struct lkl_ext_acct_stamps *stamps = lkl_external_task_acct_slot(handle);
	struct lkl_sysprof_pending *prof = lkl_external_task_sysprof_slot(handle);
	u64 now = lkl_cpu_acct_tsc();

	lkl_external_task_phase_set(handle, 4, now);

	if (stamps)
		stamps->released_tsc = now;
	/* lkl_ext_user_end() in two halves: the always-on syscall stage profile (asm/sysprof.h) times the park apart from the lease put */
	lkl_ext_user_end_cpu_held(handle);
	if (prof)
		prof->parked = lkl_cpu_acct_tsc();
	lkl_cpu_put();
}

bool lkl_ext_user_active(void)
{
	return current->thread.ext_user_active;
}

struct lkl_external_task *lkl_ext_user_current_task(void)
{
	return lkl_ext_user_active() ? current->thread.ext_user_task : NULL;
}

int lkl_ext_user_validate_xstate_cpu_held(
	const struct lkl_ext_user_xstate *xstate)
{
	if (!xstate)
		return -EINVAL;
	return lkl_ext_validate_xstate(xstate);
}

int lkl_ext_user_set_xstate_task_cpu_held(struct task_struct *task,
					   const struct lkl_ext_user_xstate *xstate)
{
	int ret;

	if (!task || !xstate)
		return -EINVAL;
	ret = lkl_ext_validate_xstate(xstate);
	if (ret)
		return ret;
	if (task->thread.xstate_ops.set) {
		ret = task->thread.xstate_ops.set(&task->thread.xstate_ctx, xstate);
		if (ret)
			return lkl_ext_xstate_result(task, ret);
	}
	memcpy(task->thread.xstate, xstate, sizeof(*xstate) + xstate->size);
	return 0;
}

int lkl_ext_user_set_xstate(struct lkl_external_task *handle,
			    const struct lkl_ext_user_xstate *xstate)
{
	int ret = lkl_ext_user_begin(handle);

	if (ret)
		return ret;
	ret = lkl_ext_user_set_xstate_task_cpu_held(
		lkl_ext_user_task_struct(handle), xstate);
	lkl_ext_user_end(handle);
	return ret;
}

int lkl_ext_user_get_xstate_task_cpu_held(struct task_struct *task,
					   struct lkl_ext_user_xstate *xstate)
{
	if (!task || !xstate)
		return -EINVAL;
	{
		int ret = lkl_ext_user_pull_xstate(task);

		if (ret)
			return ret;
	}
	memcpy(xstate, task->thread.xstate,
	       sizeof(*xstate) + task->thread.xstate->size);
	return 0;
}

int lkl_ext_user_get_xstate(struct lkl_external_task *handle,
			    struct lkl_ext_user_xstate *xstate)
{
	int ret = lkl_ext_user_begin(handle);

	if (ret)
		return ret;
	ret = lkl_ext_user_get_xstate_task_cpu_held(
		lkl_ext_user_task_struct(handle), xstate);
	lkl_ext_user_end(handle);
	return ret;
}

int lkl_ext_user_take_signal_events(struct lkl_external_task *handle,
				    u64 *deliveries, u64 *returns)
{
	struct task_struct *task;
	int ret;

	if (!handle || !deliveries || !returns)
		return -EINVAL;
	ret = lkl_ext_user_begin(handle);
	if (ret)
		return ret;
	task = lkl_ext_user_task_struct(handle);
	*deliveries = task->thread.ext_user_signal_deliveries;
	*returns = task->thread.ext_user_signal_returns;
	task->thread.ext_user_signal_deliveries = 0;
	task->thread.ext_user_signal_returns = 0;
	lkl_ext_user_end(handle);
	return 0;
}

static long lkl_ext_ptrace_seccomp_audit_enter(struct pt_regs *regs)
{
	unsigned long args[6];
	long nr = regs->orig_ax;

	/* First, as in kernel/entry/common.c: the call may be another system's, which nothing below can read. */
	if (unlikely(test_syscall_work(SYSCALL_USER_DISPATCH)) &&
	    syscall_user_dispatch(regs))
		return -1;
	if (test_thread_flag(TIF_SYSCALL_TRACE) &&
	    ptrace_report_syscall_entry(regs))
		return -1;
	if (test_thread_flag(TIF_SECCOMP)) {
#if defined(LKL_PF) && LKL_PF
		struct lkl_pf_sys_stages *pf = current->thread.pf_sys;
		u64 start = pf ? lkl_cpu_acct_tsc() : 0;
#endif
		int decision = __secure_computing(NULL);

#if defined(LKL_PF) && LKL_PF
		if (pf) {
			sys_pf_cycles(pf, LKL_PF_SYS_SECCOMP, start, lkl_cpu_acct_tsc());
			if (decision == -1)
				pf->flags |= 0x100;
		}
#endif
		if (decision == -1)
			return -1;
	}
	nr = syscall_get_nr(current, regs);
#ifdef CONFIG_HAVE_SYSCALL_TRACEPOINTS
	if (unlikely(test_syscall_work(SYSCALL_TRACEPOINT))) {
		trace_sys_enter(regs, nr);
		nr = syscall_get_nr(current, regs);
	}
#endif
	if (unlikely(audit_context())) {
		syscall_get_arguments(current, regs, args);
		audit_syscall_entry(nr, args[0], args[1], args[2], args[3]);
	}
	return nr;
}

static void lkl_ext_ptrace_audit_exit(struct pt_regs *regs)
{
	if (unlikely(test_syscall_work(SYSCALL_USER_DISPATCH)) &&
	    current->syscall_dispatch.on_dispatch) {
		current->syscall_dispatch.on_dispatch = false;
		return;
	}
	audit_syscall_exit(regs);
#ifdef CONFIG_HAVE_SYSCALL_TRACEPOINTS
	if (unlikely(test_syscall_work(SYSCALL_TRACEPOINT)))
		trace_sys_exit(regs, syscall_get_return_value(current, regs));
#endif
	if (test_thread_flag(TIF_SYSCALL_TRACE))
		ptrace_report_syscall_exit(regs, 0);
}

/* Per-stage recorder knob (lkl_cpu_prof_configure bit 3). */
static bool sclat_on;

void lkl_sclat_enable(int on)
{
	WRITE_ONCE(sclat_on, !!on);
}

/* Keep one bounded heavy-hitter table, even when issuers migrate. */
static struct lkl_futex_acct futex_acct = { .version = 1 };
#ifdef CONFIG_LKL_SMP
static DEFINE_RAW_SPINLOCK(futex_acct_lock);
#endif
static bool futex_acct_on;

void lkl_futex_acct_enable(int on)
{
	WRITE_ONCE(futex_acct_on, !!on);
}

int lkl_futex_acct_snapshot(struct lkl_futex_acct *out)
{
	const u64 *src = (const u64 *)&futex_acct;
	u64 *dst = (u64 *)out;
	size_t i;

	BUILD_BUG_ON(sizeof(*out) % sizeof(u64));
	if (!out)
		return -EINVAL;
	for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
	return 0;
}

/* nr -> group (0..4), or -1 when it is no futex call; *op is the futex op word (FUTEX_PRIVATE_FLAG in bit 7) */
static int lkl_futex_group(unsigned long nr, const struct pt_regs *regs, unsigned long *op)
{
	*op = 0;
	switch (nr) {
	case 202:				/* futex(uaddr, op, ...) */
		*op = regs->si;
		switch (regs->si & 0x7f) {
		case 1: case 5: case 10:	/* WAKE, WAKE_OP, WAKE_BITSET */
			return 0;
		case 0: case 9:			/* WAIT, WAIT_BITSET */
			return 1;
		case 3: case 4:			/* REQUEUE, CMP_REQUEUE */
			return 2;
		case 6: case 7: case 8: case 11: case 12: case 13:
			return 3;
		default:
			return 4;
		}
	case 454:				/* futex_wake */
		return 0;
	case 455: case 449:			/* futex_wait, futex_waitv */
		return 1;
	case 456:				/* futex_requeue */
		return 2;
	}
	return -1;
}

static unsigned lkl_futex_class(int group, long r)
{
	switch (group) {
	case 0:
		return r < 0 ? 2 : r == 0 ? 0 : 1;
	case 1:
		if (r == 0)
			return 0;
		if (r == -EAGAIN)
			return 1;
		if (r == -ETIMEDOUT)
			return 2;
		if (r == -EINTR || r == -ERESTARTSYS || r == -ERESTARTNOINTR || r == -ERESTARTNOHAND || r == -ERESTART_RESTARTBLOCK)
			return 3;
		return 4;
	case 2:
		return r >= 0 ? 0 : r == -EAGAIN ? 1 : 2;
	case 3:
		return r >= 0 ? 0 : r == -EAGAIN ? 1 : r == -ETIMEDOUT ? 2 : 3;
	}
	return r >= 0 ? 0 : 1;
}

static void lkl_futex_note(int group, unsigned long op, long r, u64 cycles)
{
	struct lkl_futex_acct *a = &futex_acct;
	struct lkl_futex_issuer *w = NULL;
	unsigned c = lkl_futex_class(group, r);
	const bool nb = group == 0 || (group == 1 && c == 1);
	unsigned i;
	const char *comm = current->comm;
#ifdef CONFIG_LKL_SMP
	unsigned long flags;
	char name[TASK_COMM_LEN];

	get_task_comm(name, current);
	comm = name;

	raw_spin_lock_irqsave(&futex_acct_lock, flags);
#endif

	a->n[group][c]++;
	a->cycles[group][c] += cycles;
	if (cycles > a->max[group][c])
		a->max[group][c] = cycles;
	if (op & 128)
		a->priv++;
	else
		a->shared++;
	for (i = 0; i < LKL_FUTEX_ISSUERS; i++) {
		if (a->who[i].comm[0] == '\0') {
			memcpy(a->who[i].comm, comm, sizeof(a->who[i].comm));
			w = &a->who[i];
			break;
		}
		if (!strncmp(a->who[i].comm, comm, sizeof(a->who[i].comm))) {
			w = &a->who[i];
			break;
		}
	}
	if (!w) {
		/* table full (the boot-time short-lived processes fill it): Space-Saving, the entry with the fewest calls is taken over by the newcomer (calls = min + 1: an upper bound),
		 * so the heavy hitters of the whole run stay and the counters of a taken-over entry restart */
		struct lkl_futex_issuer *m = &a->who[0];

		for (i = 1; i < LKL_FUTEX_ISSUERS; i++)
			if (a->who[i].calls < m->calls)
				m = &a->who[i];
		a->who_over++;
		memcpy(m->comm, comm, sizeof(m->comm));
		m->wake0 = m->wait_calls = m->wait_eagain = m->cycles = m->nb_calls = m->nb_cycles = 0;
		w = m;
	}
	w->calls++;
	w->cycles += cycles;
	if (group == 0 && c == 0)
		w->wake0++;
	if (group == 1) {
		w->wait_calls++;
		if (c == 1)
			w->wait_eagain++;
	}
	if (nb) {
		w->nb_calls++;
		w->nb_cycles += cycles;
	}
#ifdef CONFIG_LKL_SMP
	raw_spin_unlock_irqrestore(&futex_acct_lock, flags);
#endif
}

#ifdef LKL_FUTEX_WORD_PROBE
/* KCFLAGS=-DLKL_FUTEX_WORD_PROBE=1, then echo 1 > /proc/lkl_futex_word_probe.
 * Disabled by default; retain the latest 128 samples across an entire load.
 * A later backing read that differs is a lead, not by itself proof of a stale
 * page or missed wakeup. */
#define FUTEX_WORD_SAMPLES 128
#define FUTEX_WORD_PERIOD 8192
static bool futex_word_probe_on;
static atomic64_t futex_word_calls = ATOMIC64_INIT(0);
/* Distinguish an EAGAIN storm in legacy futex(202) from futex_waitv(449). */
static atomic64_t futex_word_nr_calls[3] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0),
};
static atomic64_t futex_word_nr_eagain[3] = {
	ATOMIC64_INIT(0), ATOMIC64_INIT(0), ATOMIC64_INIT(0),
};
static atomic_t futex_word_inflight = ATOMIC_INIT(0);
static atomic_t futex_word_sample_count = ATOMIC_INIT(0);
static DEFINE_SPINLOCK(futex_word_sample_lock);
static struct futex_word_sample {
	u64 time_ns, duration_cycles, waits, eagain;
	unsigned long address, pfn;
	u32 expected, observed, later, flags, nr;
	int pid, tid, index, reread_error, sequence;
	char comm[TASK_COMM_LEN];
	u32 ready;
} futex_word_samples[FUTEX_WORD_SAMPLES];

static void futex_word_record(const struct pt_regs *regs, unsigned long nr,
			      u64 duration)
{
	struct futex_word_sample sample = { };
	struct futex_waitv v;
	unsigned long address = current->thread.futex_probe_addr;
	unsigned long flags, pfn = 0;
	u32 later = 0;
	int i = 0, sequence;

	if (!current->thread.futex_probe_seen)
		return;
	if (nr == 449) {
		if (regs->si > FUTEX_WAITV_MAX)
			return;
		for (i = 0; i < regs->si; i++) {
			if (copy_from_user(&v, (struct futex_waitv __user *)regs->di + i,
					   sizeof(v)))
				return;
			if (v.uaddr == address)
				break;
		}
		if (i == regs->si)
			return;
	} else {
		if (address != regs->di)
			return;
		v.val = nr == 202 ? regs->dx : regs->si;
		v.flags = nr == 202 ? regs->si : regs->r10;
	}
	sample.reread_error = lkl_ext_user_probe_word(address, &later, &pfn);
	sample.time_ns = ktime_get_ns();
	sample.duration_cycles = duration;
	sample.waits = current->thread.futex_probe_waits;
	sample.eagain = current->thread.futex_probe_eagain;
	sample.address = address;
	sample.pfn = pfn;
	sample.expected = (u32)v.val;
	sample.nr = nr;
	sample.observed = current->thread.futex_probe_word;
	sample.later = later;
	sample.flags = v.flags;
	sample.pid = task_tgid_nr(current);
	sample.tid = task_pid_nr(current);
	sample.index = i;
	memcpy(sample.comm, current->comm, sizeof(sample.comm));
	sample.ready = 1;
	spin_lock_irqsave(&futex_word_sample_lock, flags);
	sequence = atomic_inc_return(&futex_word_sample_count) - 1;
	sample.sequence = sequence;
	futex_word_samples[sequence % FUTEX_WORD_SAMPLES] = sample;
	spin_unlock_irqrestore(&futex_word_sample_lock, flags);
}

static int futex_word_show(struct seq_file *m, void *unused)
{
	unsigned long flags;
	int i, total, n;

	total = atomic_read(&futex_word_sample_count);
	n = min(total, FUTEX_WORD_SAMPLES);
	seq_printf(m, "on=%d calls=%lld samples=%d total=%d period=%u duration=tsc_cycles "
		   "futex202=%lld/%lld waitv449=%lld/%lld wait455=%lld/%lld (calls/eagain)\n",
		   READ_ONCE(futex_word_probe_on),
		   (long long)atomic64_read(&futex_word_calls), n, total,
		   FUTEX_WORD_PERIOD,
		   (long long)atomic64_read(&futex_word_nr_calls[0]),
		   (long long)atomic64_read(&futex_word_nr_eagain[0]),
		   (long long)atomic64_read(&futex_word_nr_calls[1]),
		   (long long)atomic64_read(&futex_word_nr_eagain[1]),
		   (long long)atomic64_read(&futex_word_nr_calls[2]),
		   (long long)atomic64_read(&futex_word_nr_eagain[2]));
	for (i = total - n; i < total; i++) {
		struct futex_word_sample sample;

		spin_lock_irqsave(&futex_word_sample_lock, flags);
		sample = futex_word_samples[i % FUTEX_WORD_SAMPLES];
		spin_unlock_irqrestore(&futex_word_sample_lock, flags);
		if (!sample.ready || sample.sequence != i)
			continue;
		seq_printf(m, "pid=%d tid=%d comm=%.16s nr=%u index=%d addr=%lx flags=%x expected=%08x observed=%08x later=%08x pfn=%lx later_error=%d waits=%llu eagain=%llu t_ns=%llu cycles=%llu sequence=%d\n",
			   sample.pid, sample.tid, sample.comm, sample.nr,
			   sample.index, sample.address, sample.flags,
			   sample.expected, sample.observed, sample.later,
			   sample.pfn, sample.reread_error, sample.waits,
			   sample.eagain, sample.time_ns, sample.duration_cycles,
			   sample.sequence);
	}
	return 0;
}

static int futex_word_open(struct inode *inode, struct file *file)
{
	return single_open(file, futex_word_show, NULL);
}

static ssize_t futex_word_write(struct file *file, const char __user *buffer,
				size_t count, loff_t *pos)
{
	char cmd;
	unsigned long flags;
	int i;

	if (count != 1 && count != 2)
		return -EINVAL;
	if (get_user(cmd, buffer))
		return -EFAULT;
	if (cmd == '0') {
		WRITE_ONCE(futex_word_probe_on, false);
		return count;
	}
	if (cmd != '1')
		return -EINVAL;
	WRITE_ONCE(futex_word_probe_on, false);
	if (atomic_read(&futex_word_inflight))
		return -EBUSY;
	atomic64_set(&futex_word_calls, 0);
	for (i = 0; i < ARRAY_SIZE(futex_word_nr_calls); i++) {
		atomic64_set(&futex_word_nr_calls[i], 0);
		atomic64_set(&futex_word_nr_eagain[i], 0);
	}
	spin_lock_irqsave(&futex_word_sample_lock, flags);
	atomic_set(&futex_word_sample_count, 0);
	memset(futex_word_samples, 0, sizeof(futex_word_samples));
	spin_unlock_irqrestore(&futex_word_sample_lock, flags);
	WRITE_ONCE(futex_word_probe_on, true);
	return count;
}

static const struct proc_ops futex_word_ops = {
	.proc_open = futex_word_open,
	.proc_read = seq_read,
	.proc_write = futex_word_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init futex_word_init(void)
{
	proc_create("lkl_futex_word_probe", 0600, NULL, &futex_word_ops);
	return 0;
}
device_initcall(futex_word_init);
#endif

static long lkl_ext_invoke(struct pt_regs *regs, unsigned long nr)
{
	lkl_x64_syscall_fn handler;
	unsigned long op;
	int group;
	u64 t0;
	long r;

#ifdef CONFIG_COMPAT
	if (current->thread.ia32_syscall)
		return lkl_ia32_invoke(regs, nr);
#endif
	if (nr >= ARRAY_SIZE(sys_call_table))
		return -ENOSYS;
	handler = sys_call_table[nr];
#ifdef LKL_FUTEX_WORD_PROBE
	if (unlikely((nr == 449 || nr == 455 ||
		      (nr == 202 && lkl_futex_group(nr, regs, &op) == 1)) &&
		     READ_ONCE(futex_word_probe_on))) {
		bool sample = !(atomic64_inc_return(&futex_word_calls) %
				 FUTEX_WORD_PERIOD);
		bool acct = READ_ONCE(futex_acct_on);
		int bucket = nr == 202 ? 0 : nr == 449 ? 1 : 2;
		u64 duration;

		atomic64_inc(&futex_word_nr_calls[bucket]);
		current->thread.futex_probe_waits++;
		if (sample)
			atomic_inc(&futex_word_inflight);
		current->thread.futex_probe_active = sample;
		current->thread.futex_probe_seen = false;
		t0 = acct || sample ? lkl_cpu_acct_tsc() : 0;
		r = handler(regs->di, regs->si, regs->dx, regs->r10,
			    regs->r8, regs->r9);
		duration = acct || sample ? lkl_cpu_acct_tsc() - t0 : 0;
		current->thread.futex_probe_active = false;
		if (r == -EAGAIN) {
			current->thread.futex_probe_eagain++;
			atomic64_inc(&futex_word_nr_eagain[bucket]);
		}
		if (acct)
			lkl_futex_note(1, nr == 202 ? regs->si : 0, r, duration);
		if (sample) {
			if (r == -EAGAIN)
				futex_word_record(regs, nr, duration);
			atomic_dec(&futex_word_inflight);
		}
		return r;
	}
#endif
	if (unlikely(READ_ONCE(futex_acct_on)) && (group = lkl_futex_group(nr, regs, &op)) >= 0) {
		t0 = lkl_cpu_acct_tsc();
		r = handler(regs->di, regs->si, regs->dx, regs->r10, regs->r8, regs->r9);
		lkl_futex_note(group, op, r, lkl_cpu_acct_tsc() - t0);
		return r;
	}
	r = handler(regs->di, regs->si, regs->dx, regs->r10, regs->r8,
		    regs->r9);
	if (nr == 17 && READ_ONCE(lkl_wine_patch)) {	/* pread64: asm/wine_post.h */
		current->thread.wine_read_pos = regs->r10;
		current->thread.wine_read_len = r > 0 ? r : 0;
	}
	return r;
}

/*
 * Identity fast path publisher (external_handles.inc, ident_gate.h): the seven answers of the CURRENT task, from the real syscall
 * handlers so the fast path can never disagree with the ordinary one in conversion (pid namespace, munged ids).  False = do not
 * publish (a handler failed or returned something a zero-extended u32 would not reproduce).
 */
bool lkl_ext_ident_compute(u32 *v)
{
	int i;

	for (i = 0; i < LKL_IDENT_N; i++) {
		unsigned int nr = lkl_ident_nr(i);
		long r;

		if (nr >= ARRAY_SIZE(sys_call_table))
			return false;
		r = sys_call_table[nr](0, 0, 0, 0, 0, 0);
		if (r < 0 || r > (long)U32_MAX)
			return false;
		v[i] = (u32)r;
	}
	return true;
}

long lkl_ext_user_shutdown_requested(void)
{
	struct lkl_ext_user_lifecycle *lifecycle = &current->thread.lifecycle;

	if (!lkl_ext_user_active() || !is_global_init(current))
		return -EPERM;
	if (current->thread.lifecycle_pending)
		return -EBUSY;

	/*
	 * A machine transition never returns to another init thread.  PID 1
	 * itself cannot call do_exit(), but its siblings must leave through the
	 * stock group-exit path before the external service releases the mm.
	 */
	if (current->signal->nr_threads > 1) {
		spin_lock_irq(&current->sighand->siglock);
		current->signal->group_exit_code = 0;
		current->signal->flags |= SIGNAL_GROUP_EXIT;
		zap_other_threads(current);
		spin_unlock_irq(&current->sighand->siglock);
	}
	current->exit_code = 0;
	*lifecycle = (struct lkl_ext_user_lifecycle) {
		.action = LKL_EXT_USER_EXIT,
		.exit_code = 0,
		.pid = task_tgid_nr(current),
		.tid = task_pid_nr(current),
	};
	current->thread.lifecycle_child_task = NULL;
	current->thread.lifecycle_pending = true;
	current->thread.lifecycle_taken = false;
	return 0;
}


long __weak lkl_ext_user_post_syscall(struct lkl_external_task *handle,
				      struct lkl_ext_user_regs *regs)
{
	return LKL_EXT_USER_RESUME;
}

long __weak lkl_ext_user_post_exit(struct lkl_external_task *handle)
{
	struct task_struct *task = lkl_ext_user_task_struct(handle);

	if (!task)
		return -EPERM;
	if (lkl_ext_user_task_exited(handle))
		return -EINVAL;
	task->thread.lifecycle = (struct lkl_ext_user_lifecycle) {
		.action = LKL_EXT_USER_EXIT,
		.flags = task->exit_code & 0x80 ?
			 LKL_EXT_USER_EXIT_CORE_DUMP : 0,
		.exit_code = (task->exit_code >> 8) & 0xff,
		.exit_signal = task->exit_code & 0x7f,
		.pid = task_tgid_nr(task),
		.tid = task_pid_nr(task),
	};
	task->thread.lifecycle_pending = true;
	return LKL_EXT_USER_EXIT;
}

int __weak lkl_ext_user_exit_to_user(struct lkl_external_task *handle,
				     struct lkl_ext_user_regs *regs)
{
	unsigned long work = read_thread_flags();

	if (work & (_TIF_SIGPENDING | _TIF_NOTIFY_SIGNAL |
		    _TIF_NOTIFY_RESUME))
		return -EOPNOTSUPP;
	if (work & _TIF_NEED_RESCHED)
		schedule();
	return 0;
}

long __weak lkl_ext_user_rt_sigreturn(struct lkl_external_task *handle,
				      struct lkl_ext_user_regs *regs)
{
	return -EOPNOTSUPP;
}

void __weak lkl_ext_user_set_sync_fault(struct lkl_external_task *handle,
					int signal, int code, u64 address,
					u32 trap_number, u32 error_code)
{
	struct task_struct *task = lkl_ext_user_task_struct(handle);

	if (!task)
		return;
	if (trap_number == 14)
		task->thread.cr2 = address;
	task->thread.fault = (struct lkl_ext_user_fault_state) {
		.signal = signal,
		.code = code,
		.address = address,
		.trap_number = trap_number,
		.error_code = error_code,
		.pending = true,
	};
}

static long lkl_ext_finish_user(struct lkl_external_task *handle,
				struct task_struct *task,
				struct lkl_ext_user_regs *regs)
{
	long action;
	int ret;

	if (irqs_disabled())
		local_irq_enable();
	if (lkl_external_task_finish_wait_cancel(handle))
		return -ECANCELED;
	lkl_ext_regs_from_pt(regs, &task->thread.regs, &task->thread);
	action = lkl_ext_user_post_syscall(handle, regs);
	if (action) {
		if (action == -EIO)
			lkl_ext_diag_record(LKL_DIAG_STAGE_POST_SYSCALL, task, task->thread.regs.ax, action);
		return action;
	}
	ret = lkl_ext_user_exit_to_user(handle, regs);
	if (ret) {
		if (ret == -EIO)
			lkl_ext_diag_record(LKL_DIAG_STAGE_EXIT_TO_USER, task, task->thread.regs.ax, ret);
		return ret;
	}
	lkl_ext_regs_to_pt(&task->thread.regs, regs);
	lkl_ext_regs_from_pt(regs, &task->thread.regs, &task->thread);
	return task->thread.lifecycle_pending ? task->thread.lifecycle.action :
		LKL_EXT_USER_RESUME;
}


static void lkl_ext_run_guarded(void)
{
	struct thread_struct *thread = &current->thread;
	struct lkl_external_task *handle = thread->ext_user_task;
	struct lkl_ext_user_regs *regs = thread->ext_user_regs;
	struct pt_regs *ptregs = &thread->regs;
	unsigned long nr;
	unsigned int acct_nr;
	long action;
#if defined(LKL_PF) && LKL_PF
	struct lkl_pf_sys_stages *pf = thread->pf_sys;
	u64 pf_export = 0;
#endif

	u64 *step = thread->ext_user_is_syscall ?
		lkl_external_task_acct_steps_slot(handle) : NULL;

	lkl_ext_regs_to_pt(ptregs, regs);
	thread->fs_base = regs->fs_base;
	thread->gs_base = regs->gs_base;
	lkl_ldt_import(current, regs);
	if (step)
		step[2] = lkl_cpu_acct_tsc();
	if (thread->ext_user_segemu) {
		/* A decoded user #GP (lkl_ext_user_segemu): complete it, or leave everything as the fault found it. */
		long r = lkl_segemu_apply(ptregs, thread->ext_user_segemu);

		thread->ext_user_segemu = NULL;
		if (r) {
			thread->ext_user_action = r;
			clear_thread_flag(TIF_EXT_USER_EXIT_JB);
			lkl_ops->jmp_buf_longjmp(&current_thread_info()->ext_user_exit_jb, 1);
			BUG();
		}
	}
	if (thread->ext_user_is_syscall) {
		thread->ia32_syscall = !!(regs->rax & LKL_NR_IA32_TAG);
		nr = thread->ia32_syscall ? (u32)regs->rax : regs->rax;
		acct_nr = nr < 512 ? (unsigned int)nr : 511U;
#if defined(LKL_PF) && LKL_PF
		if (pf && step)
			sys_pf_cycles(pf, LKL_PF_SYS_IMPORT, step[1], step[2]);
#endif
		ptregs->orig_ax = nr;
		lkl_kobs_syscall_attempt(ptregs->orig_ax);
		ptregs->ax = -ENOSYS;
		nr = lkl_ext_ptrace_seccomp_audit_enter(ptregs);
		if ((long)nr != -1) {
#if defined(LKL_PF) && LKL_PF
			bool ia32 = thread->ia32_syscall;
			u64 pf_runtime0 = U64_MAX;

			if (sys_pf_scalar_fd(nr, ia32) && lkl_pf_active() && lkl_pf_target()) {
				u64 now = sys_pf_active_stamp(lkl_cpu_acct_tsc());

				if (now) {
					u32 tid = current->pid;

					lkl_pf_fd(ia32 ? ptregs->bx : ptregs->di, now, tid);
					if (nr == (ia32 ? 255 : 233))
						lkl_pf_fd(ptregs->dx, now, tid);
				}
			}
			if (pf)
				pf_runtime0 = sys_pf_guest_runtime(current);
#endif
			if (step) {
				step[3] = lkl_cpu_acct_tsc();
				lkl_cpu_acct_stage(current, acct_nr, step[3]);
			}
#if defined(LKL_PF) && LKL_PF
			if (pf && step)
				sys_pf_cycles(pf, LKL_PF_SYS_PREBODY, step[2], step[3]);
#endif
			ptregs->ax = lkl_ext_invoke(ptregs, nr);
			if (step) {
				step[4] = lkl_cpu_acct_tsc();
				lkl_cpu_acct_stage(current,
					LKL_CPU_ACCT_KEY_EXPORT, step[4]);
			}
#if defined(LKL_PF) && LKL_PF
			if (pf) {
				pf_export = step ? step[4] : lkl_cpu_acct_tsc();
				if (step)
					sys_pf_cycles(pf, LKL_PF_SYS_HANDLER, step[3], pf_export);
				if (pf_runtime0 != U64_MAX) {
					u64 end_runtime = sys_pf_guest_runtime(current);

					if (end_runtime != U64_MAX && end_runtime >= pf_runtime0)
						lkl_pf_sys_duration(pf, LKL_PF_SYS_RUNNING,
								    end_runtime - pf_runtime0);
				}
			}
#endif
		} else {
#if defined(LKL_PF) && LKL_PF
			if (pf) {
				pf_export = lkl_cpu_acct_tsc();
				if (step)
					sys_pf_cycles(pf, LKL_PF_SYS_PREBODY, step[2], pf_export);
			}
#endif
			lkl_kobs_syscall_rejected();
		}
		lkl_ext_ptrace_audit_exit(ptregs);
	}
	action = lkl_ext_finish_user(handle, current, regs);
#if defined(LKL_PF) && LKL_PF
	if (pf_export)
		sys_pf_cycles(pf, LKL_PF_SYS_EXPORT, pf_export, lkl_cpu_acct_tsc());
#endif
	thread->ext_user_action = action;
	clear_thread_flag(TIF_EXT_USER_EXIT_JB);
	lkl_ops->jmp_buf_longjmp(&current_thread_info()->ext_user_exit_jb, 1);
	BUG();
}

#if defined(LKL_PF) && LKL_PF
static long lkl_ext_run_measured(struct lkl_external_task *handle,
				struct lkl_ext_user_regs *regs, bool syscall,
				struct lkl_pf_sys_stages *pf)
#else
static long lkl_ext_run(struct lkl_external_task *handle,
			struct lkl_ext_user_regs *regs, bool syscall)
#endif
{
	struct task_struct *task = lkl_ext_user_task_struct(handle);
	struct thread_info *ti = task_thread_info(task);
	long ret;

	task->thread.ext_user_regs = regs;
	task->thread.ext_user_is_syscall = syscall;
#if defined(LKL_PF) && LKL_PF
	task->thread.pf_sys = pf;
#endif
	set_ti_thread_flag(ti, TIF_EXT_USER_EXIT_JB);
	lkl_ops->jmp_buf_set(&ti->ext_user_exit_jb, lkl_ext_run_guarded);
#if defined(LKL_PF) && LKL_PF
	task->thread.pf_sys = NULL;
#endif
	if (READ_ONCE(task->exit_state)) {
		u64 acct_t0 = lkl_cpu_acct_tsc(), acct_t1;
#if defined(LKL_PF) && LKL_PF
		if (pf) {
			u64 *step = lkl_external_task_acct_steps_slot(handle);

			if (step && step[3] && !step[4])
				sys_pf_cycles(pf, LKL_PF_SYS_HANDLER, step[3], acct_t0);
		}
#endif

		/* Terminal scheduling transferred CPU ownership before the jump. */
		ret = lkl_cpu_get();
		if (ret < 0)
			return ret;
		/* patch 0334: wait to re-take the lease after do_exit, then
		 * the lifecycle EXIT post-processing. */
		acct_t1 = lkl_cpu_acct_tsc();
		lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_EXIT_REACQ,
				    acct_t1 - acct_t0, 0);
		ret = lkl_ext_user_post_exit(handle);
		lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_EXIT_POST,
				    lkl_cpu_acct_tsc() - acct_t1, 0);
		return ret;
	}
	return task->thread.ext_user_action;
}

#if defined(LKL_PF) && LKL_PF
static long lkl_ext_run(struct lkl_external_task *handle,
			struct lkl_ext_user_regs *regs, bool syscall)
{
	return lkl_ext_run_measured(handle, regs, syscall, NULL);
}

static long lkl_ext_user_syscall_measured(struct lkl_external_task *handle,
					 struct lkl_ext_user_regs *regs,
					 struct lkl_pf_sys_stages *pf)
#else
long lkl_ext_user_syscall(struct lkl_external_task *handle,
			  struct lkl_ext_user_regs *regs)
#endif
{
	long ret;
	u64 *step;
	struct task_struct *held_task = NULL;
	u64 held0 = 0;
	int sysprof = 0;
#if defined(LKL_PF) && LKL_PF
	struct lkl_ext_acct_stamps *pf_stamps = NULL;
#endif

	if (!handle || !regs)
		return -EINVAL;
	ret = lkl_ext_user_begin_acct(handle, LKL_CPU_ACCT_HOLD_SYSCALL);
	if (ret) {
		if (ret == -EIO)		/* the lease is NOT held: no Linux state may be touched */
			lkl_ext_diag_count(LKL_DIAG_STAGE_SYSCALL_BEGIN, regs->rax, ret);
		return ret;
	}
#if defined(LKL_PF) && LKL_PF
	if (pf) {
		pf_stamps = lkl_external_task_acct_slot(handle);
		step = lkl_external_task_acct_steps_slot(handle);
		if (step && pf_stamps) {
			sys_pf_cycles(pf, LKL_PF_SYS_WAIT, pf_stamps->enter_tsc,
				      pf_stamps->acquired_tsc);
			sys_pf_cycles(pf, LKL_PF_SYS_BIND, step[0], step[1]);
		}
	}
#endif
	if (unlikely(READ_ONCE(sclat_on))) {
		held_task = current;
		held0 = held_task->se.sum_exec_runtime;
	}
#if defined(LKL_PF) && LKL_PF
	ret = lkl_ext_run_measured(handle, regs, true, pf);
#else
	ret = lkl_ext_run(handle, regs, true);
#endif
	lkl_sigstat_syscall_exit(current, (long)(regs->orig_rax & 0xffff), (long)regs->rax);
	step = lkl_external_task_acct_steps_slot(handle);
	if (step) {
		step[5] = lkl_cpu_acct_tsc();
		lkl_cpu_acct_stage(current, LKL_CPU_ACCT_KEY_UNBIND, step[5]);
		if (unlikely(READ_ONCE(sclat_on)) && step[4])
			lkl_sclat_save(handle, step, !memcmp(current->comm, "sclat", 6));
		sysprof = lkl_sysprof_syscall_hold(handle, regs->orig_rax & 0xffff, step);	/* always-on per-syscall stage profile (asm/sysprof.h): before the commit consumes the stamps */
		lkl_cpu_acct_steps_commit(step, step[5]);
	}
	lkl_ext_user_end_acct(handle);
	if (sysprof) {
		struct lkl_ext_acct_stamps *released = lkl_external_task_acct_slot(handle);

		if (released)			/* the stages only known after the lease release go to this task's next hold */
			lkl_sysprof_syscall_released(handle, step[5], released->released_tsc, lkl_cpu_acct_tsc());
	}
#if defined(LKL_PF) && LKL_PF
	if (pf_stamps && step) {
		sys_pf_cycles(pf, LKL_PF_SYS_UNBIND, step[5], pf_stamps->released_tsc);
		sys_pf_cycles(pf, LKL_PF_SYS_RELEASE, pf_stamps->released_tsc,
			      lkl_cpu_acct_tsc());
	}
#endif
	if (unlikely(held_task)) {
		/* end_acct parked the task (update_curr): its run-time delta is what this entry itself ran Linux code, sleeps excluded */
		lkl_sclat_done(handle, held_task->se.sum_exec_runtime - held0);
	}
	if (ret == -EIO)		/* the lease is already released */
		lkl_ext_diag_count(LKL_DIAG_STAGE_SYSCALL_RESULT, regs->rax, ret);
	return ret;
}

#if defined(LKL_PF) && LKL_PF
long lkl_ext_user_syscall_pf(struct lkl_external_task *handle,
			    struct lkl_ext_user_regs *regs, struct lkl_pf_sys_stages *pf);
long lkl_ext_user_syscall_pf(struct lkl_external_task *handle,
			    struct lkl_ext_user_regs *regs, struct lkl_pf_sys_stages *pf)
{
	return lkl_ext_user_syscall_measured(handle, regs, pf);
}

long lkl_ext_user_syscall(struct lkl_external_task *handle,
			  struct lkl_ext_user_regs *regs)
{
	return lkl_ext_user_syscall_measured(handle, regs, NULL);
}
#endif

long lkl_ext_user_resume(struct lkl_external_task *handle,
			 struct lkl_ext_user_regs *regs)
{
	long ret;

	if (!handle || !regs)
		return -EINVAL;
	ret = lkl_ext_user_begin_acct(handle, LKL_CPU_ACCT_HOLD_FAULT);
	if (ret)
		return ret;
	ret = lkl_ext_run(handle, regs, false);
	lkl_ext_user_end_acct(handle);
	return ret;
}

/*
 * The resume that completes a fault entry: same lease hold classification
 * but it only moves the handle's release stamp, so the fault's enter and
 * acquired stamps still bracket the whole fault event.
 */
static long lkl_ext_user_resume_chained_mode(struct lkl_external_task *handle,
				struct lkl_ext_user_regs *regs, bool cpu_held)
{
	long ret;

	if (!handle || !regs)
		return -EINVAL;
	ret = cpu_held ? lkl_ext_user_begin_cpu_held(handle) :
		lkl_ext_user_begin(handle);
	if (ret)
		return ret;
	lkl_cpu_acct_hint(LKL_CPU_ACCT_HOLD_FAULT);
	lkl_cpu_acct_stage(current, LKL_CPU_ACCT_KEY_FAULT, lkl_cpu_acct_tsc());
	ret = lkl_ext_run(handle, regs, false);
	if (cpu_held)
		lkl_ext_user_end_cpu_held(handle);
	else
		lkl_ext_user_end_acct(handle);
	return ret;
}

/*
 * Completes a fault entry inside the lease hold that served it (the lease and the task binding are already held: no second lkl_cpu_get, no second
 * switch_to_host_task).  Callers then release with lkl_ext_user_end_{acct,cpu_held}().  (CoreSkeleton, build/fp2/faultlease.patch)
 */
long lkl_ext_user_resume_in_hold(struct lkl_external_task *handle, struct lkl_ext_user_regs *regs)
{
	if (!handle || !regs)
		return -EINVAL;
	lkl_cpu_acct_hint(LKL_CPU_ACCT_HOLD_FAULT);
	lkl_cpu_acct_stage(current, LKL_CPU_ACCT_KEY_FAULT, lkl_cpu_acct_tsc());
	return lkl_ext_run(handle, regs, false);
}

long lkl_ext_user_resume_chained(struct lkl_external_task *handle,
				 struct lkl_ext_user_regs *regs)
{
	return lkl_ext_user_resume_chained_mode(handle, regs, false);
}

/* docs/KERNEL_LKL_SEGMENT_ABI.md section 11: see struct lkl_ext_user_segemu.  The request must stay valid for the call (the caller's stack). */
long lkl_ext_user_segemu(struct lkl_external_task *handle, const struct lkl_ext_user_segemu *rq, struct lkl_ext_user_regs *regs)
{
	struct task_struct *task;
	long ret;

	if (!handle || !regs || !rq)
		return -EINVAL;
	task = lkl_ext_user_task_struct(handle);
	ret = lkl_ext_user_begin_acct(handle, LKL_CPU_ACCT_HOLD_FAULT);
	if (ret)
		return ret;
	task->thread.ext_user_segemu = rq;
	ret = lkl_ext_run(handle, regs, false);
	task->thread.ext_user_segemu = NULL;
	lkl_ext_user_end_acct(handle);
	return ret;
}

long lkl_ext_user_resume_chained_cpu_held(struct lkl_external_task *handle,
					  struct lkl_ext_user_regs *regs)
{
	return lkl_ext_user_resume_chained_mode(handle, regs, true);
}

long lkl_ext_user_fault(struct lkl_external_task *handle, int signal, int code,
			u64 address, u32 trap_number, u32 error_code,
			struct lkl_ext_user_regs *regs)
{
	int ret;

	if (!handle || !regs)
		return -EINVAL;
	ret = lkl_ext_user_begin_acct(handle, LKL_CPU_ACCT_HOLD_FAULT);
	if (ret)
		return ret;
	if (trap_number == 1 && error_code) {
		/* The thread has debug registers: the core passes the CPU's DR6 here, the exception itself has no error code. */
		bool execution;

		code = lkl_debugreg_trap(&lkl_ext_user_task_struct(handle)->thread.debugregs,
					 error_code, &execution);
		error_code = 0;
		if (execution)
			regs->rflags |= 1UL << 16;	/* RF: past the breakpoint */
	}
	/* As lkl_ext_user_page_fault(): the fault report reads these. */
	memcpy(&lkl_ext_user_task_struct(handle)->thread.regs, regs,
	       sizeof(struct pt_regs));
	lkl_ext_user_set_sync_fault(handle, signal, code, address, trap_number,
				    error_code);
	lkl_ext_user_end_acct(handle);
	return lkl_ext_user_resume_chained(handle, regs);
}

/*
 * A stop is one bound-task CPU lease.  In particular the projection flush
 * must precede returning registers to the native runner.
 */
long lkl_ext_user_stop_cpu_held_mode(struct lkl_external_task *handle,
		       struct lkl_ext_user_regs *regs,
		       const struct lkl_ext_user_stop_fault *fault,
		       const struct lkl_ext_user_xstate *xstate_in,
		       struct lkl_ext_user_xstate *xstate_out,
		       struct lkl_ext_user_signal_events *signals, bool syscall)
{
	struct task_struct *task;
	u64 *step;
	long action;
	int ret;

	/* Kernel endpoints exchange FPU state only at its semantic users. */
	(void)xstate_in;
	(void)xstate_out;
	if (!handle || !regs || !signals)
		return -EINVAL;
	ret = lkl_ext_user_begin_cpu_held(handle);
	if (ret)
		return ret;
	task = lkl_ext_user_task_struct(handle);
	step = fault ? NULL : lkl_external_task_acct_steps_slot(handle);
	lkl_ext_acct_step_begin(step, lkl_cpu_acct_tsc());
	if (fault)
		lkl_cpu_acct_stage(task, LKL_CPU_ACCT_KEY_FAULT,
				   lkl_cpu_acct_tsc());
	if (fault) {
		/* Synchronous fault reporting observes the stopped register image. */
		memcpy(&task->thread.regs, regs, sizeof(struct pt_regs));
		lkl_ext_user_set_sync_fault(handle, fault->signal, fault->code,
					    fault->address, fault->trap_number,
					    fault->error_code);
	}
	action = lkl_ext_run(handle, regs, syscall && !fault);
	/* A deferred flush must not rerun this stop: traps may already have
	 * delivered a signal or produced a lifecycle action. */
	signals->deferred_action = action;
	if (task->mm && lkl_ext_user_mm_managed(task->mm)) {
		/* A fault must drop its native worker lease before waiting for
		 * another mm flusher or for the native projection barrier. */
		ret = lkl_ext_user_flush_mm(task->mm, false);
		if (ret && action >= 0)
			action = ret;
	}
	signals->deliveries = task->thread.ext_user_signal_deliveries;
	signals->returns = task->thread.ext_user_signal_returns;
	task->thread.ext_user_signal_deliveries = 0;
	task->thread.ext_user_signal_returns = 0;
	lkl_ext_user_end_cpu_held(handle);
	if (step) {
		step[5] = lkl_cpu_acct_tsc();
		lkl_cpu_acct_stage(task, LKL_CPU_ACCT_KEY_UNBIND, step[5]);
	}
	return action;
}

long lkl_ext_user_stop_cpu_held(struct lkl_external_task *handle,
		       struct lkl_ext_user_regs *regs,
		       const struct lkl_ext_user_stop_fault *fault,
		       const struct lkl_ext_user_xstate *xstate_in,
		       struct lkl_ext_user_xstate *xstate_out,
		       struct lkl_ext_user_signal_events *signals)
{
	return lkl_ext_user_stop_cpu_held_mode(handle, regs, fault, xstate_in,
					     xstate_out, signals, true);
}

long lkl_ext_user_stop(struct lkl_external_task *handle,
		       struct lkl_ext_user_regs *regs,
		       const struct lkl_ext_user_stop_fault *fault,
		       const struct lkl_ext_user_xstate *xstate_in,
		       struct lkl_ext_user_xstate *xstate_out,
		       struct lkl_ext_user_signal_events *signals)
{
	struct lkl_ext_acct_stamps *stamps;
	u64 enter, acquired;
	long action;
	int ret;

	if (!handle || !regs || !signals)
		return -EINVAL;
	enter = lkl_cpu_acct_tsc();
	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;
	lkl_cpu_acct_hint(fault ? LKL_CPU_ACCT_HOLD_FAULT :
			  LKL_CPU_ACCT_HOLD_SYSCALL);
	acquired = lkl_cpu_acct_acquired_tsc();
	if (!fault && lkl_cpu_acct_route_nr(regs->rax))
		lkl_cpu_acct_ph_add_aux(LKL_CPU_ACCT_PH_RT_LEASE_WAIT,
					acquired - enter, 0, regs->rax);
	action = lkl_ext_user_stop_cpu_held(handle, regs, fault, xstate_in,
					xstate_out, signals);
	stamps = lkl_external_task_acct_slot(handle);
	if (stamps) {
		stamps->enter_tsc = enter;
		stamps->acquired_tsc = acquired;
		stamps->released_tsc = lkl_cpu_acct_tsc();
		if (!fault)
			lkl_cpu_acct_steps_commit(
				lkl_external_task_acct_steps_slot(handle),
				stamps->released_tsc);
	}
	lkl_cpu_put();
	return action;
}

