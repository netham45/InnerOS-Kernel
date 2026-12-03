/*
 * ps5_ad_fpu_host.c - host test of core/target/ps5/ps5_ad_fpu.c against a scripted model of the Sony 10.60 FPU entries.
 * The model is a transcription of the disassembly (docs/ps5_ad/fpu.md): fpugetregs 0x74ce40-0x74cfd1, fpusetregs 0x74d0a0-0x74d296, the user save
 * accessor 0xa505f0 and the pcb constructor 0xa50ae0, over a 64-byte aligned inline save area behind a fake kernel stack.  It models the hardware
 * rules that matter: XRSTOR / FXRSTOR raise #GP (a kernel panic on the console) for an MXCSR with a bit outside the CPU's mask, a nonzero xsave
 * header byte 8..63 or an xstate_bv outside XCR0 - every such event is counted (`hw_gp`) wherever the image is loaded (live owner at once, any other
 * thread at its next switch-in, model_switch_in()).  It also counts argument-contract violations (a foreign pointer, the caller's const buffer passed
 * through, the extension pointer/length not forwarded).
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_fpu.h"
#include "ps5_fw.h"
#include "ps5_fw_golden.h"
#define PS5_FPU_PCB_FLAGS ps5_fw(PS5_FW_KABI_OFFSET_PCB_PCB_FLAGS)
#define PS5_FPU_PCBF_USERINIT ps5_fw(PS5_FW_PS5_CONST_FPU_PCBF_USERINIT)
#define PS5_FPU_OWNED_FPU ((int)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_FPU))
#define PS5_FPU_OWNED_PCB ((int)ps5_fw(PS5_FW_PS5_CONST_FPU_OWNED_PCB))
#include "lkl_kimports.h"

static int ring_lines;
static char trace_log[8192];
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(trace_log);
    int written;

    ring_lines++;
    va_start(ap, fmt);
    written = vsnprintf(trace_log + n, sizeof(trace_log) - n, fmt, ap);
    va_end(ap);
    return written;
}

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---------------- the model: globals the survey names ---------------- */
static unsigned m_xsave_enabled = 1;            /* 0x3805b80 */
static unsigned long long m_xcr0 = 7;           /* 0x3805b88 */
static unsigned m_mxcsr_mask = 0xffbf;          /* 0x39f5f04 (what the kernel applies in its own callers) */
static unsigned m_cap = 0x400;                  /* 0x39f5f08 */
static unsigned hw_mask = 0xffbf;               /* what the CPU really accepts in MXCSR */
static unsigned char tmpl[0x400];               /* [0x3805b90]: the initial image */

#define S_BV   0x200
#define S_YMM  0x240
#define NTH    6
struct mth {
    unsigned char td[0x800] __attribute__((aligned(16)));
    unsigned char *ks;
};
static struct mth th[NTH];
static void *owner;                             /* GS:0x10 (fpcurthread) */
static void *curtd;                             /* GS:0 */
static struct { unsigned char legacy[512]; unsigned long long bv; unsigned char ymm[256]; } live;   /* the FPU registers */

static int hw_gp, violations, n_get, n_set, n_save, n_crit, crit_nest, n_env;
static const void *forbid_legacy, *expect_ext;
static unsigned long long expect_extlen;
static int check_ext;

#define U32(p) (*(unsigned *)(p))
#define U64(p) (*(unsigned long long *)(p))
#define U16(p) (*(unsigned short *)(p))
void *ps5_host_fpu_owner(void) { return owner; }
static int m_env_mxcsr(void *env)               /* Sony 0xac11d0: fnstenv + stmxcsr + fldcw */
{
    n_env++;
    if (!crit_nest || (curtd && owner != curtd))
        violations++;
    memset(env, 0, 28);
    U16(env) = U16(live.legacy);
    U32((unsigned char *)env + 28) = U32(live.legacy + 0x18);
    return 0;
}


static struct mth *thread_of(void *td)
{
    int i;

    for (i = 0; i < NTH; i++)
        if ((void *)th[i].td == td)
            return &th[i];
    violations++;
    return NULL;
}
static unsigned char *pcb_of(void *td) { return *(unsigned char **)((unsigned char *)td + 0x3f8); }
static unsigned char *save_td(void *td)         /* 0xa505f0 */
{
    unsigned char *t = td;
    long long pg = (int)U32(t + 0x478) << 14;

    return *(unsigned char **)(t + 0x470) + pg - ((m_cap + 0x3f) & ~0x3fu);
}

