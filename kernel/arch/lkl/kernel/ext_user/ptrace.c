// SPDX-License-Identifier: GPL-2.0
/*
 * ptrace for external x86-64 user tasks.
 *
 * Linux owns the task.  While a tracee is stopped (syscall entry/exit, signal
 * delivery, PTRACE_EVENT_*), it sleeps in TASK_TRACED inside the ext_user
 * call that is running it, and its guest register image is task->thread.regs.
 * User-space runners copy XSAVE at entry/exit; kernel endpoints fetch and
 * update the stopped target's actual FPU image only for FP/XSAVE regsets.
 */
#include <linux/elf.h>
#include <linux/errno.h>
#include <linux/ptrace.h>
#include <linux/regset.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <asm/ext_user.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/thread_info.h>
#include <asm/user.h>

#include "ldt.h"
#include "xstate.h"
#define LKL_PT_FLAGS_USER_MASK \
	(0x00000001UL | 0x00000004UL | 0x00000010UL | 0x00000040UL | \
	 0x00000080UL | 0x00000100UL | 0x00000400UL | 0x00000800UL | \
	 0x00004000UL | 0x00040000UL | 0x00200000UL)	/* CF PF AF ZF SF TF DF OF NT AC ID (x86 FLAG_MASK without RF) */
#define LKL_PT_FLAGS_FIXED	0x00000202UL	/* reserved bit 1 and IF */
#define LKL_PT_FLAGS_TF		0x00000100UL

#define LKL_PT_ARCH_SET_GS	0x1001
#define LKL_PT_ARCH_SET_FS	0x1002
#define LKL_PT_ARCH_GET_FS	0x1003
#define LKL_PT_ARCH_GET_GS	0x1004

#define LKL_XSAVE_LEGACY_BYTES	512
#define LKL_XSAVE_HEADER_BYTES	64

enum lkl_regset {
	LKL_REGSET_GENERAL,
	LKL_REGSET_FP,
	LKL_REGSET_XSTATE,
};

/* Linux's x86-64 user selectors: __USER_CS and __USER_DS (= the 64-bit ss).  The register image holds the native (FreeBSD) ones, 0x43 / 0x3b; a debugger must see and write Linux's
 * (gdb takes cs == 0x33 for "64-bit inferior", orig: i386 otherwise). */
#define LKL_LINUX_USER_CS	0x33
#define LKL_LINUX_USER_DS	0x2b

static u64 lkl_pt_native_cs64(const struct task_struct *task)
{
	return task->thread.cs64 ? task->thread.cs64 : LKL_LINUX_USER_CS;
}

static u64 lkl_pt_native_ss64(const struct task_struct *task)
{
	return task->thread.ss64 ? task->thread.ss64 : LKL_LINUX_USER_DS;
}

static bool lkl_pt_canonical(unsigned long address)
{
	return (unsigned long)((long)(address << 16) >> 16) == address;
}

static void lkl_pt_get_user_regs(struct task_struct *task,
				 struct user_regs_struct *out)
{
	const struct pt_regs *regs = task_pt_regs(task);

	memset(out, 0, sizeof(*out));
	memcpy(out, regs, sizeof(*regs));
	if (test_tsk_thread_flag(task, TIF_FORCED_TF))
		out->flags &= ~LKL_PT_FLAGS_TF;		/* the debugger's own TF is not part of the tracee's flags (x86 get_flags) */
	out->cs = lkl_cs_to_linux(out->cs);	/* the cs32 alias is Linux's 0x23 to a debugger */
	if (out->cs == lkl_pt_native_cs64(task))
		out->cs = LKL_LINUX_USER_CS;
	if (out->ss == lkl_pt_native_ss64(task))
		out->ss = LKL_LINUX_USER_DS;
	out->fs_base = task->thread.fs_base;
	out->gs_base = task->thread.gs_base;
	out->fs = task->thread.fs_sel;
	out->gs = task->thread.gs_sel;
}

