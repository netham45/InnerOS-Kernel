// SPDX-License-Identifier: GPL-2.0
/*
 * Linux x86-64 signal ABI for LKL external-user tasks.
 *
 * The native endpoint owns the hardware register file. User-space entry
 * supplies eager XSAVE images; kernel endpoints pull/push them lazily at
 * signal boundaries. Signal frames always use normal Linux uaccess.
 */
#include <linux/dcache.h>
#include <asm/sigstat.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mmap_lock.h>
#include <linux/ratelimit.h>
#include <linux/restart_block.h>
#include <linux/resume_user_mode.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/signal.h>
#include <linux/rseq.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include <asm/ext_user.h>
#include <asm/host_ops.h>
#include <asm/ptrace.h>

#include "xstate.h"
#include "ldt.h"
#include "ia32.h"
#define LKL_X64_USER_CS                 0x33UL
#define LKL_X64_USER_DS                 0x2bUL
#define LKL_X64_NR_RESTART_SYSCALL      219UL

#define LKL_X64_EFLAGS_TF               (1UL << 8)
#define LKL_X64_EFLAGS_DF               (1UL << 10)
#define LKL_X64_EFLAGS_RF               (1UL << 16)
#define LKL_X64_EFLAGS_AC               (1UL << 18)
#define LKL_X64_EFLAGS_FIXED            (LKL_X64_EFLAGS_AC | \
	LKL_X64_EFLAGS_RF | (1UL << 11) | LKL_X64_EFLAGS_DF | \
	LKL_X64_EFLAGS_TF | (1UL << 7) | (1UL << 6) | (1UL << 4) | \
	(1UL << 2) | (1UL << 0))

#define LKL_X64_UC_FP_XSTATE            0x1UL
#define LKL_X64_UC_SIGCONTEXT_SS        0x2UL
#define LKL_X64_UC_STRICT_RESTORE_SS    0x4UL

#define LKL_X64_FP_XSTATE_MAGIC1        0x46505853U
#define LKL_X64_FP_XSTATE_MAGIC2        0x46505845U
#define LKL_X64_FXSAVE_SIZE             512U
#define LKL_X64_XSAVE_HEADER_OFFSET     512U
#define LKL_X64_XSAVE_HEADER_SIZE       64U
#define LKL_X64_SW_BYTES_OFFSET         464U
#define LKL_X64_XFEATURE_FP             (1ULL << 0)
#define LKL_X64_XFEATURE_SSE            (1ULL << 1)
#define LKL_X64_XFEATURE_FPSSE          (LKL_X64_XFEATURE_FP | \
	LKL_X64_XFEATURE_SSE)
#define LKL_X64_MXCSR_OFFSET            24U
#define LKL_X64_MXCSR_MASK_OFFSET       28U
#define LKL_X64_MXCSR_DEFAULT           0x1f80U
#define LKL_X64_MXCSR_MASK_DEFAULT      0x0000ffbfU

struct lkl_x64_fpx_sw_bytes {
	u32 magic1;
	u32 extended_size;
	u64 xfeatures;
	u32 xstate_size;
	u32 padding[7];
};

struct lkl_x64_xsave_header {
	u64 xfeatures;
	u64 xcomp_bv;
	u64 reserved[6];
};

struct lkl_x64_sigcontext {
	u64 r8;
	u64 r9;
	u64 r10;
	u64 r11;
	u64 r12;
	u64 r13;
	u64 r14;
	u64 r15;
	u64 di;
	u64 si;
	u64 bp;
	u64 bx;
	u64 dx;
	u64 ax;
	u64 cx;
	u64 sp;
	u64 ip;
	u64 flags;
	u16 cs;
	u16 gs;
	u16 fs;
	u16 ss;
	u64 err;
	u64 trapno;
	u64 oldmask;
	u64 cr2;
	u64 fpstate;
	u64 reserved1[8];
};

struct lkl_x64_stack {
	u64 sp;
	s32 flags;
	u32 padding;
	u64 size;
};

struct lkl_x64_ucontext {
	u64 flags;
	u64 link;
	struct lkl_x64_stack stack;
	struct lkl_x64_sigcontext mcontext;
	u64 sigmask;
};

struct lkl_x64_rt_sigframe {
	u64 pretcode;
	struct lkl_x64_ucontext uc;
	siginfo_t info;
};

static void lkl_x64_check_frame_layout(void)
{
	BUILD_BUG_ON(sizeof(struct lkl_x64_fpx_sw_bytes) != 48);
	BUILD_BUG_ON(sizeof(struct lkl_x64_xsave_header) != 64);
	BUILD_BUG_ON(sizeof(struct lkl_x64_sigcontext) != 256);
	BUILD_BUG_ON(sizeof(struct lkl_x64_ucontext) != 304);
	BUILD_BUG_ON(offsetof(struct lkl_x64_ucontext, mcontext) != 40);
	BUILD_BUG_ON(offsetof(struct lkl_x64_ucontext, sigmask) != 296);
	BUILD_BUG_ON(offsetof(struct lkl_x64_rt_sigframe, info) != 312);
	BUILD_BUG_ON(sizeof(struct lkl_x64_rt_sigframe) != 440);
}