static void *m_user_save_td(void *td) { n_save++; (void)thread_of(td); return save_td(td); }

static void hw_xrstor_check(const unsigned char *S)   /* what XRSTOR / FXRSTOR faults on */
{
    unsigned mx = U32(S + 0x18);
    int i;

    if (mx & ~hw_mask)
        hw_gp++;
    if (m_xsave_enabled) {
        if (U64(S + S_BV) & ~m_xcr0)
            hw_gp++;
        for (i = 8; i < 64; i++)
            if (S[S_BV + i])
                hw_gp++;
    }
}
static void hw_load(const unsigned char *S)     /* XRSTOR/FXRSTOR into the live registers */
{
    unsigned long long bv = m_xsave_enabled ? U64(S + S_BV) : 3;

    hw_xrstor_check(S);
    memset(&live, 0, sizeof(live));
    if (bv & 1) memcpy(live.legacy, S, 0xa0);
    if (bv & 2) memcpy(live.legacy + 0xa0, S + 0xa0, 0x100);
    memcpy(live.legacy + 0x18, S + 0x18, 4);     /* MXCSR is always loaded */
    if (m_xsave_enabled && (bv & 4)) memcpy(live.ymm, S + S_YMM, 256);
    live.bv = bv;
}
static void hw_save(unsigned char *S)           /* XSAVE / FXSAVE of the live registers (MXCSR_MASK written by hardware) */
{
    memcpy(S, live.legacy, 512);
    U32(S + 0x1c) = hw_mask;
    if (m_xsave_enabled) {
        U64(S + S_BV) = live.bv & m_xcr0;
        memcpy(S + S_YMM, live.ymm, 256);
    }
}
static void model_switch_in(void *td)           /* the next return to user mode of a thread that was not the FPU owner */
{
    unsigned char *pcb = pcb_of(td);

    if (U32(pcb + PS5_FPU_PCB_FLAGS) & PS5_FPU_PCBF_USERINIT) {
        hw_load(save_td(td) + 0);
        owner = td;
    }
}

static void crit_enter(void) { n_crit++; crit_nest++; }
static void crit_exit(void) { if (crit_nest <= 0) violations++; crit_nest--; }

static int m_getregs(void *td)                  /* 0x74ce40 */
{
    unsigned char *pcb, *S;
    int r = PS5_FPU_OWNED_PCB;
    unsigned b;

    n_get++;
    (void)thread_of(td);
    pcb = pcb_of(td);
    S = pcb + 0x1c0;                            /* 0xa50620 */
    if (!(U32(pcb + 0x100) & 0x10)) {
        memcpy(S, tmpl, m_cap);                 /* 0x74ce62-0x74ce7d */
        U16(S) = U16(pcb + 0x104);
        U32(pcb + 0x100) |= (U32(pcb + 0x100) & 4) ? 8 : 0x18;
        return PS5_FPU_OWNED_PCB;
    }
    crit_enter();
    if (owner == td && !(U32(pcb + 0x100) & 4)) {
        hw_save(S);
        r = PS5_FPU_OWNED_FPU;
    }
    crit_exit();
    if (m_xsave_enabled) {
        static const struct { unsigned off, size; } comp[3] = { { 0, 0xa0 }, { 0xa0, 0x100 }, { 0x240, 0x100 } };

        for (b = 0; b < 3; b++)
            if ((m_xcr0 >> b & 1) && !(U64(S + S_BV) >> b & 1)) {
                memcpy(S + comp[b].off, tmpl + comp[b].off, comp[b].size);
                U64(S + S_BV) |= 1ull << b;
            }
    }
    return r;
}

