/*
 * ps5_ram_selftest.h - console milestones of the RAM donation path (docs/PS5_FULL_SYSTEM_RAM_DESIGN.md F1-F4 without a foreground app).  Owner: Ps5Mem; wired by ps5_stage.c as
 * PS5_STAGE_F_RAMTEST.  The "donor" is this process itself: it gets wired domain-0 pages from the BOOT allocator, maps them into its OWN user pmap at an unused far VA exactly as an app maps
 * direct memory, and donates that VA range; everything the donation path does to real direct memory (walk acceptance, physical-run table, arena mapping, BOOT from donated frames) is then
 * exercised on pages the test owns and gives back.  The kernel-ownership refusal is bypassed (PS5_RAM_F_OWN_PAGES) only here.
 */
#ifndef PS5_RAM_SELFTEST_H
#define PS5_RAM_SELFTEST_H

#include "ps5_abi.h"
#include "ps5_mm_selftest.h"     /* PS5_MEMSELF_* result codes are reused */

/* Stage 2: donate 8 MiB (plus a 2 MiB aligned block when the allocator has one), take it, map it into a kernel arena with the physical-range mapper, check data both ways through the DMAP,
 * unmap, return, give everything back.  Result word as ps5_mm_selftest. */
ps5_u32 ps5_ram_selftest(void *td, ps5_u32 proc_p_vmspace, ps5_u32 vmspace_vm_pmap);

/* Stage 3 around BOOT: before BOOT build and donate `mib` MiB (at most 512); BOOT then takes the guest's RAM from it.  The result word is PS5_MEMSELF_OK or a failure with nothing left allocated. */
ps5_u32 ps5_ram_selfdonate(void *td, ps5_u32 proc_p_vmspace, ps5_u32 vmspace_vm_pmap, unsigned mib);
/* After HALT (or a failed BOOT): return the table, remove the user mappings, free the pages.  Safe to call when nothing was donated. */
void ps5_ram_selfdonate_end(void);

#endif
