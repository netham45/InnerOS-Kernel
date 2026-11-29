/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_CMPXCHG_H
#define _ASM_LKL_CMPXCHG_H

#ifndef CONFIG_LKL_SMP
#include <asm-generic/cmpxchg.h>
#else
#include <linux/build_bug.h>
#include <linux/types.h>

/* Naturally aligned x86-64 exchanges need no LKL token or IRQ state. */
#define __lkl_check_xchg_size(ptr)					\
	BUILD_BUG_ON(sizeof(*(ptr)) != 1 && sizeof(*(ptr)) != 2 &&	\
		     sizeof(*(ptr)) != 4 && sizeof(*(ptr)) != 8)

/* Strip top-level qualifiers while preserving integer and pointer types. */
#define __lkl_xchg_type(ptr) typeof((typeof(*(ptr)))0)

#define arch_xchg(ptr, val)						\
({									\
	__lkl_check_xchg_size(ptr);					\
	__atomic_exchange_n((ptr), (val), __ATOMIC_SEQ_CST);		\
})

#define arch_cmpxchg(ptr, old, new)					\
({									\
	__lkl_xchg_type(ptr) __lkl_old = (old);				\
	__lkl_check_xchg_size(ptr);					\
	__atomic_compare_exchange_n((ptr), &__lkl_old, (new), false,	\
				    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);	\
	__lkl_old;							\
})

#define arch_try_cmpxchg(ptr, oldp, new)				\
({									\
	__lkl_check_xchg_size(ptr);					\
	__atomic_compare_exchange_n((ptr), (__lkl_xchg_type(ptr) *)(oldp), \
				    (new), false, __ATOMIC_SEQ_CST,	\
				    __ATOMIC_SEQ_CST);			\
})

#define arch_cmpxchg64(ptr, old, new)					\
({									\
	BUILD_BUG_ON(sizeof(*(ptr)) != 8);				\
	arch_cmpxchg((ptr), (old), (new));				\
})

#define arch_try_cmpxchg64(ptr, oldp, new)				\
({									\
	BUILD_BUG_ON(sizeof(*(ptr)) != 8);				\
	arch_try_cmpxchg((ptr), (oldp), (new));				\
})

#define arch_cmpxchg_local	arch_cmpxchg
#define arch_cmpxchg64_local	arch_cmpxchg64
#define arch_try_cmpxchg_local	arch_try_cmpxchg
#define arch_try_cmpxchg64_local arch_try_cmpxchg64

#endif /* CONFIG_LKL_SMP */
#endif /* _ASM_LKL_CMPXCHG_H */