/*
 * cs/ss/fs/gs are the real selectors of the register image (the native 64-bit ones, or LDT selectors of compat-mode code): a write is accepted only if it
 * names the task's 64-bit selector or an LDT descriptor usable for that register, so a debugger cannot hand the native side a selector that was not
 * validated (-EIO).  ds/es have no storage; writes are accepted and ignored, as for any 64-bit task.
 */
static int lkl_pt_set_user_regs(struct task_struct *task,
				const struct user_regs_struct *in)
{
	struct pt_regs *regs = task_pt_regs(task);
	struct pt_regs updated = *regs;

	u64 base, fs_base = in->fs_base, gs_base = in->gs_base;
	u64 cs = in->cs, ss = in->ss;

	if (cs == LKL_LINUX_USER_CS)
		cs = lkl_pt_native_cs64(task);
	if (ss == LKL_LINUX_USER_DS)
		ss = lkl_pt_native_ss64(task);

	if (!lkl_pt_canonical(in->ip) || !lkl_pt_canonical(in->fs_base) ||
	    !lkl_pt_canonical(in->gs_base))
		return -EIO;
	if (lkl_cs_from_linux(task, &cs) || lkl_ldt_sel_check(task, cs, LKL_SEG_CS, &base) || lkl_ldt_sel_check(task, ss, LKL_SEG_SS, &base))
		return -EIO;
	if (lkl_ldt_sel_check(task, in->fs, LKL_SEG_DATA, &base))
		return -EIO;
	if (in->fs)
		fs_base = base;		/* the base of a selector is its descriptor's */
	if (lkl_ldt_sel_check(task, in->gs, LKL_SEG_DATA, &base))
		return -EIO;
	if (in->gs)
		gs_base = base;
	memcpy(&updated, in, offsetof(struct pt_regs, cs));
	updated.cs = cs;
	updated.ss = ss;
	updated.ip = in->ip;
	updated.sp = in->sp;
	{
		unsigned long flags = in->flags;

		/* x86 set_flags: a TF written by the debugger becomes the tracee's own; while the debugger single-steps, TF stays set whatever the write says */
		if (flags & LKL_PT_FLAGS_TF)
			clear_tsk_thread_flag(task, TIF_FORCED_TF);
		else if (test_tsk_thread_flag(task, TIF_FORCED_TF))
			flags |= LKL_PT_FLAGS_TF;
		updated.flags = (regs->flags & ~LKL_PT_FLAGS_USER_MASK) |
			(flags & LKL_PT_FLAGS_USER_MASK) | LKL_PT_FLAGS_FIXED;
	}
	*regs = updated;
	task->thread.fs_base = fs_base;
	task->thread.gs_base = gs_base;
	task->thread.fs_sel = in->fs;
	task->thread.gs_sel = in->gs;
	return 0;
}

static int lkl_genregs_get(struct task_struct *target,
			   const struct user_regset *regset,
			   struct membuf to)
{
	struct user_regs_struct regs;

	lkl_pt_get_user_regs(target, &regs);
	return membuf_write(&to, &regs, sizeof(regs));
}

static int lkl_genregs_set(struct task_struct *target,
			   const struct user_regset *regset,
			   unsigned int pos, unsigned int count,
			   const void *kbuf, const void __user *ubuf)
{
	struct user_regs_struct regs;
	int ret;

	lkl_pt_get_user_regs(target, &regs);
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &regs, 0, -1);
	if (ret)
		return ret;
	return lkl_pt_set_user_regs(target, &regs);
}

/*
 * The XSAVE image is the native runner's last saved state; components in
 * their init state may leave the legacy region stale, so report them as the
 * architectural init values (FCW 0x37f, zero registers, MXCSR 0x1f80).
 */
