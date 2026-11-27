/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_LKL_VDSO_VSYSCALL_H
#define __ASM_LKL_VDSO_VSYSCALL_H

#ifndef __ASSEMBLY__
#include <linux/compiler.h>

struct timekeeper;
struct vdso_data;

extern struct vdso_data *lkl_vdso_data;
void lkl_vdso_update_vsyscall(struct vdso_data *vdata,
			      struct timekeeper *tk);

#define __arch_get_k_vdso_data lkl_arch_get_k_vdso_data
static __always_inline struct vdso_data *lkl_arch_get_k_vdso_data(void)
{
	return READ_ONCE(lkl_vdso_data);
}

#define __arch_update_vsyscall lkl_arch_update_vsyscall
static __always_inline void lkl_arch_update_vsyscall(struct vdso_data *vdata,
					      struct timekeeper *tk)
{
	lkl_vdso_update_vsyscall(vdata, tk);
}

#include <asm-generic/vdso/vsyscall.h>
#endif

#endif /* __ASM_LKL_VDSO_VSYSCALL_H */
