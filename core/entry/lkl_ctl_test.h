/*
 * lkl_ctl_test.h - test-only control ops (0x1000..), compiled only with
 * LKL_CORE_TEST=1 (default 0).  They let the host unit test and the K0 VM
 * harness drive states the K0 core cannot reach on its own (RUNNING, DEAD,
 * nonzero lifetime counters).  Owner: CoreSkeleton; the numbering stays in
 * the range Contract reserved (LKL_CTL_TEST_BASE).
 */
#ifndef LKL_CTL_TEST_H
#define LKL_CTL_TEST_H

#include "lkl_core_abi.h"

enum lkl_ctl_test_op {
    LKL_CTL_TEST_SET_STATE = 0x1000,   /* value = enum lkl_state (unconditional) */
    LKL_CTL_TEST_LIFE      = 0x1001,   /* which = enum lkl_life_counter, value = signed delta */
    LKL_CTL_TEST_BOOTED    = 0x1002,   /* value = 0/1 */
    LKL_CTL_TEST_DEAD      = 0x1003,   /* value = reason: lkl_core_set_dead(value) */
    LKL_CTL_TEST_RAM_PA    = 0x1004    /* value in = a guest-physical address inside the guest's RAM, out = the HOST physical address of that byte (the /proc/host/phys end-to-end test); ERANGE outside RAM */
};

struct lkl_ctl_test_args {
    lkl_u32 size;
    lkl_u32 which;
    lkl_s64 value;
};

#endif