static int m_setregs(void *td, const void *legacy, const void *ext, unsigned long long extlen)   /* 0x74d0a0 */
{
    unsigned char *pcb, *S;
    int live_path;

    n_set++;
    (void)thread_of(td);
    if (legacy == forbid_legacy || legacy == NULL)
        violations++;                           /* the caller's const buffer must never be the argument (MXCSR is masked on a copy) */
    if (check_ext && (ext != expect_ext || extlen != expect_extlen))
        violations++;
    pcb = pcb_of(td);
    crit_enter();
    live_path = owner == td && !(U32(pcb + 0x100) & 4);
    if (ext != NULL) {
        if (!m_xsave_enabled) { crit_exit(); return 45; }
        if (extlen < 0x40 || (unsigned long long)m_cap - 0x200 < extlen) { crit_exit(); return 22; }
        if (U64(ext) & ~m_xcr0) { crit_exit(); return 22; }
    }
    crit_exit();                                /* the live path keeps the section to xrstor; modelled as one section, balance is what is checked */
    crit_enter();
    S = save_td(td);
    if (ext != NULL) {
        U64(S + S_BV) = U64(ext);
        memcpy(S + S_YMM, (const unsigned char *)ext + 0x40, extlen - 0x40);
    }
    memcpy(S, legacy, 0x200);
    if (live_path) {
        hw_load(S);
        crit_exit();
        U32(pcb + 0x100) |= 0x18;
        return 0;
    }
    crit_exit();
    U32(pcb + 0x100) |= (U32(pcb + 0x100) & 4) ? 8 : 0x18;
    return 0;
}

/* ---------------- fixtures ---------------- */
static unsigned char *buf_alloc(size_t n) { return aligned_alloc(64, (n + 63) & ~63ul); }

static void mk_thread(int i, int initialised)
{
    struct mth *t = &th[i];
    unsigned char *td = t->td;
    unsigned char *S;

    memset(td, 0, sizeof(t->td));
    if (!t->ks)
        t->ks = buf_alloc(16384);
    memset(t->ks, 0x5a, 16384);
    *(unsigned char **)(td + 0x470) = t->ks;
    U32(td + 0x478) = 1;
    S = save_td(td);
    *(unsigned char **)(td + 0x3f8) = S - 0x1c0;                 /* 0xa50b07-0xa50b15 */
    memset(S - 0x1c0, 0, 0x1c0);
    memset(S, 0xa5, m_cap);                                      /* an uninitialised save area is garbage */
    U16(S - 0x1c0 + 0x104) = 0x27f;                              /* pcb_initial_fpucw */
    if (initialised) {
        unsigned k;

        memset(S, 0, m_cap);
        for (k = 0; k < 0x1a0; k++)
            S[k] = (unsigned char)(k * 7 + i);
        U32(S + 0x18) = 0x1f80;
        U32(S + 0x1c) = hw_mask;
        if (m_xsave_enabled) {
            U64(S + S_BV) = 3;
            for (k = 0; k < 256; k++)
                S[S_YMM + k] = (unsigned char)(0x80 + k);
        }
        U32(S - 0x1c0 + 0x100) = 0x18;
    }
}

static void model_reset(void)
{
    m_xsave_enabled = 1; m_xcr0 = 7; m_mxcsr_mask = 0xffbf; m_cap = 0x400; hw_mask = 0xffbf;
    memset(tmpl, 0, sizeof(tmpl));
    U16(tmpl) = 0x37f; U32(tmpl + 0x18) = 0x1f80; U32(tmpl + 0x1c) = 0xffbf;
    owner = NULL; curtd = NULL; forbid_legacy = expect_ext = NULL; expect_extlen = 0; check_ext = 0;
    memset(&live, 0, sizeof(live));
    hw_gp = violations = n_get = n_set = n_save = n_crit = n_env = 0;
    crit_nest = 0;
    ring_lines = 0;
    trace_log[0] = '\0';
    ps5_ad_fpu_trace_enable(0);
}

static struct ps5_ad_fpu_raw model_raw(void)
{
    struct ps5_ad_fpu_raw r;

    memset(&r, 0, sizeof(r));
    r.fpugetregs = m_getregs;
    r.fpusetregs = m_setregs;
    r.user_save_td = m_user_save_td;
    r.critical_enter = crit_enter;
    r.critical_exit = crit_exit;
    r.env_mxcsr = m_env_mxcsr;
    r.xsave_enabled = &m_xsave_enabled;
    r.xcr0_mask = &m_xcr0;
    r.mxcsr_mask = &m_mxcsr_mask;
    r.save_cap = &m_cap;
    return r;
}

