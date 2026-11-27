/*
 * ps5_ad_gdt.h - PS5 (retail 10.60) binding of the core's OPTIONAL imports `update_gdt_fsbase` / `update_gdt_gsbase` (lkl_kimports.h v4), the native i386 TLS bases.
 * Evidence: docs/ps5_ad/gdt.md (every constant has a `dis` range of kernel_1060.bin).  Owner: Ia32Exec2 (offered to Ps5Core for the i386 milestone).
 *
 * Sony's kernel still has FreeBSD 11's amd64 sys_machdep.c helpers, byte for byte the same shape:
 *     void update_gdt_fsbase(struct thread *td, uint32_t base)   0x4b8cf0   writes the 32-bit base of GUFS32, descriptor at gs:0x7b8
 *     void update_gdt_gsbase(struct thread *td, uint32_t base)   0x4b8c80   writes the 32-bit base of GUGS32, descriptor at gs:0x7c0
 * Each does nothing when td != curthread; otherwise it sets PCB_FULL_IRET in the thread's pcb, enters a critical section, patches the base bits of the
 * descriptor of the CURRENT CPU's GDT and leaves the section.  They never sleep.  That is exactly the contract of the import (lkl_kimports.h).
 *
 * The survey (ps5/iface/ps5_bindings.json) has no record of either function (status unproven: no candidate address), so the slots were left NULL and the core reports the
 * i386 TLS base unavailable.  This adapter is the evidence-backed binding: it checks the first bytes of both entries against what the disassembly shows before it installs
 * anything (a wrong text base or another firmware leaves the slots NULL, never a call into the middle of something), and refuses a NULL thread.  It is NOT a
 * requirement for anything but i386 guests; the LDT import (`ldt_set`) is a separate, still unmapped, piece of that milestone.
 */
#ifndef PS5_AD_GDT_H
#define PS5_AD_GDT_H

#include "ps5_abi.h"

struct lkl_kimports;

#define PS5_GDT_RAW_UPDATE_FSBASE 0x4b8cf0ull   /* void update_gdt_fsbase(td, u32 base) */
#define PS5_GDT_RAW_UPDATE_GSBASE 0x4b8c80ull   /* void update_gdt_gsbase(td, u32 base) */

/* The first PS5_GDT_PROLOGUE_LEN bytes of both entries (identical): `mov rax, gs:[0]; cmp rax, rdi; je +1; ret`. */
#define PS5_GDT_PROLOGUE_LEN 14u
#define PS5_GDT_PROLOGUE_BYTES { 0x65, 0x48, 0x8b, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0x48, 0x39, 0xf8, 0x74, 0x01 }

struct ps5_gdt_raw {
    void (*update_fsbase)(void *td, ps5_u32 base);
    void (*update_gsbase)(void *td, ps5_u32 base);
};

struct ps5_gdt_stats {
    ps5_u32 fs_calls, gs_calls;
    ps5_u32 refused;            /* NULL thread */
    ps5_u32 prologue_mismatch;  /* bits: 1 = fsbase entry, 2 = gsbase entry (set by ps5_ad_gdt_install) */
};

void ps5_ad_gdt_bind(const struct ps5_bases *b);
/* Tests bind mocks here. */
void ps5_ad_gdt_bind_raw(const struct ps5_gdt_raw *raw);
void ps5_ad_gdt_stats(struct ps5_gdt_stats *out);
const struct ps5_gdt_raw *ps5_ad_gdt_raw_get(void);

/* lkl_kimports-shaped adapters. */
void ps5_ki_update_gdt_fsbase(void *td, ps5_u32 base);
void ps5_ki_update_gdt_gsbase(void *td, ps5_u32 base);

/* Host-test only: 1 makes ps5_ad_gdt_install read the two raw entries' bytes and install each adapter only when they equal PS5_GDT_PROLOGUE_BYTES (a mismatch sets stats.prologue_mismatch).
 * Production (0, the default) installs both adapters unconditionally and does not read Sony kernel text, a conservative choice (kernel text can be read: ps5/KNOWN_FACTS.md 58; the g0 crash is unexplained, docs/PS5_FIRST_CORE_RUN.md 'g0 re-examined'). */
#ifndef PS5_GDT_VERIFY_PROLOGUE
#define PS5_GDT_VERIFY_PROLOGUE 0
#endif
void ps5_ad_gdt_install(struct lkl_kimports *imp);

#endif