static bool lkl_x64_valid_xstate(const struct lkl_ext_user_xstate *xstate)
{
	const struct lkl_x64_xsave_header *header;

	if (xstate->size == LKL_X64_FXSAVE_SIZE)
		return xstate->xfeatures == LKL_X64_XFEATURE_FPSSE;
	if (xstate->size < LKL_X64_XSAVE_HEADER_OFFSET +
			   LKL_X64_XSAVE_HEADER_SIZE ||
	    xstate->size > lkl_xstate_capacity ||
	    (xstate->xfeatures & LKL_X64_XFEATURE_FPSSE) !=
	     LKL_X64_XFEATURE_FPSSE)
		return false;

	header = (const void *)(xstate->data + LKL_X64_XSAVE_HEADER_OFFSET);
	if (header->xcomp_bv ||
	    header->xfeatures & ~xstate->xfeatures ||
	    memchr_inv(header->reserved, 0, sizeof(header->reserved)))
		return false;
	return true;
}

static bool lkl_x64_valid_mxcsr(const u8 *data)
{
	u32 mxcsr, mask;

	memcpy(&mxcsr, data + LKL_X64_MXCSR_OFFSET, sizeof(mxcsr));
	memcpy(&mask, data + LKL_X64_MXCSR_MASK_OFFSET, sizeof(mask));
	if (!mask)
		mask = LKL_X64_MXCSR_MASK_DEFAULT;
	return !(mxcsr & ~mask);
}

static void lkl_x64_init_xstate(struct lkl_ext_user_xstate *xstate)
{
	struct lkl_x64_xsave_header *header;
	u32 mxcsr = LKL_X64_MXCSR_DEFAULT;
	u32 mask;
	u16 cwd = 0x037f;

	memcpy(&mask, xstate->data + LKL_X64_MXCSR_MASK_OFFSET, sizeof(mask));
	if (!mask)
		mask = LKL_X64_MXCSR_MASK_DEFAULT;
	memset(xstate->data, 0, xstate->size);
	memcpy(xstate->data, &cwd, sizeof(cwd));
	memcpy(xstate->data + LKL_X64_MXCSR_OFFSET, &mxcsr, sizeof(mxcsr));
	memcpy(xstate->data + LKL_X64_MXCSR_MASK_OFFSET, &mask, sizeof(mask));
	if (xstate->size > LKL_X64_FXSAVE_SIZE) {
		header = (void *)(xstate->data + LKL_X64_XSAVE_HEADER_OFFSET);
		header->xfeatures = LKL_X64_XFEATURE_FPSSE;
	}
}

static int lkl_x64_copy_xstate_to_frame(u64 fp_address,
					struct lkl_ext_user_xstate *xstate)
{
	struct lkl_x64_fpx_sw_bytes sw = {};
	struct lkl_x64_xsave_header header = {};
	u32 magic2 = LKL_X64_FP_XSTATE_MAGIC2;
	void __user *fp = (void __user *)(unsigned long)fp_address;

	if (!lkl_x64_valid_xstate(xstate) || !lkl_x64_valid_mxcsr(xstate->data))
		return -EINVAL;
	if (copy_to_user(fp, xstate->data, xstate->size))
		return -EFAULT;

	if (xstate->size > LKL_X64_FXSAVE_SIZE) {
		sw.magic1 = LKL_X64_FP_XSTATE_MAGIC1;
		sw.extended_size = xstate->size + sizeof(magic2);
		sw.xfeatures = xstate->xfeatures;
		sw.xstate_size = xstate->size;
		if (copy_to_user(fp + LKL_X64_SW_BYTES_OFFSET, &sw, sizeof(sw)))
			return -EFAULT;

		memcpy(&header, xstate->data + LKL_X64_XSAVE_HEADER_OFFSET,
		       sizeof(header));
		header.xfeatures |= LKL_X64_XFEATURE_FPSSE;
		header.xcomp_bv = 0;
		memset(header.reserved, 0, sizeof(header.reserved));
		if (copy_to_user(fp + LKL_X64_XSAVE_HEADER_OFFSET, &header,
				 sizeof(header)) ||
		    copy_to_user(fp + xstate->size, &magic2, sizeof(magic2)))
			return -EFAULT;
	} else if (clear_user(fp + LKL_X64_SW_BYTES_OFFSET, sizeof(sw))) {
		return -EFAULT;
	}
	return 0;
}