static void counters_zero(void) { n_get = n_set = n_save = 0; ring_lines = 0; }

int main(void)
{
    struct ps5_bases b = { 0x1000000000ull, 0x1000000000ull };
    struct ps5_ad_fpu_raw r;
    const struct ps5_ad_fpu_raw *g;
    struct lkl_kimports imp;
    struct ps5_ad_fpu_info info;
    struct ps5_ad_fpu_stats st;
    unsigned char legacy[512] __attribute__((aligned(16))), legacy0[512], ext[0x240] __attribute__((aligned(16))), ext0[0x240], snap[0x400];
    unsigned char *S, *pcb;
    unsigned k;
    int rv;

    if (ps5_fw_bind_golden() != 0) return 2;
    /* The registry is the golden source; binding must add the runtime image base. */
    ps5_ad_fpu_bind(&b);
    g = ps5_ad_fpu_raw_get();
    CHECK((unsigned long long)g->fpugetregs == ps5_fw_text(PS5_FW_KIMPORTS_FPUGETREGS, &b));
    CHECK((unsigned long long)g->fpusetregs == ps5_fw_text(PS5_FW_KIMPORTS_FPUSETREGS, &b));
    CHECK((unsigned long long)g->user_save_td == ps5_fw_text(PS5_FW_PS5_FUNC_AD_FPU_USER_SAVE_TD, &b));
    CHECK((unsigned long long)g->critical_enter == ps5_fw_text(PS5_FW_KIMPORTS_CRITICAL_ENTER, &b));
    CHECK((unsigned long long)g->critical_exit == ps5_fw_text(PS5_FW_KIMPORTS_CRITICAL_EXIT, &b));
    CHECK((unsigned long long)g->env_mxcsr == ps5_fw_text(PS5_FW_PS5_FUNC_AD_FPU_ENV_MXCSR, &b));
    CHECK((unsigned long long)g->xsave_enabled == ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_XSAVE_ENABLED, &b));
    CHECK((unsigned long long)g->xcr0_mask == ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_XCR0_MASK, &b));
    CHECK((unsigned long long)g->mxcsr_mask == ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_MXCSR_MASK, &b));
    CHECK((unsigned long long)g->save_cap == ps5_fw_text(PS5_FW_PS5_DATA_AD_FPU_SAVE_CAP, &b));

    /* ---- install(): exactly the two imports ---- */
    memset(&imp, 0, sizeof(imp));
    ps5_ad_fpu_install(&imp);
    CHECK(*(unsigned long long *)&imp.fpugetregs == (unsigned long long)ps5_ki_fpugetregs);
    CHECK(*(unsigned long long *)&imp.fpusetregs == (unsigned long long)ps5_ki_fpusetregs);
    CHECK(imp.magic == 0 && imp.version == 0);

    model_reset();
    r = model_raw();
    ps5_ad_fpu_bind_raw(&r);

    /* ---- info ---- */
    ps5_ad_fpu_info(&info);
    CHECK(info.xsave == 1 && info.mxcsr_mask == 0xffbf && info.save_capacity == 0x400 && info.xcr0 == 7);
    m_xsave_enabled = 0; m_xcr0 = 0xdead;
    ps5_ad_fpu_info(&info);
    CHECK(info.xsave == 0 && info.xcr0 == 3);                    /* without XSAVE the image is x87|SSE whatever the (unused) mask global holds */
    m_xsave_enabled = 1; m_xcr0 = 7;

    /* ---- user_save: the accessor and its premise ---- */
    mk_thread(0, 1);
    pcb = pcb_of(th[0].td);
    S = save_td(th[0].td);
    CHECK(S == pcb + 0x1c0 && ((uintptr_t)S & 63) == 0 && S + ((m_cap + 0x3f) & ~0x3fu) == th[0].ks + 16384);      /* inline behind the pcb, 64-byte aligned, ends at the stack top */
    CHECK(ps5_ad_fpu_user_save(th[0].td) == S && ring_lines == 0);
    CHECK(ps5_ad_fpu_user_save(NULL) == NULL && ring_lines == 1);
    {
        unsigned char *saved = pcb_of(th[0].td);

        *(unsigned char **)(th[0].td + 0x3f8) = NULL;
        CHECK(ps5_ad_fpu_user_save(th[0].td) == NULL && ring_lines == 2);
        *(unsigned char **)(th[0].td + 0x3f8) = saved - 64;      /* a pcb that is not the stack-top one: S != pcb+0x1c0 */
        CHECK(ps5_ad_fpu_user_save(th[0].td) == NULL && ring_lines == 3);
        *(unsigned char **)(th[0].td + 0x3f8) = saved;
    }

    /* ---- fpugetregs ---- */
    mk_thread(0, 1);
    S = save_td(th[0].td);
    counters_zero();
    CHECK(ps5_ki_fpugetregs(th[0].td) == PS5_FPU_OWNED_PCB);     /* initialised, not the owner: pcb copy returned as is */
    CHECK(n_get == 1 && ring_lines == 0 && n_crit == 2 && crit_nest == 0);
    CHECK(U64(S + S_BV) == 7);                                   /* the getter filled the absent enabled component (AVX) from the template: image complete */
    owner = th[0].td;
    for (k = 0; k < 512; k++)
        live.legacy[k] = (unsigned char)(0x31 + k);
    live.bv = 7;
    memset(live.ymm, 0x44, 256);
    U32(live.legacy + 0x18) = 0x1fa0;
    rv = ps5_ki_fpugetregs(th[0].td);
    CHECK(rv == PS5_FPU_OWNED_FPU);                              /* owner: registers saved, FreeBSD 11's _MC_FPOWNED_FPU */
    CHECK(memcmp(S, live.legacy, 0x18) == 0 && U32(S + 0x18) == 0x1fa0 && S[S_YMM] == 0x44 && U64(S + S_BV) == 7);
    /* the core's reading side: S is what it must copy from (the accessor), not a pointer stored in the pcb */
    CHECK(ps5_ad_fpu_user_save(th[0].td) == S);
    owner = NULL;
    mk_thread(1, 0);                                             /* never used the FPU: template + pcb fcw */
    S = save_td(th[1].td);
    CHECK(ps5_ki_fpugetregs(th[1].td) == PS5_FPU_OWNED_PCB);
    CHECK(U16(S) == 0x27f && U32(S + 0x18) == 0x1f80 && S[0x100] == 0 && (U32(pcb_of(th[1].td) + 0x100) & 0x18) == 0x18);
    CHECK(violations == 0 && hw_gp == 0);
    /* refusals: nothing called */
    counters_zero();
    CHECK(ps5_ki_fpugetregs(NULL) == PS5_FPU_EINVAL && ring_lines == 1);
    {
        unsigned char *saved = pcb_of(th[0].td);

        *(unsigned char **)(th[0].td + 0x3f8) = NULL;
        CHECK(ps5_ki_fpugetregs(th[0].td) == PS5_FPU_EINVAL && ring_lines == 2);
        *(unsigned char **)(th[0].td + 0x3f8) = saved - 64;
        CHECK(ps5_ki_fpugetregs(th[0].td) == PS5_FPU_EINVAL && ring_lines == 3);
        *(unsigned char **)(th[0].td + 0x3f8) = saved;
    }
    CHECK(n_get == 0);
    ps5_ad_fpu_stats(&st);
    CHECK(st.get_calls == 6 && st.get_refused == 3);

    /* ---- fpusetregs: owner thread, dirty MXCSR, full image ---- */
    model_reset();
    mk_thread(0, 1);
    owner = curtd = th[0].td;
    for (k = 0; k < 512; k++)
        legacy[k] = (unsigned char)(k * 3 + 1);
    U32(legacy + 0x18) = 0x1f80 | 0x10000 | 0x80000000u;         /* reserved bits set: XRSTOR would #GP */
    memset(ext, 0, sizeof(ext));
    U64(ext) = 7;
    U64(ext + 8) = 0x8000000000000000ull;                        /* garbage in the header bytes Sony never copies: must not matter */
    for (k = 0; k < 256; k++)
        ext[0x40 + k] = (unsigned char)(0xc0 ^ k);
    memcpy(legacy0, legacy, 512);
    memcpy(ext0, ext, sizeof(ext));
    forbid_legacy = legacy;
    expect_ext = ext; expect_extlen = 0x140; check_ext = 1;
    counters_zero();
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x140) == 0);
    CHECK(hw_gp == 0 && violations == 0 && n_set == 1 && n_get == 1 && crit_nest == 0);
    CHECK(memcmp(legacy, legacy0, 512) == 0 && memcmp(ext, ext0, sizeof(ext)) == 0);     /* the caller's buffers are untouched */
    CHECK(U32(live.legacy + 0x18) == 0x1f80);                    /* hardware got the masked value */
    CHECK(memcmp(live.legacy, legacy, 0x18) == 0 && memcmp(live.legacy + 0x20, legacy + 0x20, 0x180) == 0);
    CHECK(live.ymm[0] == (0xc0 ^ 0) && live.ymm[255] == (0xc0 ^ 255) && live.bv == 7);
    S = save_td(th[0].td);
    CHECK(U64(S + S_BV) == 7 && U64(S + 0x208) == 0);            /* header reserved bytes of the area are still zero */
    CHECK((U32(pcb_of(th[0].td) + 0x100) & 0x18) == 0x18);
    ps5_ad_fpu_stats(&st);
    CHECK(st.set_calls == 1 && st.set_mxcsr_changed == 1 && st.set_refused == 0);

    /* every possible bad MXCSR bit pattern is cut to the mask; a clean one is not counted and passes through */
    {
        static const unsigned mx[] = { 0x1f80, 0x1fa0, 0xffbf, 0x10000, 0xffffffffu, 0x2ffff, 0x80000000u, 0x00040000u };
        unsigned i;

        for (i = 0; i < sizeof(mx) / sizeof(mx[0]); i++) {
            unsigned want = mx[i] & 0xffbf, chg0;

            ps5_ad_fpu_stats(&st);
            chg0 = st.set_mxcsr_changed;
            U32(legacy + 0x18) = mx[i];
            memcpy(legacy0, legacy, 512);
            CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x140) == 0);
            CHECK(U32(live.legacy + 0x18) == want && hw_gp == 0);
            CHECK(memcmp(legacy, legacy0, 512) == 0);
            ps5_ad_fpu_stats(&st);
            CHECK(st.set_mxcsr_changed == chg0 + ((mx[i] & ~0xffbfu) ? 1u : 0u));
        }
    }

    /* ---- the same on a thread that is not the FPU owner: the image is loaded at its next switch-in ---- */
    model_reset();
    mk_thread(1, 1);
    owner = curtd = th[0].td;
    U32(legacy + 0x18) = 0xdeadbeef;
    forbid_legacy = legacy; check_ext = 0;
    CHECK(ps5_ki_fpusetregs(th[1].td, legacy, (char *)ext, 0x140) == 0);
    S = save_td(th[1].td);
    CHECK(U32(S + 0x18) == (0xdeadbeefu & 0xffbf) && U64(S + S_BV) == 7 && memcmp(S + 0x20, legacy + 0x20, 0x180) == 0);
    model_switch_in(th[1].td);
    CHECK(hw_gp == 0 && violations == 0 && live.ymm[3] == (0xc0 ^ 3));

    /* ---- a thread that never used the FPU (garbage save area): image must be materialised first ---- */
    model_reset();
    mk_thread(2, 0);
    owner = curtd = th[0].td;
    forbid_legacy = legacy;
    U32(legacy + 0x18) = 0x1f80;
    {
        unsigned char ext_short[0x80];

        memset(ext_short, 0, sizeof(ext_short));
        U64(ext_short) = 3;                                       /* x87|SSE only; 0x40 bytes of "extension" = just the header */
        CHECK(ps5_ki_fpusetregs(th[2].td, legacy, (char *)ext_short, 0x40) == 0);
    }
    S = save_td(th[2].td);
    CHECK(U64(S + S_BV) == 3 && U64(S + 0x208) == 0 && U64(S + 0x238) == 0);
    CHECK(S[S_YMM] == 0);                                         /* the rest of the area is the template's, not 0xa5 garbage */
    model_switch_in(th[2].td);
    CHECK(hw_gp == 0 && violations == 0);
    /* legacy only (no extension) on such a thread */
    mk_thread(3, 0);
    CHECK(ps5_ki_fpusetregs(th[3].td, legacy, NULL, 0) == 0);
    model_switch_in(th[3].td);
    CHECK(hw_gp == 0 && violations == 0);

    /* ---- extension validation: the plain errno results, with no state touched and no Sony entry called ---- */
    model_reset();
    mk_thread(0, 1);
    owner = curtd = th[0].td;
    forbid_legacy = legacy;
    U32(legacy + 0x18) = 0x1f80;
    memset(ext, 0, sizeof(ext));
    U64(ext) = 7;
    S = save_td(th[0].td);
    memcpy(snap, S, 0x400);
    counters_zero();
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x3f) == 22);
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0) == 22);
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x201) == 22);    /* > cap - 0x200 */
    U64(ext) = 0x27;                                                         /* bit 5: not in XCR0 */
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x140) == 22);
    U64(ext) = 0x8000000000000000ull;
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x140) == 22);
    CHECK(n_get == 0 && n_set == 0 && memcmp(snap, S, 0x400) == 0 && hw_gp == 0 && violations == 0 && ring_lines == 0);
    U64(ext) = 7;
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x200) == 0);     /* exactly cap - 0x200: the largest accepted image fits behind S */
    CHECK(hw_gp == 0 && violations == 0);
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x40) == 0);      /* header only */
    /* the core's FXSAVE-only case on an XSAVE machine: a zero header (64 bytes) */
    memset(ext, 0, 0x40);
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x40) == 0 && hw_gp == 0 && violations == 0);
    /* no XSAVE: an extension is EOPNOTSUPP (45) without touching anything; a legacy-only set is fine */
    m_xsave_enabled = 0; m_cap = 0x200;
    mk_thread(1, 1);
    owner = curtd = th[1].td;
    S = save_td(th[1].td);
    memcpy(snap, S, 0x200);
    counters_zero();
    CHECK(ps5_ki_fpusetregs(th[1].td, legacy, (char *)ext, 0x40) == 45);
    CHECK(n_get == 0 && n_set == 0 && memcmp(snap, S, 0x200) == 0);
    U32(legacy + 0x18) = 0x1f80 | 0x20000;
    CHECK(ps5_ki_fpusetregs(th[1].td, legacy, NULL, 0) == 0 && hw_gp == 0 && violations == 0);
    CHECK(U32(live.legacy + 0x18) == 0x1f80);
    CHECK(ps5_ki_fpugetregs(th[1].td) == PS5_FPU_OWNED_FPU);
    ps5_ad_fpu_info(&info);
    CHECK(info.xsave == 0 && info.save_capacity == 0x200 && info.xcr0 == 3);

    /* ---- a CPU whose MXCSR_MASK has bit 17: kept; bits above are not ---- */
    model_reset();
    m_mxcsr_mask = 0x2ffff; hw_mask = 0x2ffff;
    mk_thread(0, 1);
    owner = curtd = th[0].td;
    memset(ext, 0, 0x40); U64(ext) = 3;
    U32(legacy + 0x18) = 0x3ffff;
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x40) == 0);
    CHECK(U32(live.legacy + 0x18) == 0x2ffff && hw_gp == 0);

    /* ---- KERNFPU thread (the kernel is using the FPU): Sony's foreign branch, no register load ---- */
    model_reset();
    mk_thread(0, 1);
    U32(pcb_of(th[0].td) + 0x100) = 0xc;                          /* KERNFPU | INITDONE, the user image never initialised */
    owner = curtd = th[0].td;
    U32(legacy + 0x18) = 0x1f80 | 0x100000;
    memset(ext, 0, 0x40); U64(ext) = 3;
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x40) == 0 && hw_gp == 0 && violations == 0);
    CHECK((U32(pcb_of(th[0].td) + 0x100) & 0x1c) == 0xc);         /* KERNFPU kept, INITDONE set, USERFPUINITDONE not forced */
    CHECK(U32(save_td(th[0].td) + 0x18) == 0x1f80);

    /* ---- refusals: ring line, nothing called ---- */
    model_reset();
    mk_thread(0, 1);
    owner = curtd = th[0].td;
    memset(ext, 0, 0x40);
    counters_zero();
    CHECK(ps5_ki_fpusetregs(th[0].td, NULL, (char *)ext, 0x40) == 22 && ring_lines == 1);
    CHECK(ps5_ki_fpusetregs(NULL, legacy, (char *)ext, 0x40) == 22 && ring_lines == 2);
    {
        unsigned char *saved = pcb_of(th[0].td);

        *(unsigned char **)(th[0].td + 0x3f8) = NULL;
        CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x40) == 22 && ring_lines == 3);
        *(unsigned char **)(th[0].td + 0x3f8) = saved - 64;
        CHECK(ps5_ki_fpusetregs(th[0].td, legacy, NULL, 0) == 22 && ring_lines == 4);
        *(unsigned char **)(th[0].td + 0x3f8) = saved;
    }
    m_mxcsr_mask = 0;                                            /* mask global not initialised */
    CHECK(ps5_ki_fpusetregs(th[0].td, legacy, (char *)ext, 0x40) == 22 && ring_lines == 5);
    m_mxcsr_mask = 0xffbf;
    CHECK(n_get == 0 && n_set == 0 && hw_gp == 0 && violations == 0);

    /* Console case C: user SSE is live at syscall exit (0x1f80 and XMM0
     * nonzero), but the x87 component is INIT (FCW=0x037f, bv bit0=0).
     * Sony XSAVE writes bv=2 and its getter gap-fills bytes 0..0x9f from
     * the native template, overriding the saved MXCSR with 0x9fc0. */
    model_reset();
    U32(tmpl + 0x18) = 0x9fc0;                   /* Sony's real template */
    mk_thread(1, 1);                           /* switched-out owner: S is authoritative */
    S = save_td(th[1].td);
    U64(S + S_BV) = 2;
    CHECK(ps5_ki_fpugetregs(th[1].td) == PS5_FPU_OWNED_PCB);
    CHECK(U32(S + 0x18) == 0x1f80 && U64(S + S_BV) == 7);
    mk_thread(0, 1);
    curtd = owner = th[0].td;
    S = save_td(curtd);
    U16(S) = 0x37f;
    U64(S + S_BV) = 2;
    hw_load(S);
    U32(S + 0x18) = 0x3f80;                     /* stale S: the live register is authoritative */
    U16(live.legacy) = 0x37f;
    U32(live.legacy + 0x18) = 0x1f80;
    memset(live.legacy + 0xa0, 0x53, 16);
    live.bv = 2;
    ps5_ad_fpu_trace_enable(1);
    CHECK(ps5_ki_fpugetregs(curtd) == PS5_FPU_OWNED_FPU);
    CHECK(U32(S + 0x18) == 0x1f80 && U64(S + S_BV) == 7);
    memcpy(snap, S, 0x400);                     /* Linux copies the corrected image to the frame */
    memcpy(legacy, tmpl, sizeof(legacy));
    U32(legacy + 0x18) = 0x1f80;
    memset(ext, 0, 0x40);
    U64(ext) = 2;
    CHECK(ps5_ki_fpusetregs(curtd, legacy, (char *)ext, 0x40) == 0);
    U32(live.legacy + 0x18) = 0x3f80;            /* handler clobbers MXCSR/XMM/x87 */
    U16(live.legacy) = 0x27f;
    U16(live.legacy + 2) = 0x3800;
    memset(live.legacy + 0xa0, 0xff, 16);
    live.bv = 3;
    CHECK(ps5_ki_fpugetregs(curtd) == PS5_FPU_OWNED_FPU);
    CHECK(U32(S + 0x18) == 0x3f80);
    CHECK(ps5_ki_fpusetregs(curtd, snap, (char *)snap + 512, 0x140) == 0);
    CHECK(U32(live.legacy + 0x18) == 0x1f80);
    CHECK(U16(live.legacy) == 0x37f && U16(live.legacy + 2) == 0 &&
          live.legacy[0xa0] == 0x53 && live.legacy[0xaf] == 0x53);
    CHECK(strstr(trace_log, "mx=1f80/9fc0/1f80") != NULL);
    CHECK(strstr(trace_log, "in=1f80") != NULL);
    CHECK(ring_lines >= 4 && n_env >= 2 && hw_gp == 0 && violations == 0);
    ps5_ad_fpu_trace_enable(0);

    CHECK(violations == 0);
    ps5_ad_fpu_stats(&st);
    CHECK(st.set_refused == 5);                                  /* addr NULL, td NULL, pcb NULL, premise mismatch, zero mask: every adapter refusal counted once */
    printf("ps5_ad_fpu_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