static void lkl_fxsave_normalize(const struct lkl_ext_user_xstate *xstate,
				 unsigned char *legacy)
{
	u64 xstate_bv = ~0ULL;

	if (xstate->size >= LKL_XSAVE_LEGACY_BYTES + LKL_XSAVE_HEADER_BYTES)
		memcpy(&xstate_bv, &xstate->data[LKL_XSAVE_LEGACY_BYTES],
		       sizeof(xstate_bv));
	memcpy(legacy, xstate->data, LKL_XSAVE_LEGACY_BYTES);
	if (!(xstate_bv & 1)) {
		memset(legacy, 0, 160);
		legacy[0] = 0x7f;
		legacy[1] = 0x03;
	}
	if (!(xstate_bv & 2)) {
		memset(legacy + 160, 0, 256);
		if (!(xstate_bv & 4)) {
			legacy[24] = 0x80;
			legacy[25] = 0x1f;
			legacy[26] = 0;
			legacy[27] = 0;
		}
	}
}

static int lkl_fpregs_get(struct task_struct *target,
			  const struct user_regset *regset,
			  struct membuf to)
{
	const struct lkl_ext_user_xstate *xstate = target->thread.xstate;
	unsigned char legacy[LKL_XSAVE_LEGACY_BYTES];

	int ret = lkl_ext_user_pull_xstate(target);

	if (ret)
		return ret;
	if (xstate->size < LKL_XSAVE_LEGACY_BYTES)
		return membuf_zero(&to, sizeof(legacy));
	lkl_fxsave_normalize(xstate, legacy);
	return membuf_write(&to, legacy, sizeof(legacy));
}

static int lkl_fpregs_set(struct task_struct *target,
			  const struct user_regset *regset,
			  unsigned int pos, unsigned int count,
			  const void *kbuf, const void __user *ubuf)
{
	struct lkl_ext_user_xstate *xstate = target->thread.xstate;
	unsigned char legacy[LKL_XSAVE_LEGACY_BYTES];
	u64 xstate_bv;
	int ret;

	ret = lkl_ext_user_pull_xstate(target);
	if (ret)
		return ret;
	if (xstate->size < LKL_XSAVE_LEGACY_BYTES)
		return -ENODEV;
	lkl_fxsave_normalize(xstate, legacy);
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, legacy, 0, -1);
	if (ret)
		return ret;
	/* A reserved MXCSR bit would fault XRSTOR in the runner. */
	{
		u32 mxcsr, mask;

		memcpy(&mxcsr, &legacy[24], sizeof(mxcsr));
		/* MXCSR_MASK is hardware capability, never writable by ptrace. */
		memcpy(&mask, &xstate->data[28], sizeof(mask));
		memcpy(&legacy[28], &mask, sizeof(mask));
		if (!mask)
			mask = 0xffbf;
		if (mxcsr & ~mask)
			return -EINVAL;
	}
	memcpy(xstate->data, legacy, sizeof(legacy));
	if (xstate->size == LKL_XSAVE_LEGACY_BYTES)
		return lkl_ext_user_push_xstate(target);
	memcpy(&xstate_bv, &xstate->data[LKL_XSAVE_LEGACY_BYTES],
	       sizeof(xstate_bv));
	xstate_bv |= 3;
	memcpy(&xstate->data[LKL_XSAVE_LEGACY_BYTES], &xstate_bv,
	       sizeof(xstate_bv));
	return lkl_ext_user_push_xstate(target);
}

static int lkl_xstate_get(struct task_struct *target,
			  const struct user_regset *regset,
			  struct membuf to)
{
	const struct lkl_ext_user_xstate *xstate = target->thread.xstate;

	int ret = lkl_ext_user_pull_xstate(target);

