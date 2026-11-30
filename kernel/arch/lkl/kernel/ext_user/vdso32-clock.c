// SPDX-License-Identifier: GPL-2.0-only
/* Use the upstream i386 entry points with the same vvar as the 64-bit vDSO. */
#include "vdso-clock.c"

_Static_assert(sizeof(struct vdso_data) == 272, "shared vvar stride");
_Static_assert(__builtin_offsetof(struct vdso_data, basetime) == 32,
	       "shared vvar basetime offset");
_Static_assert(__builtin_offsetof(struct vdso_data, arch_data) == 240,
	       "shared vvar clocksource offset");
_Static_assert(sizeof(struct __kernel_old_timeval) == 8, "i386 timeval ABI");
_Static_assert(sizeof(__kernel_old_time_t) == 4, "i386 time ABI");
