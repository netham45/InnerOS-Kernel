/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_UACCESS_H
#define _ASM_LKL_UACCESS_H


#include <linux/types.h>
#include <linux/unaligned.h>
#include <asm/ext_user.h>
#include <asm/page.h>

/* Keep uaccess in the same guest VA window as TASK_SIZE and projection. */
static __always_inline bool
lkl_ext_user_addr_limit_ok(unsigned long address, unsigned long size,
			   unsigned long limit)
{
	return size <= limit && address <= limit - size;
}

static __always_inline int
lkl_ext_user_access_ok(const void __user *ptr, unsigned long size)
{
	unsigned long address = (unsigned long)ptr;

	/* Preserve flat LKL's historical wrapping-range rejection. */
	if (!lkl_ext_user_uaccess()) {
		if (lkl_ext_user_raw_pointer_forbidden())
			return 0;
		return address <= ~0UL - size;
	}

	return lkl_ext_user_addr_limit_ok(address, size, lkl_ext_user_task_size());
}

#define __access_ok lkl_ext_user_access_ok

unsigned long raw_copy_from_user(void *to, const void __user *from,
				 unsigned long n);
unsigned long raw_copy_to_user(void __user *to, const void *from,
			       unsigned long n);
unsigned long __clear_user(void __user *to, unsigned long n);
int lkl_get_user_fn(size_t size, const void __user *from, void *to);
int lkl_put_user_fn(size_t size, void __user *to, const void *from);

#define __clear_user __clear_user
#define __get_user_fn(sz, u, k) lkl_get_user_fn((sz), (u), (k))
#define __put_user_fn(sz, u, k) lkl_put_user_fn((sz), (u), (k))
#define INLINE_COPY_FROM_USER
#define INLINE_COPY_TO_USER

#include <asm-generic/uaccess.h>

/* Flat LKL kernel addresses cannot fault independently of the host process. */
#define __get_kernel_nofault(dst, src, type, err_label)			\
do {									\
	*((type *)(dst)) = get_unaligned((type *)(src));			\
	if (0)								\
		goto err_label;						\
} while (0)

#define __put_kernel_nofault(dst, src, type, err_label)			\
do {									\
	put_unaligned(*((type *)(src)), (type *)(dst));			\
	if (0)								\
		goto err_label;						\
} while (0)


#endif /* _ASM_LKL_UACCESS_H */
