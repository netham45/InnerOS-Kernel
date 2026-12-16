/*
 * ps5_mm_selftest.h - first console milestone of the projector path (docs/PS5_OWNED_PAGE_TABLES.md): the user-pmap mechanics the PS5 projector stands on, run against the
 * calling process's own pmap at an unused far user VA, with no Linux and no user-mode access.  Owner: Ps5Mem; wired as a stage flag by Ps5Core (ps5_stage.c).
 */
#ifndef PS5_MM_SELFTEST_H
#define PS5_MM_SELFTEST_H

#include "ps5_abi.h"

/* Result word (low byte = code, next byte = failed check number, next 16 bits = checks run). */
#define PS5_MEMSELF_OK          0
#define PS5_MEMSELF_NOPMAP      1   /* td -> proc -> vmspace -> pmap are not canonical kernel pointers / the pml4 pointer is not */
#define PS5_MEMSELF_COLLIDE     2   /* the chosen VA already has a leaf path: nothing was touched */
#define PS5_MEMSELF_ALLOC       3   /* no 16 KiB page */
#define PS5_MEMSELF_ENTER       4   /* pmap_enter refused by the wrapper */
#define PS5_MEMSELF_CHECK       5   /* a verification failed (the ring line names it); everything was removed before returning */

/* td = the calling thread; the pmap is td->td_proc->p_vmspace + vmspace_pmap_off.  Needs ps5_mm_bind() (ps5_tables_build) and the page-block adapters bound.
 * Returns PS5_MEMSELF_* | (check << 8) | (checks_run << 16). */
ps5_u32 ps5_mm_selftest(void *td, ps5_u32 proc_p_vmspace, ps5_u32 vmspace_vm_pmap);


/* Second milestone: the REAL projector (core/mm/mm_proj.c: lkl_mm_ops attach/project/release + mm_proj_target.inc) driven on the calling process's own pmap over the
 * guest's RAM frames, still with no user-mode access.  Needs a booted core (lkl_ram_frame filled, host layer up): run it after BOOT and before HALT (stage flag
 * PS5_STAGE_F_MEMPROJ).  Result word as above; everything it maps is removed and the vmproj released before it returns. */
ps5_u32 ps5_mm_projtest(void *td, ps5_u32 proc_p_vmspace, ps5_u32 vmspace_vm_pmap);

/* G0 runs only with MEMSELF/MEMPROJ stage flags. It may trigger a Sony panic. */
ps5_u32 ps5_mm_g0probe(void *td, ps5_u32 proc_p_vmspace, ps5_u32 vmspace_vm_pmap, int booted);

#endif
