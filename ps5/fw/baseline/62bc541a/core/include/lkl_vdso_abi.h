/*
 * lkl_vdso_abi.h - the Linux vDSO data page as the core's raw time fast path reads it.
 *
 * `struct lkl_vdso_data` mirrors `struct vdso_data` (include/vdso/datapage.h, Linux 6.12, CONFIG_GENERIC_VDSO_OVERFLOW_PROTECT
 * off) with LKL's `struct arch_vdso_data` (kernel/arch/lkl/include/asm/vdso/data.h).  Two records (CS_HRES_COARSE, CS_RAW) sit
 * at offset 128 of the canonical vvar page; a time-namespaced task maps a private page (seq 1, clock_mode TIMENS, per-clock
 * offsets) at vvar page 0 and the canonical page at vvar page 3.
 *
 * Owner: HostOps.  The layout is asserted against the real structures when the kernel side is built
 * (kernel/arch/lkl/kernel/ext_user/fast.c) and when the host test is built against the generic vDSO source
 * (tests/core_vec_fast_host.c): drift breaks a build, never a clock.
 */
#ifndef LKL_VDSO_ABI_H
#define LKL_VDSO_ABI_H

#include "lkl_core_abi.h"

#define LKL_VDSO_BASES            12      /* CLOCK_TAI + 1 */
#define LKL_VDSO_CS_HRES_COARSE   0
#define LKL_VDSO_CS_RAW           1
#define LKL_VDSO_CS_BASES         2
#define LKL_VDSO_MAX_CLOCKS       16

#define LKL_VDSO_CLOCKMODE_NONE   0
#define LKL_VDSO_CLOCKMODE_LKL_TSC 1      /* VDSO_CLOCKMODE_LKL_TSC (asm/vdso/clocksource.h) */
#define LKL_VDSO_CLOCKMODE_TIMENS 0x7fffffff

/* Linux clock ids the vDSO serves directly (the masks of include/vdso/datapage.h). */
#define LKL_CLOCK_REALTIME         0
#define LKL_CLOCK_MONOTONIC        1
#define LKL_CLOCK_MONOTONIC_RAW    4
#define LKL_CLOCK_REALTIME_COARSE  5
#define LKL_CLOCK_MONOTONIC_COARSE 6
#define LKL_CLOCK_BOOTTIME         7
#define LKL_CLOCK_TAI              11

struct lkl_vdso_timestamp {             /* basetime[clock]; also timens_offset {sec, nsec} (signed) in a TIMENS record */
    lkl_u64 sec;
    lkl_u64 nsec;
};

struct lkl_vdso_data {
    lkl_u32 seq;
    lkl_s32 clock_mode;
    lkl_u64 cycle_last;
    lkl_u64 mask;
    lkl_u32 mult;
    lkl_u32 shift;
    struct lkl_vdso_timestamp basetime[LKL_VDSO_BASES];     /* union with offset[] */
    lkl_s32 tz_minuteswest;
    lkl_s32 tz_dsttime;
    lkl_u32 hrtimer_res;
    lkl_u32 unused;
    /* struct arch_vdso_data (LKL) */
    lkl_u64 tsc_base;
    lkl_u64 ns_base;
    lkl_u32 tsc_mult;
    lkl_u32 tsc_shift;
    lkl_u32 cpu;
    lkl_u32 node;
};
_Static_assert(sizeof(struct lkl_vdso_data) == 272, "struct vdso_data + LKL arch data");
_Static_assert(__builtin_offsetof(struct lkl_vdso_data, basetime) == 32, "basetime");
_Static_assert(__builtin_offsetof(struct lkl_vdso_data, tz_minuteswest) == 224, "tz");
_Static_assert(__builtin_offsetof(struct lkl_vdso_data, tsc_base) == 240, "arch_data");

/* What lkl_external_task_fast_bind() returns (kernel/arch/lkl/kernel/ext_user/fast.c).  The pointers are the kernel virtual
 * addresses of the two-record arrays; valid while the task is bound and the Linux kernel is alive. */
struct lkl_fast_bind {
    const struct lkl_vdso_data *vd;     /* the page the task's vvar page 0 shows: canonical, or its TIMENS page */
    const struct lkl_vdso_data *real;   /* the canonical page (vvar page 3 of a namespaced task) */
    lkl_u32 low_res_nsec;               /* LOW_RES_NSEC (TICK_NSEC) for coarse clock_getres */
    lkl_u32 pad;
};

#endif /* LKL_VDSO_ABI_H */
