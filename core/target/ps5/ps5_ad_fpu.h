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