static int lkl_x64_copy_xstate_from_frame(u64 fp_address)
{
	struct lkl_ext_user_xstate *xstate = current->thread.xstate;
	struct lkl_x64_fpx_sw_bytes sw;
	struct lkl_x64_xsave_header *header;
	struct lkl_x64_xsave_header user_header;
	void __user *fp = (void __user *)(unsigned long)fp_address;
	u64 allowed_features = xstate->xfeatures;
	u32 allowed_size = xstate->size;
	u32 copy_size = LKL_X64_FXSAVE_SIZE;
	u32 allowed_mxcsr_mask;
	u32 magic2;
	bool extended = false;
	int ret = lkl_ext_user_pull_xstate(current);

	if (ret)
		return ret;
	allowed_features = xstate->xfeatures;
	allowed_size = xstate->size;

	if (!lkl_x64_valid_xstate(xstate))
		return -EINVAL;
	memcpy(&allowed_mxcsr_mask,
	       xstate->data + LKL_X64_MXCSR_MASK_OFFSET,
	       sizeof(allowed_mxcsr_mask));
	if (!allowed_mxcsr_mask)
		allowed_mxcsr_mask = LKL_X64_MXCSR_MASK_DEFAULT;
	if (!fp_address) {
		lkl_x64_init_xstate(xstate);
		return 0;
	}

	if (copy_from_user(&sw, fp + LKL_X64_SW_BYTES_OFFSET, sizeof(sw)))
		goto bad_state;
	if (sw.magic1 == LKL_X64_FP_XSTATE_MAGIC1 &&
	    sw.xstate_size >= LKL_X64_XSAVE_HEADER_OFFSET +
			      LKL_X64_XSAVE_HEADER_SIZE &&
	    sw.xstate_size <= allowed_size &&
	    sw.xstate_size <= sw.extended_size) {
		if (copy_from_user(&magic2, fp + sw.xstate_size, sizeof(magic2)))
			goto bad_state;
		if (magic2 == LKL_X64_FP_XSTATE_MAGIC2) {
			if (copy_from_user(&user_header,
					   fp + LKL_X64_XSAVE_HEADER_OFFSET,
					   sizeof(user_header)))
				goto bad_state;
			if (user_header.xcomp_bv ||
			    user_header.xfeatures & ~allowed_features ||
			    memchr_inv(user_header.reserved, 0,
				       sizeof(user_header.reserved)))
				goto bad_state;
			extended = true;
			copy_size = sw.xstate_size;
		}
	}

	lkl_x64_init_xstate(xstate);
	if (copy_from_user(xstate->data, fp, copy_size))
		goto bad_state;
	memset(xstate->data + LKL_X64_SW_BYTES_OFFSET, 0, sizeof(sw));
	if (extended) {
		header = (void *)(xstate->data + LKL_X64_XSAVE_HEADER_OFFSET);
		if (header->xcomp_bv ||
		    header->xfeatures & ~allowed_features ||
		    memchr_inv(header->reserved, 0, sizeof(header->reserved)))
			goto bad_state;
		header->xfeatures &= sw.xfeatures;
	} else if (allowed_size > LKL_X64_FXSAVE_SIZE) {
		header = (void *)(xstate->data + LKL_X64_XSAVE_HEADER_OFFSET);
		header->xfeatures = LKL_X64_XFEATURE_FPSSE;
	}
	memcpy(xstate->data + LKL_X64_MXCSR_MASK_OFFSET,
	       &allowed_mxcsr_mask, sizeof(allowed_mxcsr_mask));
	if (!lkl_x64_valid_mxcsr(xstate->data))
		goto bad_state;
	xstate->size = allowed_size;
	xstate->xfeatures = allowed_features;
	return 0;

bad_state:
	xstate->size = allowed_size;
	xstate->xfeatures = allowed_features;
	memcpy(xstate->data + LKL_X64_MXCSR_MASK_OFFSET,
	       &allowed_mxcsr_mask, sizeof(allowed_mxcsr_mask));
	lkl_x64_init_xstate(xstate);
	return -EFAULT;
}

#ifdef CONFIG_COMPAT
#include "ia32_fpu.inc"
#endif

static void lkl_x64_save_sigcontext(struct lkl_x64_sigcontext *sc,
				    const struct lkl_ext_user_regs *regs,
				    u64 fp_address, u64 oldmask)
{
	memset(sc, 0, sizeof(*sc));
	sc->r8 = regs->r8;
	sc->r9 = regs->r9;
	sc->r10 = regs->r10;
	sc->r11 = regs->r11;
	sc->r12 = regs->r12;
	sc->r13 = regs->r13;
	sc->r14 = regs->r14;
	sc->r15 = regs->r15;
	sc->di = regs->rdi;
	sc->si = regs->rsi;
	sc->bp = regs->rbp;
	sc->bx = regs->rbx;
	sc->dx = regs->rdx;
	sc->ax = regs->rax;
	sc->cx = regs->rcx;
	sc->sp = regs->rsp;
	sc->ip = regs->rip;
	sc->flags = regs->rflags;
	sc->cs = lkl_cs_to_linux(regs->cs);	/* compat-mode code shows Linux's 0x23, not the native alias */
	sc->ss = regs->ss;
	sc->gs = 0;	/* arch/x86 signal_64.c: fs/gs are not part of the frame; they stay task state across the handler and sigreturn */
	sc->fs = 0;
	sc->err = current->thread.fault.error_code;
	sc->trapno = current->thread.fault.trap_number;
	sc->oldmask = oldmask;
	sc->cr2 = current->thread.cr2;
	sc->fpstate = fp_address;
}

