/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_ATOMIC_H
#define _ASM_LKL_ATOMIC_H

#ifndef CONFIG_LKL_SMP
#include <asm-generic/atomic.h>
#else
#include <linux/compiler.h>
#include <linux/types.h>
#include <asm/cmpxchg.h>

#define ATOMIC64_INIT(i) { (i) }

/* Aligned loads/stores are atomic on x86-64; the RMWs are fully ordered. */
static __always_inline int arch_atomic_read(const atomic_t *v)
{
	return READ_ONCE(v->counter);
}

static __always_inline void arch_atomic_set(atomic_t *v, int i)
{
	WRITE_ONCE(v->counter, i);
}

static __always_inline s64 arch_atomic64_read(const atomic64_t *v)
{
	return READ_ONCE(v->counter);
}

static __always_inline void arch_atomic64_set(atomic64_t *v, s64 i)
{
	WRITE_ONCE(v->counter, i);
}

#define __LKL_ATOMIC_OP(prefix, atype, type, op)			\
static __always_inline void prefix##_##op(type i, atype *v)	\
{									\
	(void)__atomic_fetch_##op(&v->counter, i, __ATOMIC_SEQ_CST);	\
}									\
static __always_inline type prefix##_fetch_##op(type i, atype *v)	\
{									\
	return __atomic_fetch_##op(&v->counter, i, __ATOMIC_SEQ_CST);	\
}

#define __LKL_ATOMIC_OPS(op)					\
	__LKL_ATOMIC_OP(arch_atomic, atomic_t, int, op)		\
	__LKL_ATOMIC_OP(arch_atomic64, atomic64_t, s64, op)

__LKL_ATOMIC_OPS(add)
__LKL_ATOMIC_OPS(sub)
__LKL_ATOMIC_OPS(and)
__LKL_ATOMIC_OPS(or)
__LKL_ATOMIC_OPS(xor)

#undef __LKL_ATOMIC_OPS
#undef __LKL_ATOMIC_OP

#define __LKL_ATOMIC_RETURN(prefix, atype, type, op)		\
static __always_inline type prefix##_##op##_return(type i, atype *v) \
{									\
	return __atomic_##op##_fetch(&v->counter, i, __ATOMIC_SEQ_CST);	\
}

__LKL_ATOMIC_RETURN(arch_atomic, atomic_t, int, add)
__LKL_ATOMIC_RETURN(arch_atomic, atomic_t, int, sub)
__LKL_ATOMIC_RETURN(arch_atomic64, atomic64_t, s64, add)
__LKL_ATOMIC_RETURN(arch_atomic64, atomic64_t, s64, sub)

#undef __LKL_ATOMIC_RETURN

/* Tell the generic fallbacks which primitives the architecture supplies. */
#define arch_atomic_add_return		arch_atomic_add_return
#define arch_atomic_sub_return		arch_atomic_sub_return
#define arch_atomic_fetch_add		arch_atomic_fetch_add
#define arch_atomic_fetch_sub		arch_atomic_fetch_sub
#define arch_atomic_fetch_and		arch_atomic_fetch_and
#define arch_atomic_fetch_or		arch_atomic_fetch_or
#define arch_atomic_fetch_xor		arch_atomic_fetch_xor
#define arch_atomic64_add_return	arch_atomic64_add_return
#define arch_atomic64_sub_return	arch_atomic64_sub_return
#define arch_atomic64_fetch_add		arch_atomic64_fetch_add
#define arch_atomic64_fetch_sub		arch_atomic64_fetch_sub
#define arch_atomic64_fetch_and		arch_atomic64_fetch_and
#define arch_atomic64_fetch_or		arch_atomic64_fetch_or
#define arch_atomic64_fetch_xor		arch_atomic64_fetch_xor

#endif /* CONFIG_LKL_SMP */
#endif /* _ASM_LKL_ATOMIC_H */
