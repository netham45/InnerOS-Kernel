/*
 * ps5_ad_fpu.c - see ps5_ad_fpu.h and docs/ps5_ad/fpu.md.  Position independent, no libc, no kernel call except through `struct ps5_ad_fpu_raw`.
 * Never sleeps (Sony's entries only enter a critical section); stack use: one 512-byte private image plus one 32-byte native FPU environment.
 */
#include "ps5_ad_fpu.h"
#include "ps5_fw.h"
#include "lkl_kimports.h"
#include "lkl_keep.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;

typedef ps5_u64 __attribute__((may_alias)) ps5_u64a;

static struct ps5_ad_fpu_raw raw;
static struct ps5_ad_fpu_stats stats;

static ps5_u64 rdle(const char *p, int n);

/* Bounded trace: first eight operations, then real live-state mismatches.
 * Sony's native helper samples MXCSR without FP/SIMD instructions in the blob. */
#define FPU_TRACE_MAX 128u
#define FPU_TRACE_INITIAL 8u
static unsigned trace_lines;
#ifdef LKL_SMP
static unsigned trace_busy;
#endif
static unsigned trace_follow;
static void *trace_td;
static ps5_u32 image_mxcsr(const void *p);
#ifdef PS5_HOST_TEST
static int trace_enabled;
extern void *ps5_host_fpu_owner(void) __attribute__((weak));
/* The owner hook is provided by the host model; native uses gs:0x10. */
void ps5_ad_fpu_trace_enable(int enabled) { trace_enabled = enabled; }
#else
#define trace_enabled 1
#endif

/* The ordinary getter uses one native environment read even without tracing. */
static int fpu_trace_wanted(void)
{
    return trace_enabled && __atomic_load_n(&trace_lines, __ATOMIC_RELAXED) < FPU_TRACE_MAX;
}

static void *fpu_owner(void)
{
#ifdef PS5_HOST_TEST
    return ps5_host_fpu_owner ? ps5_host_fpu_owner() : 0;
#else
    void *td;
    __asm__ volatile("movq %%gs:0x10, %0" : "=r"(td));
    return td;
#endif
}

/* Native 0xac11d0 writes fnstenv to 28 bytes, stmxcsr at +0x1c,
 * then reloads the original control word. Call only for the live owner
 * under critical_enter; unlike fpugetregs it cannot gap-fill the save area. */
static ps5_u32 fpu_live_mxcsr(void)
{
    ps5_u32 env[8];

    (void)raw.env_mxcsr(env);
    return env[7];
}

static ps5_u32 image_mxcsr(const void *p)
{
    const ps5_u8 *s = (const ps5_u8 *)p + ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF);
    return (ps5_u32)s[0] | (ps5_u32)s[1] << 8 | (ps5_u32)s[2] << 16 | (ps5_u32)s[3] << 24;
}

static void image_set_mxcsr(void *p, ps5_u32 mxcsr)
{
    ps5_u8 *s = (ps5_u8 *)p + ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF);

    s[0] = (ps5_u8)mxcsr;
    s[1] = (ps5_u8)(mxcsr >> 8);
    s[2] = (ps5_u8)(mxcsr >> 16);
    s[3] = (ps5_u8)(mxcsr >> 24);
}

/* No lock held when logging.  The global line cap is atomic; an armed native
 * thread's next calls are followed even if unrelated threads enter meanwhile. */
static unsigned fpu_trace_claim(void *td, ps5_u32 live, int owned, int mismatch)
{
#ifdef LKL_SMP
    unsigned n, result = 0;

    if (!trace_enabled || __atomic_exchange_n(&trace_busy, 1, __ATOMIC_ACQUIRE))
        return 0;
    n = __atomic_load_n(&trace_lines, __ATOMIC_RELAXED);
    if (n >= FPU_TRACE_MAX)
        goto out;
    if (mismatch || (owned && live != ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT) &&
                                live != ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_EXTENDED))) {
        trace_td = td;
        trace_follow = 6;
    } else if (td == trace_td && trace_follow) {
        trace_follow--;
    } else if (n >= FPU_TRACE_INITIAL) {
        goto out;
    }
    result = n + 1;
    __atomic_store_n(&trace_lines, result, __ATOMIC_RELAXED);
out:
    __atomic_store_n(&trace_busy, 0, __ATOMIC_RELEASE);
    return result;