static int lkl_x64_setup_rt_frame(struct lkl_external_task *task,
				  struct ksignal *ksig,
				  struct lkl_ext_user_regs *regs)
{
	struct lkl_x64_rt_sigframe image = {};
	struct lkl_x64_rt_sigframe __user *frame;
	struct lkl_ext_user_xstate *xstate = current->thread.xstate;
	unsigned long sp = regs->rsp;
	unsigned long fp_address, frame_address;
	unsigned long xstate_frame_size;
	bool nested_altstack, entering_altstack = false;
	u64 oldmask = sigmask_to_save()->sig[0];
	int ret;

	(void)task;
	lkl_x64_check_frame_layout();
	if (!(ksig->ka.sa.sa_flags & SA_RESTORER))
		return -EFAULT;
	ret = lkl_ext_user_pull_xstate(current);
	if (ret)
		return ret;
	if (!lkl_x64_valid_xstate(xstate))
		return -EINVAL;

	nested_altstack = on_sig_stack(regs->rsp);
	if (sp < 128)
		return -EFAULT;
	sp -= 128; /* x86-64 red zone */
	if ((ksig->ka.sa.sa_flags & SA_ONSTACK) && sas_ss_flags(sp) == 0) {
		if (current->sas_ss_sp > ULONG_MAX - current->sas_ss_size)
			return -EFAULT;
		sp = current->sas_ss_sp + current->sas_ss_size;
		entering_altstack = true;
	}

	xstate_frame_size = xstate->size;
	if (xstate->size > LKL_X64_FXSAVE_SIZE)
		xstate_frame_size += sizeof(u32);
	if (sp < xstate_frame_size)
		return -EFAULT;
	fp_address = round_down(sp - xstate_frame_size, 64UL);
	if (fp_address < sizeof(image) + 8)
		return -EFAULT;
	frame_address = round_down(fp_address - sizeof(image), 16UL) - 8;
	if ((nested_altstack || entering_altstack) && !__on_sig_stack(frame_address))
		return -EFAULT;

	ret = lkl_x64_copy_xstate_to_frame(fp_address, xstate);
	if (ret)
		return ret;

	image.pretcode = (unsigned long)ksig->ka.sa.sa_restorer;
	image.uc.flags = LKL_X64_UC_SIGCONTEXT_SS |
			 LKL_X64_UC_STRICT_RESTORE_SS;
	if (xstate->size > LKL_X64_FXSAVE_SIZE)
		image.uc.flags |= LKL_X64_UC_FP_XSTATE;
	image.uc.stack.sp = current->sas_ss_sp;
	image.uc.stack.flags = current->sas_ss_flags;
	image.uc.stack.size = current->sas_ss_size;
	image.uc.sigmask = oldmask;
	lkl_x64_save_sigcontext(&image.uc.mcontext, regs, fp_address, oldmask);

	frame = (void __user *)frame_address;
	if (copy_to_user(frame, &image, sizeof(image)) ||
	    ((ksig->ka.sa.sa_flags & SA_SIGINFO) &&
	     copy_siginfo_to_user(&frame->info, &ksig->info)))
		return -EFAULT;

	regs->rdi = ksig->sig;
	regs->rax = 0;
	regs->rsi = frame_address + offsetof(struct lkl_x64_rt_sigframe, info);
	regs->rdx = frame_address + offsetof(struct lkl_x64_rt_sigframe, uc);
	regs->rip = (unsigned long)ksig->ka.sa.sa_handler;
	regs->rsp = frame_address;
	/*
	 * The handler runs in 64-bit mode on the native 64-bit selectors, whatever the interrupted code was (compat-mode code has an LDT cs/ss).  fs/gs are
	 * untouched, exactly as on Linux: a handler interrupting compat code starts with the compat %fs (and its base) and must set its own.
	 */
	regs->cs = current->thread.cs64 ? current->thread.cs64 : LKL_X64_USER_CS;
	regs->ss = current->thread.ss64 ? current->thread.ss64 : LKL_X64_USER_DS;
	regs->rflags &= ~(LKL_X64_EFLAGS_DF | LKL_X64_EFLAGS_RF |
			  LKL_X64_EFLAGS_TF);