	if (ret)
		return ret;
	if (xstate->size == 0)
		return -ENODEV;
	if (xstate->size >= LKL_XSAVE_LEGACY_BYTES) {
		/* Linux's NT_X86_XSTATE view: bytes 464..471 of the image (the FXSAVE area's sw_reserved) hold XCR0, the user feature mask (USER_XSTATE_XCR0_WORD), and the
		 * rest of the 48-byte area is zero; gdb takes the register layout (AVX, AVX-512, ...) from it.  The hardware image leaves them zero. */
		u64 xcr0 = xstate->xfeatures;

		membuf_write(&to, xstate->data, 464);
		membuf_write(&to, &xcr0, sizeof(xcr0));
		membuf_zero(&to, 40);
		return membuf_write(&to, xstate->data + 512, xstate->size - 512);
	}
	return membuf_write(&to, xstate->data, xstate->size);
}

/* The eager runner API preserves its saved header. Kernel endpoints accept
 * a validated standard-format header and restore it into the target. */
static int lkl_xstate_set(struct task_struct *target,
			  const struct user_regset *regset,
			  unsigned int pos, unsigned int count,
			  const void *kbuf, const void __user *ubuf)
{
	struct lkl_ext_user_xstate *xstate = target->thread.xstate;
	unsigned char *image;
	int ret;

	ret = lkl_ext_user_pull_xstate(target);
	if (ret)
		return ret;
	if (xstate->size < LKL_XSAVE_LEGACY_BYTES + LKL_XSAVE_HEADER_BYTES)
		return -ENODEV;
	if (pos != 0 || count != xstate->size)
		return -EINVAL;
	image = kvmemdup(xstate->data, xstate->size, GFP_KERNEL);
	if (!image)
		return -ENOMEM;
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, image, 0, -1);
	if (!ret) {
		u64 xstate_bv, xcomp_bv;
		u32 mxcsr, mask;

		memcpy(&xstate_bv, image + LKL_XSAVE_LEGACY_BYTES,
		       sizeof(xstate_bv));
		memcpy(&xcomp_bv, image + LKL_XSAVE_LEGACY_BYTES + 8,
		       sizeof(xcomp_bv));
		memcpy(&mxcsr, image + 24, sizeof(mxcsr));
		memcpy(&mask, xstate->data + 28, sizeof(mask));
		if (!mask)
			mask = 0xffbf;
		if (xcomp_bv || (xstate_bv & ~xstate->xfeatures) ||
		    memchr_inv(image + LKL_XSAVE_LEGACY_BYTES + 16, 0, 48) ||
		    (mxcsr & ~mask)) {
			ret = -EINVAL;
		} else {
			memcpy(image + 28, &mask, sizeof(mask));
			memcpy(xstate->data, image, xstate->size);
			ret = lkl_ext_user_push_xstate(target);
		}
	}
	kvfree(image);
	return ret;
}

static struct user_regset lkl_regsets[] __ro_after_init = {
	[LKL_REGSET_GENERAL] = {
		.core_note_type = NT_PRSTATUS,
		.n = sizeof(struct user_regs_struct) / sizeof(long),
		.size = sizeof(long),
		.align = sizeof(long),
		.regset_get = lkl_genregs_get,
		.set = lkl_genregs_set,
	},
	[LKL_REGSET_FP] = {
		.core_note_type = NT_PRFPREG,
		.n = sizeof(struct user_i387_struct) / sizeof(long),
		.size = sizeof(long),
		.align = sizeof(long),
		.regset_get = lkl_fpregs_get,
		.set = lkl_fpregs_set,
	},
	[LKL_REGSET_XSTATE] = {
		.core_note_type = NT_X86_XSTATE,
		.size = 1,
		.align = 64,
		.regset_get = lkl_xstate_get,
		.set = lkl_xstate_set,
	},
};

static const struct user_regset_view lkl_user_view = {
	.name = "x86_64",
	.regsets = lkl_regsets,
	.n = ARRAY_SIZE(lkl_regsets),
	.e_machine = EM_X86_64,
};

#ifdef CONFIG_COMPAT
#include "ia32_ptrace.inc"
#endif