#else
    unsigned n, remaining;

    if (!trace_enabled)
        return 0;
    n = __atomic_load_n(&trace_lines, __ATOMIC_RELAXED);
    if (n >= FPU_TRACE_MAX)
        return 0;
    remaining = __atomic_load_n(&trace_follow, __ATOMIC_RELAXED);
    if (mismatch || (owned && live != ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_DEFAULT) &&
                                live != ps5_fw(PS5_FW_PS5_CONST_NATIVE_MXCSR_EXTENDED))) {
        __atomic_store_n(&trace_td, td, __ATOMIC_RELAXED);
        __atomic_store_n(&trace_follow, 6u, __ATOMIC_RELAXED);
    } else if (td == __atomic_load_n(&trace_td, __ATOMIC_RELAXED) && remaining) {
        __atomic_fetch_sub(&trace_follow, 1u, __ATOMIC_RELAXED);
    } else if (n >= FPU_TRACE_INITIAL) {
        return 0;
    }
    n = __atomic_fetch_add(&trace_lines, 1u, __ATOMIC_RELAXED);
    return n < FPU_TRACE_MAX ? n + 1 : 0;
#endif
}

void ps5_ad_fpu_bind(const struct ps5_bases *b)
{
    raw.fpugetregs = (int (*)(void *))ps5_fw_text(PS5_FW_KIMPORTS_FPUGETREGS, b);
    raw.fpusetregs = (int (*)(void *, const void *, const void *, ps5_u64))ps5_fw_text(PS5_FW_KIMPORTS_FPUSETREGS, b);
    raw.user_save_td = (void *(*)(void *))ps5_fw_text(PS5_FW_PS5_FUNC_AD_FPU_USER_SAVE_TD, b);
    raw.critical_enter = (void (*)(void))ps5_fw_text(PS5_FW_KIMPORTS_CRITICAL_ENTER, b);
    raw.critical_exit = (void (*)(void))ps5_fw_text(PS5_FW_KIMPORTS_CRITICAL_EXIT, b);
    raw.env_mxcsr = (int (*)(void *))ps5_fw_text(PS5_FW_PS5_FUNC_AD_FPU_ENV_MXCSR, b);
    raw.xsave_enabled = (const volatile ps5_u32 *)ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_XSAVE_ENABLED, b);
    raw.xcr0_mask = (const volatile ps5_u64 *)ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_XCR0_MASK, b);
    raw.mxcsr_mask = (const volatile ps5_u32 *)ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_MXCSR_MASK, b);
    raw.save_cap = (const volatile ps5_u32 *)ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_SAVE_CAP, b);
}

void ps5_ad_fpu_bind_raw(const struct ps5_ad_fpu_raw *r)
{
    raw = *r;
}

const struct ps5_ad_fpu_raw *ps5_ad_fpu_raw_get(void)
{
    return &raw;
}

void ps5_ad_fpu_stats(struct ps5_ad_fpu_stats *out)
{
    PS5_STATS_READ(out, stats);
}

/* S = 0xa505f0(td), accepted only when it is pcb + 0x1c0: Sony's getter fills pcb+0x1c0 (0xa50620), its setter writes 0xa505f0(td), and the core
 * reads one of them; the two are the same address for every thread built by the kernel's two pcb constructors (0xa50ae0, 0xa50793). */
void *ps5_ad_fpu_user_save(void *td)
{
    const char *pcb;
    void *s;

    if (td == 0) {
        lkl_printf("ps5: fpu user_save refused: td NULL\n");
        return 0;
    }
    pcb = *(const char *const volatile *)((const char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PCB));
    s = raw.user_save_td(td);
    if ((ps5_u64)s != (ps5_u64)pcb + ps5_fw(PS5_FW_PS5_OFF_FPU_PCB_SAVE)) {
        lkl_printf("ps5: fpu user_save refused: td %p pcb %p save %p != pcb+0x1c0\n", td, (const void *)pcb, s);
        return 0;
    }
    return s;
}

void ps5_ad_fpu_info(struct ps5_ad_fpu_info *out)
{
    out->xsave = *raw.xsave_enabled != 0;
    out->mxcsr_mask = *raw.mxcsr_mask;
    out->save_capacity = *raw.save_cap;
    out->xcr0 = out->xsave ? *raw.xcr0_mask : 0x3ull;
}