	/* A handler starts with architectural initial user FPU state. */
	lkl_x64_init_xstate(xstate);
	return lkl_ext_user_push_xstate(current);
}

static void lkl_x64_restart_for_handler(struct lkl_ext_user_regs *regs,
					const struct ksignal *ksig)
{
	if (regs->orig_rax == (u64)-1)
		return;

	switch (current->thread.ia32_syscall ? (s32)regs->rax : (long)regs->rax) {
	case -ERESTART_RESTARTBLOCK:
	case -ERESTARTNOHAND:
		regs->rax = -EINTR;
		break;
	case -ERESTARTSYS:
		if (!(ksig->ka.sa.sa_flags & SA_RESTART)) {
			regs->rax = -EINTR;
			break;
		}
		fallthrough;
	case -ERESTARTNOINTR:
		regs->rax = regs->orig_rax;
		regs->rip -= 2;
		break;
	}
}

static void lkl_x64_restart_without_handler(struct lkl_ext_user_regs *regs)
{
	if (regs->orig_rax == (u64)-1)
		return;

	switch (current->thread.ia32_syscall ? (s32)regs->rax : (long)regs->rax) {
	case -ERESTARTNOHAND:
	case -ERESTARTSYS:
	case -ERESTARTNOINTR:
		regs->rax = regs->orig_rax;
		regs->rip -= 2;
		break;
	case -ERESTART_RESTARTBLOCK:
		regs->rax = current->thread.ia32_syscall ? 0 : LKL_X64_NR_RESTART_SYSCALL;
		regs->rip -= 2;
		break;
	}
}

static void lkl_ext_user_do_signal(struct lkl_external_task *task,
				   struct lkl_ext_user_regs *regs)
{
	struct ksignal ksig;
	struct pt_regs *ptregs = task_pt_regs(current);
	int failed;
	bool stepping;

	/*
	 * get_signal() may enter ptrace paths which use current_pt_regs().
	 * Keep the task-owned image and the host-boundary image coherent in
	 * both directions around that call.
	 */
	memcpy(ptregs, regs, sizeof(*ptregs));
	if (!get_signal(&ksig)) {
		memcpy(regs, ptregs, sizeof(*ptregs));
		lkl_x64_restart_without_handler(regs);
		restore_saved_sigmask();
		memcpy(ptregs, regs, sizeof(*ptregs));
		return;
	}
	memcpy(regs, ptregs, sizeof(*ptregs));
	/* PID 1's fatal handler forks and freezes before userspace can report
	 * the originating signal. Capture the actual dequeued Linux siginfo,
	 * including signals raised without a native guest fault event.
	 */
	if (task_pid_nr(current) == 1)
		pr_emerg("ext_user_pid1_signal signo=%d code=%d addr=%px rip=%px rsp=%px\n",
			 ksig.sig, ksig.info.si_code, ksig.info.si_addr,
			 (void *)regs->rip, (void *)regs->rsp);
	if (current->thread.fault.pending &&
	    current->thread.fault.signal == ksig.sig)
		current->thread.fault.pending = false;

	/* x86 handle_signal(): a stepped task has its step state removed before the frame is built (the saved flags are the tracee's own) and the
	 * debugger is told right after the frame is set up (SIGTRAP at the handler's first instruction). */
	stepping = test_thread_flag(TIF_SINGLESTEP);
	if (stepping) {
		user_disable_single_step(current);
		regs->rflags = ptregs->flags;
	}
	lkl_x64_restart_for_handler(regs, &ksig);
	rseq_signal_deliver(&ksig, (struct pt_regs *)regs);
#ifdef CONFIG_COMPAT
	if (current->thread.ia32_process)
		failed = lkl_ia32_setup_signal(&ksig, (struct pt_regs *)regs);
	else
#endif
		failed = lkl_x64_setup_rt_frame(task, &ksig, regs);
	if (stepping)
		memcpy(ptregs, regs, sizeof(*ptregs));	/* the debugger's SIGTRAP stop inside signal_setup_done() reads (and may change) the handler-entry registers */
	signal_setup_done(failed, &ksig, stepping);
	if (stepping)
		memcpy(regs, ptregs, sizeof(*ptregs));
	if (!failed)
		current->thread.ext_user_signal_deliveries++;
	memcpy(ptregs, regs, sizeof(*ptregs));
	if (test_thread_flag(TIF_SINGLESTEP))		/* the debugger resumed us with PTRACE_SINGLESTEP while we were stopped in signal_setup_done() */
		ptregs->flags |= LKL_X64_EFLAGS_TF;
}

int lkl_ext_user_exit_to_user(struct lkl_external_task *task,
			      struct lkl_ext_user_regs *regs)
{
	unsigned long work;