/* fork_init(): the XSTATE regset is as large as this CPU's image (Linux update_regset_xstate_info()), so the length PTRACE_GETREGSET reports is one PTRACE_SETREGSET takes. */
void __init lkl_ptrace_set_xstate_size(unsigned int size)
{
	lkl_regsets[LKL_REGSET_XSTATE].n = size;
#ifdef CONFIG_COMPAT
	lkl_regsets32[LKL_REGSET_XSTATE].n = size;
#endif
}

const struct user_regset_view *task_user_regset_view(struct task_struct *task)
{
#ifdef CONFIG_COMPAT
	if (task->thread.ia32_process)
		return &lkl_user_view32;
#endif
	return &lkl_user_view;
}

/*
 * PTRACE_SINGLESTEP: TF in the register image the native thread resumes with (core/vec/vec_regs.c passes TF through LKL_VEC_RFLAGS_USER); the hardware
 * #DB after one instruction reaches the core as FreeBSD SIGTRAP/T_TRCTRAP, which lkl_sv_sendsig forwards as a hardware fault (Linux SIGTRAP, TRAP_TRACE, the
 * RIP after the instruction), so the tracer sees the same stop as on x86 Linux.  A stepped syscall instruction is reported by FreeBSD's syscall-return
 * path (amd64_syscall: PSL_T at entry -> trapsignal SIGTRAP) through the same route; ptrace_report_syscall_exit() is therefore NOT asked to report it a
 * second time (entry.c).  TIF_FORCED_TF remembers that TF is the debugger's (x86 enable/disable_single_step).
 */
void user_enable_single_step(struct task_struct *child)
{
	struct pt_regs *regs = task_pt_regs(child);

	if (!(regs->flags & LKL_PT_FLAGS_TF))
		set_tsk_thread_flag(child, TIF_FORCED_TF);
	regs->flags |= LKL_PT_FLAGS_TF;
	set_tsk_thread_flag(child, TIF_SINGLESTEP);
}

void user_disable_single_step(struct task_struct *child)
{
	clear_tsk_thread_flag(child, TIF_SINGLESTEP);
	if (test_and_clear_tsk_thread_flag(child, TIF_FORCED_TF))
		task_pt_regs(child)->flags &= ~LKL_PT_FLAGS_TF;
}

void ptrace_disable(struct task_struct *child)
{
	user_disable_single_step(child);
	clear_tsk_thread_flag(child, TIF_SYSCALL_TRACE);
}

static long lkl_ptrace_peek_user(struct task_struct *child,
				 unsigned long addr, unsigned long __user *datap)
{
	unsigned long value = 0;

	if (addr & (sizeof(long) - 1))
		return -EIO;
	if (addr < sizeof(struct user_regs_struct)) {
		struct user_regs_struct regs;

		lkl_pt_get_user_regs(child, &regs);
		value = ((unsigned long *)&regs)[addr / sizeof(long)];
	} else if (addr >= LKL_USER_DEBUGREG_OFFSET &&
		   addr < LKL_USER_DEBUGREG_OFFSET + LKL_USER_DEBUGREG_BYTES) {
		value = lkl_debugreg_get(&child->thread.debugregs,
			(addr - LKL_USER_DEBUGREG_OFFSET) / sizeof(long));
	} else {
		return -EIO;
	}
	return put_user(value, datap);
}

