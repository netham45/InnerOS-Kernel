/* SPDX-License-Identifier: GPL-2.0 */
/* Linux arch/x86/kernel/fpu/regset.c conversion, over the external xstate image.
 * Included by signal.c so validation and lazy native-state transfer stay shared.
 */
#include <asm/ia32.h>
#include "../../../x86/include/asm/user32.h"
static inline unsigned short twd_i387_to_fxsr(unsigned short twd)
{
	unsigned int tmp; /* to avoid 16 bit prefixes in the code */

	/* Transform each pair of bits into 01 (valid) or 00 (empty) */
	tmp = ~twd;
	tmp = (tmp | (tmp>>1)) & 0x5555; /* 0V0V0V0V0V0V0V0V */
	/* and move the valid bits to the lower byte. */
	tmp = (tmp | (tmp >> 1)) & 0x3333; /* 00VV00VV00VV00VV */
	tmp = (tmp | (tmp >> 2)) & 0x0f0f; /* 0000VVVV0000VVVV */
	tmp = (tmp | (tmp >> 4)) & 0x00ff; /* 00000000VVVVVVVV */

	return tmp;
}

#define FPREG_ADDR(f, n)	((void *)&(f)->st_space + (n) * 16)
#define FP_EXP_TAG_VALID	0
#define FP_EXP_TAG_ZERO		1
#define FP_EXP_TAG_SPECIAL	2
#define FP_EXP_TAG_EMPTY	3

static inline u32 twd_fxsr_to_i387(struct _fpstate_64 *fxsave)
{
	struct _fpxreg *st;
	u32 tos = (fxsave->swd >> 11) & 7;
	u32 twd = (unsigned long) fxsave->twd;
	u32 tag;
	u32 ret = 0xffff0000u;
	int i;

	for (i = 0; i < 8; i++, twd >>= 1) {
		if (twd & 0x1) {
			st = FPREG_ADDR(fxsave, (i - tos) & 7);

			switch (st->exponent & 0x7fff) {
			case 0x7fff:
				tag = FP_EXP_TAG_SPECIAL;
				break;
			case 0x0000:
				if (!st->significand[0] &&
				    !st->significand[1] &&
				    !st->significand[2] &&
				    !st->significand[3])
					tag = FP_EXP_TAG_ZERO;
				else
					tag = FP_EXP_TAG_SPECIAL;
				break;
			default:
				if (st->significand[3] & 0x8000)
					tag = FP_EXP_TAG_VALID;
				else
					tag = FP_EXP_TAG_SPECIAL;
				break;
			}
		} else {
			tag = FP_EXP_TAG_EMPTY;
		}
		ret |= tag << (2 * i);
	}
	return ret;
}

/*
 * FXSR floating point environment conversions.
 */

static void __convert_from_fxsr(struct user_i387_ia32_struct *env,
				struct task_struct *tsk,
				struct _fpstate_64 *fxsave)
{
	struct _fpreg *to = (struct _fpreg *) &env->st_space[0];
	struct _fpxreg *from = (struct _fpxreg *) &fxsave->st_space[0];
	int i;

	env->cwd = fxsave->cwd | 0xffff0000u;
	env->swd = fxsave->swd | 0xffff0000u;
	env->twd = twd_fxsr_to_i387(fxsave);

	env->fip = fxsave->rip;
	env->foo = fxsave->rdp;
	/*
	 * should be actually ds/cs at fpu exception time, but
	 * that information is not available in 64bit mode.
	 */
	env->fcs = lkl_cs_to_linux(task_pt_regs(tsk)->cs);
	env->fos = 0x2b;
	env->fos |= 0xffff0000;

	for (i = 0; i < 8; ++i)
		memcpy(&to[i], &from[i], sizeof(to[0]));
}

static void convert_to_fxsr(struct _fpstate_64 *fxsave,
		     const struct user_i387_ia32_struct *env)

{
	struct _fpreg *from = (struct _fpreg *) &env->st_space[0];
	struct _fpxreg *to = (struct _fpxreg *) &fxsave->st_space[0];
	int i;

	fxsave->cwd = env->cwd;
	fxsave->swd = env->swd;
	fxsave->twd = twd_i387_to_fxsr(env->twd);
	fxsave->fop = (u16) ((u32) env->fcs >> 16);
	fxsave->rip = env->fip;
	fxsave->rdp = env->foo;
	/* cs and ds ignored */

	for (i = 0; i < 8; ++i)
		memcpy(&to[i], &from[i], sizeof(from[0]));
}


int lkl_ia32_fpu_save(unsigned long fx_address)
{
	struct lkl_ext_user_xstate *xstate = &current->thread.xstate;
	struct user_i387_ia32_struct env;
	struct _fpstate_32 __user *fp = (void __user *)(fx_address - 112);
	u16 magic = X86_FXSR_MAGIC;
	u16 status;
	int ret = lkl_x64_copy_xstate_to_frame(fx_address, xstate);
	if (ret)
		return ret;
	__convert_from_fxsr(&env, current, (void *)xstate->data);
	memcpy(&status, xstate->data + 2, sizeof(status));
	if (copy_to_user(fp, &env, sizeof(env)) ||
	    put_user(status, &fp->status) || put_user(magic, &fp->magic))
		return -EFAULT;
	/* Linux's extended_size includes the legacy 112-byte i386 prefix. */
	if (xstate->size > 512) {
		u32 extended = xstate->size + 4 + 112;
		if (put_user(extended, &fp->sw_reserved.extended_size))
			return -EFAULT;
	}
	return 0;
}

bool lkl_ia32_fpu_restore(unsigned long address)
{
	struct user_i387_ia32_struct env;
	struct lkl_ext_user_xstate *xstate = &current->thread.xstate;
	if (!address) {
		if (lkl_x64_copy_xstate_from_frame(0))
			return false;
	} else {
		if (copy_from_user(&env, (void __user *)address, sizeof(env)) ||
		    lkl_x64_copy_xstate_from_frame(address + 112))
			return false;
		convert_to_fxsr((void *)xstate->data, &env);
	}
	return lkl_ext_user_push_xstate(current) == 0;
}

int lkl_ia32_fpu_begin(void)
{
	int ret = lkl_ext_user_pull_xstate(current);
	if (ret)
		return ret;
	return lkl_x64_valid_xstate(&current->thread.xstate) ? 0 : -EINVAL;
}

unsigned long lkl_ia32_fpu_size(void)
{
	unsigned long size = current->thread.xstate.size;
	return size + (size > 512 ? 4 : 0);
}

int lkl_ia32_fpu_clear(void)
{
	lkl_x64_init_xstate(&current->thread.xstate);
	return lkl_ext_user_push_xstate(current);
}

int lkl_ia32_fpregs_read(struct task_struct *task, void *out)
{
	int ret = lkl_ext_user_pull_xstate(task);
	if (ret)
		return ret;
	__convert_from_fxsr(out, task, (void *)task->thread.xstate.data);
	return 0;
}

int lkl_ia32_fpregs_write(struct task_struct *task, const void *in)
{
	struct lkl_ext_user_xstate *xstate = &task->thread.xstate;
	int ret = lkl_ext_user_pull_xstate(task);
	if (ret)
		return ret;
	convert_to_fxsr((void *)xstate->data, in);
	if (xstate->size > 512) {
		u64 bv;
		memcpy(&bv, xstate->data + 512, sizeof(bv));
		bv |= 1;
		memcpy(xstate->data + 512, &bv, sizeof(bv));
	}
	return lkl_ext_user_push_xstate(task);
}