	if (!task || !regs || lkl_ext_user_current_task() != task ||
	    !lkl_ext_user_active())
		return -EINVAL;
	/*
	 * Seccomp is syscall-entry work and has already run before this hook.
	 * CONFIG_LKL_EXT_USER excludes uprobes; the remaining generic return
	 * work is the same ordering used by kernel/entry/common.c.
	 */

	for (;;) {
		work = read_thread_flags();
		if (!(work & (_TIF_NEED_RESCHED | _TIF_SIGPENDING |
			      _TIF_NOTIFY_SIGNAL | _TIF_NOTIFY_RESUME)))
			break;
		if (work & _TIF_NEED_RESCHED) {
			lkl_sched_profile_event(
				LKL_SCHED_PROFILE_EXIT_RESCHEDULE);
			schedule();
		}
		if (work & (_TIF_SIGPENDING | _TIF_NOTIFY_SIGNAL)) {
			if (work & _TIF_SIGPENDING)
				lkl_sigstat_exit_flag(current);
			lkl_ext_user_do_signal(task, regs);
			if (current->thread.xstate_error)
				return current->thread.xstate_error;
		}
		if (work & _TIF_NOTIFY_RESUME) {
			resume_user_mode_work((struct pt_regs *)regs);
			memcpy(task_pt_regs(current), regs,
			       sizeof(*task_pt_regs(current)));
#ifdef CONFIG_LKL_SMP
			/* All Linux rq and PI locks are gone at this boundary. */
			lkl_sched_host_priority_apply(current);
#endif
		}
	}
	if (unlikely(current->thread.native_traps_stale) ||
	    (work & _TIF_SYSCALL_USER_DISPATCH ?
	     current->thread.native_traps.direct_start != current->syscall_dispatch.offset ||
	     current->thread.native_traps.direct_len != current->syscall_dispatch.len :
	     current->thread.native_traps.direct_len != ~0ULL))
		lkl_ext_user_sync_traps();
	return 0;
}

static bool lkl_x64_restore_sigcontext(struct lkl_ext_user_regs *regs,
				       const struct lkl_x64_sigcontext *sc,
				       u64 uc_flags)
{
	u16 ss = sc->ss;
	u64 cs = sc->cs;
	u64 base;

	current->restart_block.fn = do_no_restart_syscall;
	if (!(uc_flags & LKL_X64_UC_STRICT_RESTORE_SS) && !ss)
		ss = current->thread.ss64 ? current->thread.ss64 : LKL_X64_USER_DS;
	/* Real selectors: the native 64-bit ones, or an LDT descriptor that is usable for that register (compat-mode code).  Anything else is a bad frame. */
	if (lkl_cs_from_linux(current, &cs) || lkl_ldt_sel_check(current, cs, LKL_SEG_CS, &base) || lkl_ldt_sel_check(current, ss, LKL_SEG_SS, &base))
		return false;

	regs->r8 = sc->r8;
	regs->r9 = sc->r9;
	regs->r10 = sc->r10;
	regs->r11 = sc->r11;
	regs->r12 = sc->r12;
	regs->r13 = sc->r13;
	regs->r14 = sc->r14;
	regs->r15 = sc->r15;
	regs->rdi = sc->di;
	regs->rsi = sc->si;
	regs->rbp = sc->bp;
	regs->rbx = sc->bx;
	regs->rdx = sc->dx;
	regs->rax = sc->ax;
	regs->rcx = sc->cx;
	regs->rsp = sc->sp;
	regs->rip = sc->ip;
	regs->cs = cs;
	regs->ss = ss;
	/* fs/gs are not restored from the frame (the frame has none): the thread state, which the handler may have changed, stands, as on Linux. */
	regs->rflags = (regs->rflags & ~LKL_X64_EFLAGS_FIXED) |
			(sc->flags & LKL_X64_EFLAGS_FIXED);
	regs->orig_rax = (u64)-1;
	return lkl_x64_copy_xstate_from_frame(sc->fpstate) == 0;
}

long lkl_ext_user_rt_sigreturn(struct lkl_external_task *task,
			       struct lkl_ext_user_regs *regs)
{
	struct lkl_x64_rt_sigframe image;
	struct lkl_x64_rt_sigframe __user *frame;
	sigset_t set;

	if (!task || !regs || lkl_ext_user_current_task() != task ||
	    !lkl_ext_user_active())
		return -EINVAL;
	if (regs->rsp < sizeof(u64))
		goto bad_frame;
	frame = (void __user *)(unsigned long)(regs->rsp - sizeof(u64));
	if (copy_from_user(&image, frame, sizeof(image)))
		goto bad_frame;