static long lkl_ptrace_poke_user(struct task_struct *child,
				 unsigned long addr, unsigned long data)
{
	struct user_regs_struct regs;

	if (addr & (sizeof(long) - 1))
		return -EIO;
	if (addr >= LKL_USER_DEBUGREG_OFFSET &&
	    addr < LKL_USER_DEBUGREG_OFFSET + LKL_USER_DEBUGREG_BYTES) {
		/* The child is stopped inside Linux and loads them on its way back to user mode. */
		const u64 on = child->thread.debugregs.dr7 & LKL_DR7_ENABLED;
		int ret = lkl_debugreg_set(&child->thread.debugregs,
			(addr - LKL_USER_DEBUGREG_OFFSET) / sizeof(long), data);

		if (on || child->thread.debugregs.dr7 & LKL_DR7_ENABLED)
			child->thread.native_traps_stale = true;
		return ret;
	}
	if (addr >= sizeof(struct user_regs_struct))
		return -EIO;
	lkl_pt_get_user_regs(child, &regs);
	((unsigned long *)&regs)[addr / sizeof(long)] = data;
	return lkl_pt_set_user_regs(child, &regs);
}

static long lkl_ptrace_arch_prctl(struct task_struct *child, long code,
				  unsigned long data)
{
	switch (code) {
	case LKL_PT_ARCH_SET_FS:
	case LKL_PT_ARCH_SET_GS:
		if (!lkl_pt_canonical(data))
			return -EPERM;
		if (code == LKL_PT_ARCH_SET_FS) {
			child->thread.fs_base = data;
			child->thread.fs_sel = 0;
		} else {
			child->thread.gs_base = data;
			child->thread.gs_sel = 0;
		}
		return 0;
	case LKL_PT_ARCH_GET_FS:
		return put_user(child->thread.fs_base, (unsigned long __user *)data);
	case LKL_PT_ARCH_GET_GS:
		return put_user(child->thread.gs_base, (unsigned long __user *)data);
	default:
		return -EINVAL;
	}
}

long arch_ptrace(struct task_struct *child, long request, unsigned long addr,
		 unsigned long data)
{
	unsigned long __user *datap = (unsigned long __user *)data;

	switch (request) {
	case PTRACE_PEEKUSR:
		return lkl_ptrace_peek_user(child, addr, datap);
	case PTRACE_POKEUSR:
		return lkl_ptrace_poke_user(child, addr, data);
	case PTRACE_GETREGS:
		return copy_regset_to_user(child, &lkl_user_view,
			LKL_REGSET_GENERAL, 0, sizeof(struct user_regs_struct),
			datap);
	case PTRACE_SETREGS:
		return copy_regset_from_user(child, &lkl_user_view,
			LKL_REGSET_GENERAL, 0, sizeof(struct user_regs_struct),
			datap);
	case PTRACE_GETFPREGS:
		return copy_regset_to_user(child, &lkl_user_view,
			LKL_REGSET_FP, 0, sizeof(struct user_i387_struct),
			datap);
	case PTRACE_SETFPREGS:
		return copy_regset_from_user(child, &lkl_user_view,
			LKL_REGSET_FP, 0, sizeof(struct user_i387_struct),
			datap);
	case PTRACE_ARCH_PRCTL:
		return lkl_ptrace_arch_prctl(child, addr, data);
	case PTRACE_GET_THREAD_AREA:
	case PTRACE_SET_THREAD_AREA:
		return lkl_ia32_ptrace_thread_area(child, addr,
			(void __user *)data, request == PTRACE_SET_THREAD_AREA);
	default:
		/* PTRACE_SINGLESTEP is handled by ptrace_request() through user_enable_single_step(); block-step and SYSEMU are unsupported
		 * (arch_has_block_step() is 0, no TIF_SYSCALL_EMU): the generic code returns -EIO for them. */
		return ptrace_request(child, request, addr, data);
	}
}

/*
 * Diagnostic trace of ptrace stops/resumes of external tasks (patch 0330).
 * phase: 0 stop entry, 1 resumed after the stop, 2 traceme, 3 attach/seize,
 * 4 resume request (PTRACE_CONT/SYSCALL/...).  Compiled out of lean builds.
 */
void lkl_ext_user_ptrace_note(struct task_struct *task, int phase,
			      long a, long b)
{
	(void)task; (void)phase; (void)a; (void)b;
}
