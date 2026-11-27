/* SPDX-License-Identifier: GPL-2.0 */
/* Included by ptrace.c: Linux's i386 user register layouts over task-owned state. */
#include <linux/compat.h>
#include "../../../x86/include/asm/user32.h"
#include "ia32.h"

static void lkl_genregs32_read(struct task_struct *task, struct user_regs_struct32 *out)
{
	struct user_regs_struct r;
	lkl_pt_get_user_regs(task, &r);
	memset(out, 0, sizeof(*out));
	out->ebx = r.bx; out->ecx = r.cx; out->edx = r.dx;
	out->esi = r.si; out->edi = r.di; out->ebp = r.bp; out->eax = r.ax;
	out->ds = out->es = out->ss = 0x2b;
	out->fs = r.fs;
	out->gs = r.gs;
	out->orig_eax = r.orig_ax; out->eip = r.ip;
	out->cs = r.cs; out->eflags = r.flags; out->esp = r.sp;
}

static int lkl_genregs32_write(struct task_struct *task, const struct user_regs_struct32 *in)
{
	struct user_regs_struct r;
	if ((in->ds && in->ds != 0x2b) || (in->es && in->es != 0x2b))
		return -EIO;
	lkl_pt_get_user_regs(task, &r);
	r.bx = in->ebx; r.cx = in->ecx; r.dx = in->edx;
	r.si = in->esi; r.di = in->edi; r.bp = in->ebp; r.ax = in->eax;
	r.fs = in->fs; r.gs = in->gs;
	r.orig_ax = (s32)in->orig_eax; r.ip = in->eip; r.cs = in->cs;
	r.flags = in->eflags; r.sp = in->esp;
	r.ss = in->ss == 0x2b ? task->thread.ss64 : in->ss;
	return lkl_pt_set_user_regs(task, &r);
}

static int lkl_genregs32_get(struct task_struct *task,
		const struct user_regset *regset, struct membuf to)
{
	struct user_regs_struct32 r;
	lkl_genregs32_read(task, &r);
	return membuf_write(&to, &r, sizeof(r));
}

static int lkl_genregs32_set(struct task_struct *task,
		const struct user_regset *regset, unsigned int pos, unsigned int count,
		const void *kbuf, const void __user *ubuf)
{
	struct user_regs_struct32 r;
	int ret;
	lkl_genregs32_read(task, &r);
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &r, 0, -1);
	return ret ?: lkl_genregs32_write(task, &r);
}

static int lkl_fpregs32_get(struct task_struct *task,
		const struct user_regset *regset, struct membuf to)
{
	struct user_i387_ia32_struct env;
	int ret = lkl_ia32_fpregs_read(task, &env);
	return ret ?: membuf_write(&to, &env, sizeof(env));
}

static int lkl_fpregs32_set(struct task_struct *task,
		const struct user_regset *regset, unsigned int pos, unsigned int count,
		const void *kbuf, const void __user *ubuf)
{
	struct user_i387_ia32_struct env;
	int ret = lkl_ia32_fpregs_read(task, &env);
	if (ret)
		return ret;
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &env, 0, -1);
	return ret ?: lkl_ia32_fpregs_write(task, &env);
}

static const struct user_regset lkl_regsets32[] = {
	[LKL_REGSET_GENERAL] = {
		.core_note_type = NT_PRSTATUS, .n = 17, .size = 4, .align = 4,
		.regset_get = lkl_genregs32_get, .set = lkl_genregs32_set,
	},
	[LKL_REGSET_FP] = {
		.core_note_type = NT_PRFPREG, .n = 27, .size = 4, .align = 4,
		.regset_get = lkl_fpregs32_get, .set = lkl_fpregs32_set,
	},
	[LKL_REGSET_XSTATE] = {
		.core_note_type = NT_X86_XSTATE, .n = LKL_EXT_USER_XSAVE_MAX_SIZE,
		.size = 1, .align = 64,
		.regset_get = lkl_xstate_get, .set = lkl_xstate_set,
	},
	{
		.core_note_type = NT_PRXFPREG, .n = 128, .size = 4, .align = 4,
		.regset_get = lkl_fpregs_get, .set = lkl_fpregs_set,
	},
};
static const struct user_regset_view lkl_user_view32 = {
	.name = "i386", .regsets = lkl_regsets32,
	.n = ARRAY_SIZE(lkl_regsets32), .e_machine = EM_386,
};

long compat_arch_ptrace(struct task_struct *child, compat_long_t request,
		compat_ulong_t addr, compat_ulong_t data)
{
	void __user *datap = compat_ptr(data);
	struct user_regs_struct32 r;
	int ret;
	switch (request) {
	case PTRACE_GETREGS:
		return copy_regset_to_user(child, &lkl_user_view32,
			LKL_REGSET_GENERAL, 0, sizeof(r), datap);
	case PTRACE_SETREGS:
		return copy_regset_from_user(child, &lkl_user_view32,
			LKL_REGSET_GENERAL, 0, sizeof(r), datap);
	case PTRACE_GETFPREGS:
		return copy_regset_to_user(child, &lkl_user_view32,
			LKL_REGSET_FP, 0, sizeof(struct user_i387_ia32_struct), datap);
	case PTRACE_SETFPREGS:
		return copy_regset_from_user(child, &lkl_user_view32,
			LKL_REGSET_FP, 0, sizeof(struct user_i387_ia32_struct), datap);
	case PTRACE_GETFPXREGS:
		return copy_regset_to_user(child, &lkl_user_view32, 3, 0, 512, datap);
	case PTRACE_SETFPXREGS:
		return copy_regset_from_user(child, &lkl_user_view32, 3, 0, 512, datap);
	case PTRACE_GET_THREAD_AREA:
	case PTRACE_SET_THREAD_AREA:
		return lkl_ia32_ptrace_thread_area(child, addr, datap,
			request == PTRACE_SET_THREAD_AREA);
	case PTRACE_PEEKUSR:
	case PTRACE_POKEUSR:
		if ((addr & 3) || addr >= sizeof(r))
			return -EIO;
		lkl_genregs32_read(child, &r);
		if (request == PTRACE_PEEKUSR)
			return put_user(((u32 *)&r)[addr / 4], (u32 __user *)datap);
		((u32 *)&r)[addr / 4] = data;
		return lkl_genregs32_write(child, &r);
	default:
		ret = compat_ptrace_request(child, request, addr, data);
		return ret;
	}
}
