/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_LKL_VDSO_CLOCKSOURCE_H
#define __ASM_LKL_VDSO_CLOCKSOURCE_H

/*
 * LKL's clocksource returns host monotonic nanoseconds, not raw TSC cycles.
 * The external vDSO therefore uses its own calibrated TSC-to-nanosecond
 * mapping instead of claiming VDSO_CLOCKMODE_TSC.
 */
#define VDSO_ARCH_CLOCKMODES VDSO_CLOCKMODE_LKL_TSC

#endif /* __ASM_LKL_VDSO_CLOCKSOURCE_H */
