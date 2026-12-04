/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LKL_EXT_USER_LDT_H
#define _LKL_EXT_USER_LDT_H

#include <linux/sched.h>
#include "../ldt_desc.h"

struct mm_struct;

long lkl_x64_modify_ldt(unsigned long func, unsigned long ptr, unsigned long bytecount, unsigned long a3, unsigned long a4, unsigned long a5);
long lkl_x64_ioperm(unsigned long from, unsigned long num, unsigned long turn_on, unsigned long a3, unsigned long a4, unsigned long a5);
long lkl_x64_iopl(unsigned long level, unsigned long a1, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5);
void lkl_ldt_mm_free(struct mm_struct *mm);
int lkl_ldt_dup(struct mm_struct *oldmm, struct mm_struct *mm);
int lkl_ldt_sync_slow(struct task_struct *task);
int lkl_ldt_sel_check(struct task_struct *task, unsigned int sel, enum lkl_seg_use use, u64 *base);
u64 lkl_ldt_sync_error_count(void);
int lkl_ext_user_ldt_snapshot(u64 *out);
int lkl_ext_user_wine_patch_snapshot(u64 *out);
extern bool lkl_wine_patch;
long lkl_ia32_set_thread_area(unsigned long uptr);
int lkl_tls_clone(struct task_struct *child, unsigned long clone_flags, unsigned long tls_ptr);
u64 lkl_cs_to_linux(u64 cs);
int lkl_cs_from_linux(struct task_struct *task, u64 *cs);
void lkl_ldt_init_native_selectors(struct task_struct *task);
long lkl_ia32_ptrace_thread_area(struct task_struct *task, u32 entry,
			       void __user *address, bool write);
struct pt_regs;
struct lkl_ext_user_segemu;
long lkl_segemu_apply(struct pt_regs *regs, const struct lkl_ext_user_segemu *rq);

/*
 * lkl_wine_patch (docs/KERNEL_LKL_SEGMENT_ABI.md section 14): a patched Wine TEB makes the thread load its own TLS alias into %fs directly, without the
 * #GP the emulation would have answered.  The slot whose alias `sel` is, so Linux's view stays the slot's selector (0x63) exactly as after an emulated
 * load; -1 otherwise (and always without the parameter).
 */
static inline int lkl_wine_alias_slot(const struct thread_struct *thread, unsigned int sel)
{
	int k;

	if (!READ_ONCE(lkl_wine_patch) || !lkl_sel_is_ldt(sel))
		return -1;
	for (k = 0; k < (int)LKL_TLS_ENTRIES; k++)
		if (thread->tls[k] && thread->tls_alias[k] && lkl_ldt_sel_of(thread->tls_alias[k]) == sel)
			return k;
	return -1;
}

/*
 * Register-image import of the running task (every entry): learn the native 64-bit selectors, take the Linux-visible fs/gs selectors, make fs_base/gs_base follow an LDT / TLS
 * selector's descriptor, and bring the native LDT up to date when the mm's table moved.  The common case (no LDT anywhere) is a handful of loads.
 *
 * fs_sel / gs_sel are Linux's view (0, a guest LDT selector, or a TLS selector 0x63 / 0x6b / 0x73); the image carries native selectors (lkl_ldt_export maps one to the other and
 * remembers what it handed out in fs_nat / gs_nat).  A native selector that is not the one last exported was loaded by the program itself and is its new value; the default flat
 * FS / GS of an ELF32 task are Linux's "null / base-driven".
 */
static inline void lkl_ldt_import(struct task_struct *task, const struct lkl_ext_user_regs *regs)
{
	struct thread_struct *thread = &task->thread;

	if (!lkl_sel_is_ldt((unsigned int)regs->cs))
		thread->cs64 = (u16)regs->cs;
	if (!lkl_sel_is_ldt((unsigned int)regs->ss))
		thread->ss64 = (u16)regs->ss;
	if (unlikely(regs->fs != thread->fs_nat)) {
		int k = lkl_wine_alias_slot(thread, (unsigned int)regs->fs);

		thread->fs_nat = (u16)regs->fs;
		if (k >= 0) {
			thread->fs_sel = LKL_LINUX_SEL_TLS(k);
			thread->fs_hint = k + 1;
		/* a program reloading the flat stand-in it read from %fs (stock Wine's set_fs(get_fs())) keeps the slot: the stand-in's base follows the slot's */
		} else if (!(thread->ia32_process && regs->fs == LKL_NATIVE_UFSSEL && lkl_tls_slot_of_sel(thread->fs_sel) >= 0)) {
			thread->fs_sel = thread->ia32_process && regs->fs == LKL_NATIVE_UFSSEL ? 0 : (u16)regs->fs;
		}
	}
	if (unlikely(regs->gs != thread->gs_nat)) {
		thread->gs_nat = (u16)regs->gs;
		if (!(thread->ia32_process && regs->gs == LKL_NATIVE_UGSSEL && lkl_tls_slot_of_sel(thread->gs_sel) >= 0))
			thread->gs_sel = thread->ia32_process && regs->gs == LKL_NATIVE_UGSSEL ? 0 : (u16)regs->gs;
	}
	if (unlikely(READ_ONCE(task->mm->context.ldt_serial) != thread->ldt_applied))
		(void)lkl_ldt_sync_slow(task);
	if (unlikely(thread->fs_sel | thread->gs_sel)) {
		/* The effective base of a non-null selector is its descriptor's: do not trust a native base that may predate it (hosts without FSGSBASE
		 * tracking).  Call AFTER thread->fs_base/gs_base were taken from the image. */
		u64 base;

		if (thread->fs_sel && !lkl_ldt_sel_check(task, thread->fs_sel, LKL_SEG_DATA, &base))
			thread->fs_base = base;
		if (thread->gs_sel && !lkl_ldt_sel_check(task, thread->gs_sel, LKL_SEG_DATA, &base))
			thread->gs_base = base;
	}
}

void lkl_ldt_export_tls(struct task_struct *task, struct lkl_ext_user_regs *out);

/* The image's fs / gs (and bases) for the task's Linux-visible selectors. */
static inline void lkl_ldt_export(struct task_struct *task, struct lkl_ext_user_regs *out)
{
	struct thread_struct *thread = &task->thread;

	if (likely(lkl_tls_slot_of_sel(thread->fs_sel) < 0 && lkl_tls_slot_of_sel(thread->gs_sel) < 0)) {
		out->fs = thread->fs_nat = thread->fs_sel;
		out->gs = thread->gs_nat = thread->gs_sel;
		return;
	}
	lkl_ldt_export_tls(task, out);
}

#endif
