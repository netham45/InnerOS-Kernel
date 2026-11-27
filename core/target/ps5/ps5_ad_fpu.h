/*
 * ps5_ad_fpu.h - PS5 (retail 10.60) adapters for the core's FPU image imports `fpugetregs` / `fpusetregs` (core/proc/proc_xstate.c).
 * Evidence: docs/ps5_ad/fpu.md (every constant has a `dis` range of kernel_1060.bin or a survey line there).  Owner: AdFpu.
 *
 * What differs from FreeBSD 11 (the shape the core is written against):
 *   - The user FPU save area S is INLINE at pcb+0x1c0 (`pcb = *(td+0x3f8)`, 64-byte aligned, capacity [0x39f5f08] bytes: 0x400 with XSAVE).
 *     The kernel's FreeBSD-11 `pcb_save` pointer (the CURRENT save area, S outside a fpu_kern section) is at pcb+0x148; the table correctly maps
 *     `pcb_pcb_save = 0x148`.  ps5_ad_fpu_user_save() checks Sony's accessor 0xa505f0 against pcb+0x1c0, where Sony's getter writes.
 *   - Sony's fpusetregs does NOT mask MXCSR (FreeBSD 11 does `en_mxcsr &= cpu_mxcsr_mask`): Sony's own callers (set_mcontext 0xa08b23, 0xa0c7a4)
 *     mask it with the u32 global 0x39f5f04 before calling.  An MXCSR with a reserved bit makes the kernel's XRSTOR #GP (kernel panic).  The
 *     adapter does the same masking on a private copy (the core's buffer is const).
 *   - fpusetregs on a thread whose user image was never initialised would write the legacy area + the xstate_bv/ymm part over an uninitialised save
 *     area (header bytes 8..63 garbage => XRSTOR #GP at the next switch-in): the adapter makes the image current with fpugetregs first (the same
 *     advice as research/E_fpu_sig.md Q25 implications (3)).
 *   - Sony's getter gap-fills a missing x87 component (legacy bytes 0..0x9f) from its native template; this overlaps a live SSE MXCSR at +0x18.
 *     The adapter samples the owner-register MXCSR via native helper 0xac11d0 before the getter, then corrects only that word in the save area.
 *   Return values are the FreeBSD 11 ones: fpugetregs = 0x20001 (_MC_FPOWNED_FPU) / 0x20002 (_MC_FPOWNED_PCB); fpusetregs = 0, EINVAL 22,
 *   EOPNOTSUPP 45.  A request the adapter refuses (ring line, no Sony call at all) returns 22 from both (never one of the two 0x2000x values).
 * Precondition shared with FreeBSD (ptrace): when `td` is not the calling thread it must be stopped and not executing on any CPU (Sony's foreign
 * branch does not rendezvous with another CPU's live FPU).
 */
#ifndef PS5_AD_FPU_H
#define PS5_AD_FPU_H

#include "ps5_abi.h"

/* Raw 10.60 text entries (raw image offsets; text base + offset). */
#define PS5_AD_FPU_RAW_GETREGS      0x74ce40ull   /* int fpugetregs(td) */
#define PS5_AD_FPU_RAW_SETREGS      0x74d0a0ull   /* int fpusetregs(td, legacy512, ext, extlen) */
#define PS5_AD_FPU_RAW_USER_SAVE_TD 0xa505f0ull   /* void *get_pcb_user_save_td(td): S = *(td+0x470) + (*(u32*)(td+0x478) << 14) - roundup64([0x39f5f08]) */
#define PS5_AD_FPU_RAW_CRITICAL_ENTER 0x6bd160ull /* void critical_enter(void), protects live FPU owner/TS sampling */
#define PS5_AD_FPU_RAW_CRITICAL_EXIT  0x6bd180ull /* void critical_exit(void) */
#define PS5_AD_FPU_RAW_ENV_MXCSR 0xac11d0ull /* int fnstenv_stmxcsr(void *out32): fnstenv, stmxcsr at +0x1c, fldcw from +0 */
/* Raw DATA offsets (image offsets; relative to the same base as text, KNOWN_FACTS 55). */
#define PS5_AD_FPU_RAW_XSAVE_ENABLED 0x3805b80ull /* u32: nonzero = XSAVE in use */
#define PS5_AD_FPU_RAW_XCR0_MASK     0x3805b88ull /* u64: the enabled XSAVE feature mask (what fpusetregs validates xstate_bv against) */
#define PS5_AD_FPU_RAW_MXCSR_MASK    0x39f5f04ull /* u32: cpu_mxcsr_mask (template MXCSR_MASK, 0xffbf when the CPU reports 0) */
#define PS5_AD_FPU_RAW_SAVE_CAP      0x39f5f08ull /* u32: reserved save-area bytes (0x400 XSAVE / 0x200 FXSAVE) */

