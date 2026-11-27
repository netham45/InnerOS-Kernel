/*
 * lkl_mm_selftest.h - in-kernel test of core/mm (LKL_CORE_TEST=1 only): native projection into REAL user vmspaces
 * with no Linux user code.
 *
 * Test ctl op LKL_CTL_TEST_MM (0x1012).  The core is not running; the op is a small command interpreter with state
 * held between calls, because the scratch vmspaces are real processes: the lklctl test driver forks one child per
 * role, and each child calls SETUP / VERIFY / CLEANUP from its own context (so the child's own address space is the
 * one that is projected into and read back).  The driver (parent) calls BEGIN, PROJECT, STATUS and END.
 *
 *   BEGIN    host layer + 8 MiB LKL RAM up (needs the core NOT running), frames filled with a pattern
 *   SETUP    (child, role 0..2) a 64-page window in the caller's vmspace covered by the same placeholder core/proc uses
 *            (object-less, protection NONE, max protection NONE; faults on it FAIL, they never panic), vmproj create +
 *            attach (mm_id 0x7e570000 + role)
 *   PROJECT  (any) apply MAP / UNMAP / PROTECT to every role in role_mask through lkl_mm_ops.project (the fan-out
 *            Linux does), per-role result in out_err[]
 *   VERIFY   (the role's own process) read the page through the real PTE with copyin and compare with the LKL RAM
 *            frame; write it with copyout (RW: must succeed and land in the frame; RO: must fail without touching
 *            the frame; ABSENT: both must fail)
 *   RACE     (the role's own process) a projector thread hammers MAP/PROTECT/UNMAP while another releases: no
 *            panic, stale ops are no-ops, afterwards no native entry is left
 *   CLEANUP  (the role's own process) release (if still attached), remove the regions, destroy the vmproj
 *   END      stats, RAM + host layer down
 * Every command returns the running check counters.
 */
#ifndef LKL_MM_SELFTEST_H
#define LKL_MM_SELFTEST_H

#include "lkl_core_abi.h"

#define LKL_CTL_TEST_MM 0x1012

enum {
    LKL_TEST_MM_BEGIN = 1, LKL_TEST_MM_SETUP, LKL_TEST_MM_PROJECT, LKL_TEST_MM_VERIFY,
    LKL_TEST_MM_RACE, LKL_TEST_MM_CLEANUP, LKL_TEST_MM_END
};
enum { LKL_TEST_MM_ABSENT = 0, LKL_TEST_MM_RO = 1, LKL_TEST_MM_RW = 2 };

#define LKL_TEST_MM_ROLES        3
#define LKL_TEST_MM_PAGES        64       /* pages of the placeholder window per role */
#define LKL_TEST_MM_F_BAD_MMID   0x1u     /* PROJECT: pass mm_id + 1 */
#define LKL_TEST_MM_F_UNALIGNED  0x2u     /* PROJECT: address + 1 */

struct lkl_ctl_test_mm_args {
    lkl_u32 size;
    lkl_u32 cmd;                    /* LKL_TEST_MM_* */
    lkl_u32 role;                   /* SETUP/VERIFY/RACE/CLEANUP: 0..2 */
    lkl_u32 flags;
    /* PROJECT */
    lkl_u32 role_mask;              /* bit r = apply to role r */
    lkl_u32 kind;                   /* LKL_MM_PROJECT_* */
    lkl_u32 prot;                   /* LKL_MM_PROT_* */
    lkl_u32 page;                   /* first page index in the role's 64-page window */
    lkl_u32 npages;                 /* MAP: one frame per page, frame, frame+1, ... */
    lkl_u32 frame;                  /* first LKL RAM frame index */
    /* VERIFY */
    lkl_u32 expect;                 /* LKL_TEST_MM_ABSENT / RO / RW */
    lkl_u32 verify_frame;           /* frame the page must show */
    /* out */
    lkl_u32 checks, failures, first_fail_line, phase;
    lkl_s32 out_err[LKL_TEST_MM_ROLES];     /* PROJECT: lkl_mm_ops.project() result per role (0 for roles not in the mask) */
    lkl_u32 init_err, fini_err;
    lkl_u64 out_mm_id;
    lkl_u64 out_base;               /* SETUP: user VA of page 0 of the window */
    lkl_s64 out_delta[LKL_TEST_MM_ROLES];   /* PROJECT: change of the role's native resident count across the call */
    lkl_u32 race_map_ok, race_stale, race_err, race_ops;
    /* stats (END) */
    lkl_u64 st_map_ro, st_map_rw, st_unmap_pages, st_protect_calls, st_stale_ops, st_errors, st_attaches, st_releases;
    lkl_u64 st_vmproj_live, st_attached;
    lkl_u64 reserved[4];
};

int lkl_mm_selftest(void *td, struct lkl_ctl_test_mm_args *a);

#endif
