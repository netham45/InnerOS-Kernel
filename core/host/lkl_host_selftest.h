/*
 * lkl_host_selftest.h - in-kernel self test of core/host/ (LKL_CORE_TEST=1 only).
 *
 * Runs on the real FreeBSD kernel through the real import table: sem/mutex
 * stress between kthreads, thread create/join/stack, tls, timers on lkl-irq,
 * LKL RAM (16 KiB blocks, 4 KiB frames, vmalloc aliases), the log ring, and
 * DEAD (sleepers woken + unwound, lkl_bug).  Driven by the test ctl op
 * LKL_CTL_TEST_HOSTOPS (see core/entry/lkl_ctl_test.h).
 */
#ifndef LKL_HOST_SELFTEST_H
#define LKL_HOST_SELFTEST_H

#include "lkl_core_abi.h"

#define LKL_CTL_TEST_HOSTOPS 0x1010

#define LKL_HOSTTEST_F_NO_DEAD  0x1u   /* skip the DEAD phase */
#define LKL_HOSTTEST_F_KEEP     0x2u   /* leave the host initialized (no fini) */

struct lkl_ctl_test_hostops_args {
    lkl_u32 size;
    lkl_u32 flags;                 /* LKL_HOSTTEST_F_* */
    /* out */
    lkl_u32 checks;                /* checks executed */
    lkl_u32 failures;
    lkl_u32 first_fail_line;       /* source line of the first failed check (0 = none) */
    lkl_u32 phase;                 /* last phase entered (see host_selftest.c) */
    lkl_u32 init_err;              /* lkl_host_init() result */
    lkl_u32 fini_err;              /* lkl_host_fini() result */
    lkl_u64 elapsed_ns;
    lkl_u64 kthread_stack_bytes;   /* thread_stack() size seen inside an LKL kthread */
    lkl_u32 log_bytes;             /* bytes the test left in the log ring */
    lkl_u32 reserved32;
    lkl_u64 stack_high_water;      /* deepest LKL kthread stack use seen (bytes); 0 = not measured */
    lkl_u64 reserved[3];
};

/* Returns 0 (results in *a) or a FreeBSD errno.  Sleepable thread context. */
int lkl_host_selftest(struct lkl_ctl_test_hostops_args *a);

#endif
