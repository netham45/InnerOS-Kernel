/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_LKL_VDSO_GETTIMEOFDAY_H
#define __ASM_LKL_VDSO_GETTIMEOFDAY_H

#ifndef __ASSEMBLY__
#include <linux/compiler.h>
#include <linux/types.h>
#include <uapi/linux/time.h>
#include <asm/vvar.h>

#define __vdso_data VVAR(_vdso_data)
#define __timens_vdso_data TIMENS(_vdso_data)
#define VDSO_HAS_TIME 1
#define VDSO_HAS_CLOCK_GETRES 1

#ifdef BUILD_VDSO32
static __always_inline long lkl_vdso32_syscall(unsigned long nr,
					      unsigned long arg0, void *arg1)
{
	long ret;

	asm volatile("call __lkl_vdso32_syscall" : "=a" (ret)
		     : "0" (nr), "b" (arg0), "c" (arg1) : "memory", "cc");
	return ret;
}

static __always_inline long
clock_gettime_fallback(clockid_t clock, struct __kernel_timespec *ts)
{
	return lkl_vdso32_syscall(403, clock, ts);
}

static __always_inline long
clock_gettime32_fallback(clockid_t clock, struct old_timespec32 *ts)
{
	return lkl_vdso32_syscall(265, clock, ts);
}

static __always_inline long
gettimeofday_fallback(struct __kernel_old_timeval *tv, struct timezone *tz)
{
	return lkl_vdso32_syscall(78, (unsigned long)tv, tz);
}

static __always_inline long
clock_getres_fallback(clockid_t clock, struct __kernel_timespec *ts)
{
	return lkl_vdso32_syscall(406, clock, ts);
}

static __always_inline long
clock_getres32_fallback(clockid_t clock, struct old_timespec32 *ts)
{
	return lkl_vdso32_syscall(266, clock, ts);
}
#else
static __always_inline long
clock_gettime_fallback(clockid_t clock, struct __kernel_timespec *ts)
{
	long ret;

	asm volatile("syscall" : "=a" (ret), "=m" (*ts) :
		     "0" (228L), "D" ((long)clock), "S" (ts) :
		     "rcx", "r11", "memory");
	return ret;
}

static __always_inline long
gettimeofday_fallback(struct __kernel_old_timeval *tv, struct timezone *tz)
{
	long ret;

	asm volatile("syscall" : "=a" (ret) :
		     "0" (96L), "D" (tv), "S" (tz) :
		     "rcx", "r11", "memory");
	return ret;
}

static __always_inline long
clock_getres_fallback(clockid_t clock, struct __kernel_timespec *ts)
{
	long ret;

	asm volatile("syscall" : "=a" (ret), "=m" (*ts) :
		     "0" (229L), "D" ((long)clock), "S" (ts) :
		     "rcx", "r11", "memory");
	return ret;
}
#endif

#ifndef LKL_VDSO_RDTSC_HOOK
static __always_inline u64 lkl_vdso_rdtsc(void)
{
	u32 low, high;

	asm volatile("lfence; rdtsc" : "=a" (low), "=d" (high) :: "memory");
	return ((u64)high << 32) | low;
}
#endif	/* LKL_VDSO_RDTSC_HOOK: only tests/core_vec_fast_ref.c defines it (deterministic TSC for the equivalence test) */

static __always_inline u64 lkl_vdso_mul_shift(u64 value, u32 mult, u32 shift)
{
#ifdef BUILD_VDSO32
	/* i386 cannot use mulq. Carry the low product into the high product
	 * before shifting, just as the 64-bit reader carries the full product. */
	u64 lo = (u64)(u32)value * mult;
	u64 hi = (value >> 32) * mult + (lo >> 32);
	u64 low = (hi << 32) | (u32)lo;

	return shift ? (low >> shift) | ((hi >> 32) << (64 - shift)) : low;
#else
	u64 low, high;

	asm("mulq %3" : "=a" (low), "=d" (high) : "a" (value),
	    "r" ((u64)mult));
	if (!shift)
		return low;
	return (low >> shift) | (high << (64 - shift));
#endif
}

static __always_inline u64
__arch_get_hw_counter(s32 clock_mode, const struct vdso_data *vd)
{
	const struct arch_vdso_data *arch = &vd->arch_data;
	u64 now, base;

	if (unlikely(clock_mode != VDSO_CLOCKMODE_LKL_TSC))
		return ~0ULL;
	now = lkl_vdso_rdtsc();
	base = READ_ONCE(arch->tsc_base);
	/* A host CPU's TSC may lag the CPU which published this vvar line. */
	if (unlikely(now < base))
		return READ_ONCE(arch->ns_base);
	return READ_ONCE(arch->ns_base) +
		lkl_vdso_mul_shift(now - base, READ_ONCE(arch->tsc_mult),
				   READ_ONCE(arch->tsc_shift));
}

/* Like x86's vdso_calc_ns: a slightly lagging TSC must not turn the
 * clocksource's unsigned delta into a multi-minute time jump. */
static __always_inline u64
lkl_vdso_calc_ns(const struct vdso_data *vd, u64 cycles, u64 base)
{
	u64 last = READ_ONCE(vd->cycle_last);
	u64 delta;

	if (unlikely(cycles < last))
		return base >> READ_ONCE(vd->shift);
	delta = (cycles - last) & READ_ONCE(vd->mask);
#ifdef CONFIG_GENERIC_VDSO_OVERFLOW_PROTECT
	if (unlikely(delta >= READ_ONCE(vd->max_cycles)))
		return mul_u64_u32_add_u64_shr(delta, READ_ONCE(vd->mult),
					       base, READ_ONCE(vd->shift));
#endif
	return ((delta * READ_ONCE(vd->mult)) + base) >> READ_ONCE(vd->shift);
}
#define vdso_calc_ns lkl_vdso_calc_ns

static __always_inline const struct vdso_data *__arch_get_vdso_data(void)
{
	return __vdso_data;
}

#ifdef CONFIG_TIME_NS
static __always_inline const struct vdso_data *
__arch_get_timens_vdso_data(const struct vdso_data *vd)
{
	return __timens_vdso_data;
}
#endif

static __always_inline bool lkl_vdso_clocksource_ok(const struct vdso_data *vd)
{
	return vd->clock_mode == VDSO_CLOCKMODE_LKL_TSC;
}
#define vdso_clocksource_ok lkl_vdso_clocksource_ok

static __always_inline bool lkl_vdso_cycles_ok(u64 cycles)
{
	return cycles != ~0ULL;
}
#define vdso_cycles_ok lkl_vdso_cycles_ok

#endif /* !__ASSEMBLY__ */
#endif /* __ASM_LKL_VDSO_GETTIMEOFDAY_H */