/* FreeBSD 11 shape: makes the thread's user image current in its save area and returns _MC_FPOWNED_FPU / _MC_FPOWNED_PCB.  Only the premise that
 * the area the core reads is the one Sony fills is checked first (refusal: 22, nothing called). */
int ps5_ki_fpugetregs(void *td)
{
    ps5_u8 *s;
    const char *pcb;
    void *owner;
    ps5_u32 flags, before, raw_mx, saved_mx, live = 0;
    unsigned seq;
    int owned, rc, mismatch, initialised;

    PS5_STAT_INC(stats.get_calls);
    s = ps5_ad_fpu_user_save(td);
    if (s == 0) {
        PS5_STAT_INC(stats.get_refused);
        return PS5_FPU_EINVAL;
    }
    pcb = *(const char *const volatile *)((const char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PCB));
    raw.critical_enter();
    flags = *(const volatile ps5_u32 *)(pcb + ps5_fw(PS5_FW_KABI_OFFSET_PCB_PCB_FLAGS));
    owner = fpu_owner();
    owned = owner == td && !(flags & ps5_fw(PS5_FW_PS5_CONST_FPU_PCBF_KERNFPU));
    initialised = (flags & ps5_fw(PS5_FW_PS5_CONST_FPU_PCBF_USERINIT)) != 0;
    before = image_mxcsr(s);
    saved_mx = owned && initialised ? fpu_live_mxcsr() : before;
    live = owned && fpu_trace_wanted() ? saved_mx : 0;
    rc = raw.fpugetregs(td);
    raw_mx = image_mxcsr(s);
    mismatch = initialised && raw_mx != saved_mx;
    /* Sony gap-fills an absent x87 component with the template's first
     * 0xa0 bytes, which overlap the live SSE MXCSR at +0x18. */
    if ((rc == (int)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_FPU) ||
         rc == (int)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_PCB)) && mismatch)
        image_set_mxcsr(s, saved_mx);
    raw.critical_exit();
    seq = fpu_trace_claim(td, live, owned, mismatch);
    if (seq)
        lkl_printf("ps5: fpu %u get td=%p own=%p f=%x rc=%x mx=%x/%x/%x bv=%llx\n",
                   seq, td, owner, flags, rc, saved_mx, raw_mx, image_mxcsr(s),
                   (unsigned long long)(*raw.xsave_enabled ? rdle((const char *)s + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE), 8) : 3));
    return rc;
}

static ps5_u64 rdle(const char *p, int n)     /* little-endian load of n bytes, any alignment */
{
    ps5_u64 v = 0;
    const ps5_u8 *s = (const ps5_u8 *)p;
    int i;

    for (i = n - 1; i >= 0; i--)
        v = (v << 8) | s[i];
    return v;
}

/* fpusetregs(td, legacy512, ext, extlen) with the three differences from FreeBSD 11 handled:
 *  - MXCSR (legacy+0x18) is masked with cpu_mxcsr_mask on a PRIVATE copy of the 512 bytes (the core's buffer is const and may be reused);
 *  - the target's image is made current first (fpugetregs): a thread that never used the FPU has an uninitialised save area, of which Sony's setter
 *    only overwrites the legacy part, xstate_bv and the bytes behind the header;
 *  - the argument checks whose outcome is a plain errno (XSAVE absent 45, extension length / xstate_bv 22) are made BEFORE any state is touched, with
 *    Sony's own conditions, so a failing call leaves the thread exactly as it was.
 * Everything else (the extension pointer, its length, the live/foreign branches, flags) is Sony's. */
