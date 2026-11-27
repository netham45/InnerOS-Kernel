/*
 * lkl_net_selftest.h - in-kernel loopback test of core/net (LKL_CORE_TEST=1 only).
 * Test ctl op LKL_CTL_TEST_NET: brings the host layer and core/net up, runs
 * TCP echo (with a BOOT forward-table bind), UDP exchange with source rewriting,
 * shutdown/EOF, readiness upcalls and error translation over REAL FreeBSD
 * loopback sockets, then tears everything down.  The LKL kernel is not running:
 * the guest irq stays unregistered, so readiness is observed through the
 * upcall counter (lkl_net_stats.irq_raises) and sopoll.
 */
#ifndef LKL_NET_SELFTEST_H
#define LKL_NET_SELFTEST_H

#include "lkl_core_abi.h"

#define LKL_CTL_TEST_NET 0x1011

struct lkl_ctl_test_net_args {
    lkl_u32 size;
    lkl_u32 flags;
    /* out */
    lkl_u32 checks, failures, first_fail_line, phase;
    lkl_u32 init_err, fini_err;
    lkl_u64 elapsed_ns;
    lkl_u64 bytes_echoed;
    lkl_u64 irq_raises;
    lkl_u32 fds_open_after;         /* sockets still live in the core after the test (must be 0) */
    lkl_u32 reserved32;
    lkl_u64 reserved[4];
};

int lkl_net_selftest(struct lkl_ctl_test_net_args *a);

#endif
