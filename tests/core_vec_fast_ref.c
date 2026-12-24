/*
 * core_vec_fast_ref.c - the REFERENCE for tests/core_vec_fast_host.c: Linux's generic vDSO (kernel/lib/vdso/gettimeofday.c, over the
 * pinned LKL source tree) with LKL's own arch header (kernel/arch/lkl/include/asm/vdso/gettimeofday.h), compiled in user space with a
 * controllable TSC and with the syscall fallbacks turned into a sentinel.  The core's port (core/vec/vec_fast_calc.h) must agree
 * with it exactly wherever it answers, and may only refuse where this reference would take the syscall fallback or retry.
 *
 * Built with -nostdinc against the kernel's include/ and include/uapi/ (LKL_KERNEL_SRC) plus tests/vdso_ref_shim/.
 */
#define LKL_VDSO_RDTSC_HOOK 1
#define BUILD_VDSO 1
#include <linux/types.h>
#include <linux/compiler.h>
#include <uapi/linux/time.h>

/* ---- deterministic TSC (the hook LKL's arch header offers to this test only) ---- */
static u64 (*ref_tsc_fn)(void);
static __always_inline u64 lkl_vdso_rdtsc(void) { return ref_tsc_fn(); }

/* ---- the arch header (pulled in by vdso/datapage.h), its syscall fallbacks renamed out of the way ---- */
#define clock_gettime_fallback lkl_arch_real_clock_gettime_fallback
#define gettimeofday_fallback  lkl_arch_real_gettimeofday_fallback
#define clock_getres_fallback  lkl_arch_real_clock_getres_fallback
#include <vdso/datapage.h>
#include <vdso/helpers.h>
#undef clock_gettime_fallback
#undef gettimeofday_fallback
#undef clock_getres_fallback

#define REF_FALLBACK (-9999L)
static __always_inline long clock_gettime_fallback(clockid_t clock, struct __kernel_timespec *ts) { (void)clock; (void)ts; return REF_FALLBACK; }
static __always_inline long gettimeofday_fallback(struct __kernel_old_timeval *tv, struct timezone *tz) { (void)tv; (void)tz; return REF_FALLBACK; }
static __always_inline long clock_getres_fallback(clockid_t clock, struct __kernel_timespec *ts) { (void)clock; (void)ts; return REF_FALLBACK; }

/* The vvar symbols the arch header names; the canonical copy doubles as the "timens" (real) page a namespaced task sees. */
struct vdso_data vvar__vdso_data[CS_BASES];
struct vdso_data timens__vdso_data[CS_BASES];

#include <../lib/vdso/gettimeofday.c>

/* Layout the core mirrors (core/include/lkl_vdso_abi.h). */
_Static_assert(sizeof(struct vdso_data) == 272, "struct vdso_data");
_Static_assert(__builtin_offsetof(struct vdso_data, seq) == 0 && __builtin_offsetof(struct vdso_data, clock_mode) == 4, "seq/mode");
_Static_assert(__builtin_offsetof(struct vdso_data, cycle_last) == 8 && __builtin_offsetof(struct vdso_data, mask) == 16, "cycle_last/mask");
_Static_assert(__builtin_offsetof(struct vdso_data, mult) == 24 && __builtin_offsetof(struct vdso_data, shift) == 28, "mult/shift");
_Static_assert(__builtin_offsetof(struct vdso_data, basetime) == 32 && sizeof(struct vdso_timestamp) == 16, "basetime");
_Static_assert(__builtin_offsetof(struct vdso_data, tz_minuteswest) == 224 && __builtin_offsetof(struct vdso_data, hrtimer_res) == 232, "tz/res");
_Static_assert(__builtin_offsetof(struct vdso_data, arch_data) == 240, "arch_data");
_Static_assert(sizeof(struct arch_vdso_data) == 32 && __builtin_offsetof(struct arch_vdso_data, cpu) == 24, "arch_vdso_data");
_Static_assert(VDSO_CLOCKMODE_LKL_TSC == 1 && VDSO_CLOCKMODE_TIMENS == 0x7fffffff, "clock modes");
_Static_assert(VDSO_BASES == 12 && CS_BASES == 2 && MAX_CLOCKS == 16, "bases");

int ref_low_res_nsec(void) { return (int)LOW_RES_NSEC; }
void ref_set_tsc(u64 (*fn)(void)) { ref_tsc_fn = fn; }

static void use_real(const void *real) { __builtin_memcpy(timens__vdso_data, real, sizeof(timens__vdso_data)); }

/* 0 = served, 1 = the vDSO would take the syscall fallback. */
int ref_clock_gettime(const void *vd, const void *real, int clock, long long *sec, long long *nsec)
{
    struct __kernel_timespec ts;
    long r;

    use_real(real);
    r = __cvdso_clock_gettime_data(vd, clock, &ts);
    if (r == REF_FALLBACK)
        return 1;
    *sec = ts.tv_sec;
    *nsec = ts.tv_nsec;
    return 0;
}

int ref_gettimeofday(const void *vd, const void *real, int want_tv, int want_tz, long long *sec, long long *usec, int *minw, int *dst)
{
    struct __kernel_old_timeval tv = { 0, 0 };
    struct timezone tz = { 0, 0 };
    long r;

    use_real(real);
    r = __cvdso_gettimeofday_data(vd, want_tv ? &tv : NULL, want_tz ? &tz : NULL);
    if (r == REF_FALLBACK)
        return 1;
    *sec = tv.tv_sec;
    *usec = tv.tv_usec;
    *minw = tz.tz_minuteswest;
    *dst = tz.tz_dsttime;
    return 0;
}

long long ref_time(const void *vd, const void *real)
{
    use_real(real);
    return __cvdso_time_data(vd, NULL);
}

int ref_clock_getres(const void *vd, const void *real, int clock, unsigned long long *ns)
{
    struct __kernel_timespec ts = { 0, 0 };
    long r;

    use_real(real);
    r = __cvdso_clock_getres_data(vd, clock, &ts);
    if (r == REF_FALLBACK)
        return 1;
    *ns = ts.tv_nsec;
    return 0;
}

unsigned ref_getcpu_cpu(const void *vd) { return ((const struct vdso_data *)vd)[CS_HRES_COARSE].arch_data.cpu; }
unsigned ref_getcpu_node(const void *vd) { return ((const struct vdso_data *)vd)[CS_HRES_COARSE].arch_data.node; }