int ps5_ki_fpusetregs(void *td, void *addr, char *xfpustate, unsigned long xfpustate_size)
{
    ps5_u64 img[64]; /* x86 FXSAVE legacy image: 512 bytes; checked against the discovered extent below. */
    const ps5_u8 *src = (const ps5_u8 *)addr;
    ps5_u8 *dst = (ps5_u8 *)img;
    const ps5_u8 *s;
    const char *pcb;
    void *owner;
    ps5_u32 mask, mx, flags, before, live_before = 0, live_after = 0;
    unsigned i, seq;
    int owned, get_rc, rc;

    PS5_STAT_INC(stats.set_calls);
    if (addr == 0) {
        PS5_STAT_INC(stats.set_refused);
        lkl_printf("ps5: fpusetregs refused: legacy image NULL\n");
        return PS5_FPU_EINVAL;
    }
    s = ps5_ad_fpu_user_save(td);
    if (s == 0) {
        PS5_STAT_INC(stats.set_refused);
        return PS5_FPU_EINVAL;
    }
    mask = *raw.mxcsr_mask;
    if (mask == 0) {                    /* fpuinitstate (0x74d5b5-0x74d5c1) never stores 0: the global is not initialised, masking would clear every exception mask */
        PS5_STAT_INC(stats.set_refused);
        lkl_printf("ps5: fpusetregs refused: cpu_mxcsr_mask is 0\n");
        return PS5_FPU_EINVAL;
    }
    if (ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE) > sizeof(img))
        return PS5_FPU_EINVAL;
    if (xfpustate != 0) {
        if (*raw.xsave_enabled == 0)
            return PS5_FPU_EOPNOTSUPP;                                              /* 0x74d1b4-0x74d256 */
        if (xfpustate_size < ps5_fw(PS5_FW_PS5_SIZE_FPU_HDR_SIZE))
            return PS5_FPU_EINVAL;
        if ((ps5_u64)*raw.save_cap - ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE) < (ps5_u64)xfpustate_size)
            return PS5_FPU_EINVAL;
        if ((rdle(xfpustate, 8) & ~*raw.xcr0_mask) != 0)
            return PS5_FPU_EINVAL;                                                  /* 0x74d11d-0x74d12d */
    }
    for (i = 0; i < ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE); i++)
        dst[i] = src[i];
    mx = (ps5_u32)rdle((const char *)dst + ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF), 4);
    if ((mx & ~mask) != 0) {
        PS5_STAT_INC(stats.set_mxcsr_changed);
        ps5_u32 off = ps5_fw(PS5_FW_PS5_OFF_FPU_MXCSR_OFF);
        dst[off + 0] = (ps5_u8)(mx & mask);
        dst[off + 1] = (ps5_u8)((mx & mask) >> 8);
        dst[off + 2] = (ps5_u8)((mx & mask) >> 16);
        dst[off + 3] = (ps5_u8)((mx & mask) >> 24);
    }
    pcb = *(const char *const volatile *)((const char *)td + ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PCB));
    raw.critical_enter();
    flags = *(const volatile ps5_u32 *)(pcb + ps5_fw(PS5_FW_KABI_OFFSET_PCB_PCB_FLAGS));
    owner = fpu_owner();
    owned = owner == td && !(flags & ps5_fw(PS5_FW_PS5_CONST_FPU_PCBF_KERNFPU));
    before = image_mxcsr(s);
    if (owned && fpu_trace_wanted())
        live_before = fpu_live_mxcsr();
    get_rc = raw.fpugetregs(td);
    rc = raw.fpusetregs(td, dst, xfpustate, (ps5_u64)xfpustate_size);
    if (owned && fpu_trace_wanted())
        live_after = fpu_live_mxcsr();
    raw.critical_exit();
    seq = fpu_trace_claim(td, live_before, owned, rc == 0 &&
                          (image_mxcsr(s) != image_mxcsr(dst) ||
                           (owned && live_after != image_mxcsr(dst))));
    if (seq)
        lkl_printf("ps5: fpu %u set td=%p own=%p f=%x>%x get=%x rc=%x in=%x S=%x>%x live=%x>%x bv=%llx\n",
                   seq, td, owner, flags, *(const volatile ps5_u32 *)(pcb + ps5_fw(PS5_FW_KABI_OFFSET_PCB_PCB_FLAGS)),
                   get_rc, rc, image_mxcsr(dst), before, image_mxcsr(s), live_before, live_after,
                   (unsigned long long)(*raw.xsave_enabled ? rdle((const char *)s + ps5_fw(PS5_FW_PS5_SIZE_FPU_LEGACY_SIZE), 8) : 3));
    return rc;
}

void ps5_ad_fpu_install(struct lkl_kimports *imp)
{
    *(ps5_u64a *)&imp->fpugetregs = (ps5_u64)ps5_ki_fpugetregs;
    *(ps5_u64a *)&imp->fpusetregs = (ps5_u64)ps5_ki_fpusetregs;
}