	sigemptyset(&set);
	set.sig[0] = image.uc.sigmask;
	set_current_blocked(&set);
	if (restore_altstack((const stack_t __user *)&frame->uc.stack))
		goto bad_frame;
	if (!lkl_x64_restore_sigcontext(regs, &image.uc.mcontext,
					image.uc.flags))
		goto bad_frame;
	{
		int ret = lkl_ext_user_push_xstate(current);

		if (ret)
			return ret;
	}
	current->thread.ext_user_signal_returns++;
	return regs->rax;

bad_frame:
	if (current->thread.xstate_error)
		return current->thread.xstate_error;
	force_sig(SIGSEGV);
	regs->orig_rax = (u64)-1;
	return 0;
}

/* x86 defines this in arch/x86/mm/fault.c with the same default. */
int show_unhandled_signals = 1;

/*
 * x86 show_signal_msg() and show_signal() (debug.exception-trace): report an unhandled synchronous fault with its user context.  The fault path
 * only RECORDS the event (fault_log.h explains why); a work item prints it.  Nothing here may printk, allocate, sleep or wait for a lock.
 */
#define LKL_FAULT_EMERG		KERN_EMERG
#define LKL_FAULT_INFO		KERN_INFO
#define LKL_FAULT_ERR		KERN_ERR
#define LKL_FAULT_PRINTK(...)	printk(__VA_ARGS__)
#define LKL_FAULT_PRINTK_CONT(...)	pr_cont(__VA_ARGS__)
#include "fault_log.h"

static struct lkl_fault_ring lkl_fault_ring;
static DEFINE_RAW_SPINLOCK(lkl_fault_lock);

/* The work item: process context, no mm lock held, outside the faulting task's lease hold. */
static void lkl_fault_log_work_fn(struct work_struct *work)
{
	static struct lkl_fault_rec rec;	/* one worker instance at a time (a work item never runs concurrently with itself) */
	unsigned long flags;

	for (;;) {
		int more;

		raw_spin_lock_irqsave(&lkl_fault_lock, flags);
		more = lkl_fault_ring_pop(&lkl_fault_ring, &rec);
		raw_spin_unlock_irqrestore(&lkl_fault_lock, flags);
		if (!more)
			return;
		if (!printk_ratelimit()) {
			raw_spin_lock_irqsave(&lkl_fault_lock, flags);
			__atomic_store_n(&lkl_fault_ring.suppressed, lkl_fault_ring.suppressed + 1, __ATOMIC_RELAXED);	/* under the ring lock; read lock-free by the snapshot */
			raw_spin_unlock_irqrestore(&lkl_fault_lock, flags);
			continue;
		}
		lkl_fault_rec_emit(&rec);
	}
}
static DECLARE_WORK(lkl_fault_log_work, lkl_fault_log_work_fn);

/* The VMA that maps ip: file basename and range, without ever blocking on mmap_lock (print_vma_addr() minus its allocation and sleeping lock). */
static void lkl_fault_rec_vma(struct lkl_fault_rec *rec, unsigned long ip)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;

	if (!mm || !mmap_read_trylock(mm))
		return;
	vma = find_vma(mm, ip);
	if (vma && vma->vm_start <= ip && vma->vm_file) {
		struct name_snapshot name;

		take_dentry_name_snapshot(&name, file_dentry(vma->vm_file));
		strscpy(rec->vma_name, (const char *)name.name.name, sizeof(rec->vma_name));
		release_dentry_name_snapshot(&name);
		rec->vma_start = vma->vm_start;
		rec->vma_len = vma->vm_end - vma->vm_start;
		rec->flags |= LKL_FAULT_F_VMA;
	}
	mmap_read_unlock(mm);
}

static void lkl_ext_user_record_fault(int signal, u64 address, u32 trap_number, u32 error_code)
{
	struct pt_regs *regs = &current->thread.regs;
	struct lkl_fault_rec rec;
	unsigned long flags;
	int stored;

	if (!show_unhandled_signals || !unhandled_signal(current, signal))
		return;
	memset(&rec, 0, sizeof(rec));
	rec.address = address;
	rec.ip = regs->ip;
	rec.sp = regs->sp;
	rec.pid = task_pid_nr(current);
	rec.error = error_code;
	rec.trap = trap_number;
	if (trap_number == 14)
		rec.flags |= LKL_FAULT_F_SEGV;
	if (rec.pid <= 1)
		rec.flags |= LKL_FAULT_F_INIT;
	memcpy(rec.comm, current->comm, sizeof(rec.comm));
	lkl_fault_rec_vma(&rec, regs->ip);
	if (!copy_from_user_nofault(rec.code, (void __user *)(regs->ip - 16), sizeof(rec.code)))
		rec.flags |= LKL_FAULT_F_CODE;
	raw_spin_lock_irqsave(&lkl_fault_lock, flags);
	stored = lkl_fault_ring_push(&lkl_fault_ring, &rec);
	raw_spin_unlock_irqrestore(&lkl_fault_lock, flags);
	if (stored)
		schedule_work(&lkl_fault_log_work);
}

