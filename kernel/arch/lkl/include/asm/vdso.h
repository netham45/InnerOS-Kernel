/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_VDSO_H
#define _ASM_LKL_VDSO_H

#include <asm/page_types.h>
#ifndef __ASSEMBLY__
#include <linux/cache.h>
#include <linux/init.h>
#include <linux/types.h>
#endif

#ifndef __ASSEMBLY__
struct linux_binprm;
struct vdso_data;
struct lkl_external_task;
struct vdso_image {
	void *data;
	unsigned long size;
	unsigned long alt, alt_len;
	unsigned long extable_base, extable_len;
	const void *extable;
	long sym_vvar_start;
	long sym_vvar_page;
	long sym_pvclock_page;
	long sym_hvclock_page;
	long sym_timens_page;
	long sym_VDSO32_NOTE_MASK;
	long sym___kernel_sigreturn;
	long sym___kernel_rt_sigreturn;
	long sym___kernel_vsyscall;
	long sym_int80_landing_pad;
	long sym_vdso32_sigreturn_landing_pad;
	long sym_vdso32_rt_sigreturn_landing_pad;
};

extern const struct vdso_image vdso_image_64;
extern const struct vdso_image vdso_image_32;
int __init init_vdso_image(const struct vdso_image *image);
int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp);
int __init lkl_vdso_time_init(void);
#ifdef CONFIG_COMPAT
void lkl_vdso32_set_native_cs(unsigned int selector);
#endif
/* Owner-only, lease-free. Zero when the task has no enabled bridge. */
unsigned long lkl_ext_user_vdso32_entry(struct lkl_external_task *task,
				      unsigned int *cs32);
/* Host monotonic ns from the calibrated TSC; false before calibration. */
bool lkl_tsc_time_ns(u64 *ns);
u64 lkl_tsc_cycles_to_ns(u64 cycles);
struct vdso_data *arch_get_vdso_data(void *vvar_page);
#endif

#endif /* _ASM_LKL_VDSO_H */