/* struct thread / struct pcb offsets (E_fpu_sig.md Q25; 0x74ce4e, 0x74ce58, 0xa505f4-0xa50612, 0xa50620). */
#define PS5_FPU_TD_PCB        0x3f8u
#define PS5_FPU_TD_KSTACK     0x470u    /* u64 base of the kernel stack allocation */
#define PS5_FPU_TD_KSTACK_PG  0x478u    /* u32 pages (16 KiB each) */
#define PS5_FPU_PCB_FLAGS     0x100u
#define PS5_FPU_PCB_FCW       0x104u    /* u16: saved x87 control word the getter writes into a fresh image */
#define PS5_FPU_PCB_SAVE      0x1c0u    /* the inline user save area S = pcb + 0x1c0 */
#define PS5_FPU_PCB_SAVE_PTR  0x148u    /* the pcb_save pointer (S unless a fpu_kern section is active): documentation constant, not read by the adapters */
#define PS5_FPU_PCBF_KERNFPU  0x4u
#define PS5_FPU_PCBF_INITDONE 0x8u
#define PS5_FPU_PCBF_USERINIT 0x10u

/* Image layout (x86 FXSAVE / standard-format XSAVE, as read from 0x74d0a0-0x74d238). */
#define PS5_FPU_LEGACY_SIZE   0x200u
#define PS5_FPU_MXCSR_OFF     0x18u     /* in the legacy 512 bytes */
#define PS5_FPU_HDR_SIZE      0x40u     /* xsave header; xstate_bv is its first qword */
#define PS5_FPU_OWNED_FPU     0x20001   /* fpugetregs results */
#define PS5_FPU_OWNED_PCB     0x20002
#define PS5_FPU_EINVAL        22
#define PS5_FPU_EOPNOTSUPP    45

struct ps5_ad_fpu_raw {
    int (*fpugetregs)(void *td);
    int (*fpusetregs)(void *td, const void *legacy, const void *ext, ps5_u64 extlen);
    void *(*user_save_td)(void *td);
    void (*critical_enter)(void);
    void (*critical_exit)(void);
    int (*env_mxcsr)(void *out32);
    const volatile ps5_u32 *xsave_enabled;
    const volatile ps5_u64 *xcr0_mask;
    const volatile ps5_u32 *mxcsr_mask;
    const volatile ps5_u32 *save_cap;
};

void ps5_ad_fpu_bind(const struct ps5_bases *b);                 /* base + raw offsets */
void ps5_ad_fpu_bind_raw(const struct ps5_ad_fpu_raw *r);        /* tests bind a Sony model */
const struct ps5_ad_fpu_raw *ps5_ad_fpu_raw_get(void);

/* kimports-shaped adapters (lkl_kimports.h: int (*fpugetregs)(lki_ptr td); int (*fpusetregs)(lki_ptr, void *addr, char *xfpustate, lki_ulong size)). */
int ps5_ki_fpugetregs(void *td);
int ps5_ki_fpusetregs(void *td, void *addr, char *xfpustate, unsigned long xfpustate_size);

/* The user save area S of `td` (what proc_xstate.c must read after ps5_ki_fpugetregs): 0xa505f0(td), returned only when it equals pcb+0x1c0
 * (the address Sony's getter fills and the layout the survey proves); NULL (and one ring line) for a NULL td / pcb or a mismatch. */
void *ps5_ad_fpu_user_save(void *td);

/* Live image parameters read from the kernel's own globals (replace CPUID/XGETBV probing in proc_xstate.c's probe() on this target). */
struct ps5_ad_fpu_info {
    ps5_u32 xsave;              /* 1: XSAVE in use */
    ps5_u32 mxcsr_mask;         /* cpu_mxcsr_mask applied to the MXCSR of every set */
    ps5_u32 save_capacity;      /* bytes behind S the kernel reserved (an image of more bytes would run past the kernel stack top) */
    ps5_u64 xcr0;               /* enabled feature mask (x87|SSE only without XSAVE: 0x3) */
};
void ps5_ad_fpu_info(struct ps5_ad_fpu_info *out);

struct lkl_kimports;
void ps5_ad_fpu_install(struct lkl_kimports *imp);               /* fpugetregs, fpusetregs */

/* Counters (diagnostics, read by the host test). */
struct ps5_ad_fpu_stats {
    ps5_u32 get_calls, get_refused;
    ps5_u32 set_calls, set_refused, set_mxcsr_changed;
};
void ps5_ad_fpu_stats(struct ps5_ad_fpu_stats *out);

#ifdef PS5_HOST_TEST
void ps5_ad_fpu_trace_enable(int enabled);       /* host harness controls the bounded production-on diagnostic */
#endif

#endif