/* A projection MAP the core refused (mm_fault.inc: lease held, projection_lock held): record only, the work item prints (same rules as above). */
void lkl_ext_user_record_map_refused(int error, u32 prot, u64 address)
{
	struct lkl_fault_rec rec;
	unsigned long flags;
	int stored;

	memset(&rec, 0, sizeof(rec));
	rec.flags = LKL_FAULT_F_MAPREF;
	rec.address = address;
	rec.pid = task_pid_nr(current);
	rec.error = (u32)error;
	rec.trap = prot;
	memcpy(rec.comm, current->comm, sizeof(rec.comm));
	raw_spin_lock_irqsave(&lkl_fault_lock, flags);
	stored = lkl_fault_ring_push(&lkl_fault_ring, &rec);
	raw_spin_unlock_irqrestore(&lkl_fault_lock, flags);
	if (stored)
		schedule_work(&lkl_fault_log_work);
}

/* A SIGBUS the fault path is about to deliver (mm_fault.inc, lease held): record only; the work item prints.  `cause` is the errno (-ERANGE/-EOPNOTSUPP/-ENOMEM/-EIO) or 0x10000|VM_FAULT_*;
 * why/vm_flags/pfn are diagnostic detail (0 when there is none). */
void lkl_ext_user_record_sigbus(int cause, u64 address, u32 why, u64 vm_flags, u64 pfn)
{
	struct lkl_fault_rec rec;
	unsigned long flags;
	int stored;

	memset(&rec, 0, sizeof(rec));
	rec.flags = LKL_FAULT_F_SIGBUS;
	rec.address = address;
	rec.pid = task_pid_nr(current);
	rec.error = (u32)cause;
	rec.trap = why;
	rec.ip = vm_flags;
	rec.sp = pfn;
	memcpy(rec.comm, current->comm, sizeof(rec.comm));
	raw_spin_lock_irqsave(&lkl_fault_lock, flags);
	stored = lkl_fault_ring_push(&lkl_fault_ring, &rec);
	raw_spin_unlock_irqrestore(&lkl_fault_lock, flags);
	if (stored)
		schedule_work(&lkl_fault_log_work);
}

/* SNAPSHOT ext-user: reports recorded / dropped (ring full) / ratelimited events (core/entry/snap_kernel.c). */
int lkl_ext_user_fault_log_snapshot(u64 *recorded, u64 *drops, u64 *suppressed)
{
	if (!recorded || !drops || !suppressed)
		return -EINVAL;
	/* Lease-free (SNAPSHOT ext-user): no ring lock, a raw_spin_lock_irqsave flips the global irqs_enabled under the lease holder.  Aligned u64 words, written under the lock. */
	*recorded = __atomic_load_n(&lkl_fault_ring.recorded, __ATOMIC_RELAXED);
	*drops = __atomic_load_n(&lkl_fault_ring.drops, __ATOMIC_RELAXED);
	*suppressed = __atomic_load_n(&lkl_fault_ring.suppressed, __ATOMIC_RELAXED);
	return 0;
}

/* The deferred fault printer may not run before PID 1's fatal signal panics
 * the kernel. Preserve its last recorded cause in the host panic report.
 * A trylock avoids depending on another CPU while panic stops the guest.
 */
void lkl_ext_user_panic_fault_report(void (*emit)(const char *fmt, ...))
{
	struct lkl_fault_rec rec;
	unsigned long flags;
	bool have = false;

	if (!raw_spin_trylock_irqsave(&lkl_fault_lock, flags))
		return;
	if (lkl_fault_ring.head) {
		rec = lkl_fault_ring.rec[(lkl_fault_ring.head - 1) &
					 (LKL_FAULT_LOG_SLOTS - 1u)];
		have = true;
	}
	raw_spin_unlock_irqrestore(&lkl_fault_lock, flags);
	if (have)
		emit("lkl: last external-user fault pid=%u flags=%#x addr=%#llx cause=%d why=%u info=%#llx pfn=%#llx\n",
		     rec.pid, rec.flags, (unsigned long long)rec.address,
		     (int)rec.error, rec.trap, (unsigned long long)rec.ip,
		     (unsigned long long)rec.sp);
}

void lkl_ext_user_set_sync_fault(struct lkl_external_task *task, int signal,
				 int code, u64 address, u32 trap_number,
				 u32 error_code)
{
	if (!task || lkl_ext_user_current_task() != task)
		return;
	current->thread.fault.signal = signal;
	current->thread.fault.code = code;
	current->thread.fault.address = address;
	if (trap_number == 14)
		current->thread.cr2 = address;
	current->thread.fault.trap_number = trap_number;
	current->thread.fault.error_code = error_code;
	current->thread.fault.pending = true;
	lkl_ext_user_record_fault(signal, address, trap_number, error_code);
	force_sig_fault(signal, code, (void __user *)(unsigned long)address);
}
