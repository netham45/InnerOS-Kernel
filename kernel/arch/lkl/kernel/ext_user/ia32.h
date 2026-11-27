/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LKL_EXT_IA32_H
#define LKL_EXT_IA32_H
#include <linux/types.h>
struct task_struct;
struct pt_regs;
struct ksignal;
long lkl_ia32_invoke(struct pt_regs *regs, unsigned long nr);
long lkl_ia32_sigreturn(void);
long lkl_ia32_rt_sigreturn(void);
long lkl_ia32_get_thread_area(unsigned long uptr);
int lkl_ia32_clone_tls(struct task_struct *task, unsigned long uptr);
int lkl_ia32_setup_signal(struct ksignal *ksig, struct pt_regs *regs);
int lkl_ia32_fpu_begin(void);
unsigned long lkl_ia32_fpu_size(void);
int lkl_ia32_fpu_save(unsigned long fx_address);
bool lkl_ia32_fpu_restore(unsigned long address);
int lkl_ia32_fpu_clear(void);
int lkl_ia32_fpregs_read(struct task_struct *task, void *out);
int lkl_ia32_fpregs_write(struct task_struct *task, const void *in);
#endif
