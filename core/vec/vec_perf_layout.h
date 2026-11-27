/*
 * vec_perf_layout.h - the private perf counter object of vec_dispatch.c (LKL_BOOT_F_PERF phase
 * timing), shared with the native interface test module (kmod/lkl_ifacetest/iface_hostvec_layouts.c)
 * so that both compile the one definition.  Not a contract; not exported.  Requires the u64 typedef
 * (lkl_u64) and LKL_PERF_PHASES/LKL_PERF_HIST (lkl_core_abi.h) to be visible before inclusion
 * (vec_internal.h provides them).
 */
#ifndef LKL_VEC_PERF_LAYOUT_H
#define LKL_VEC_PERF_LAYOUT_H

struct vec_perf_counters {
    u64 entries[3];
    u64 sum[LKL_PERF_PHASES], max[LKL_PERF_PHASES];
    u64 hist[LKL_PERF_PHASES][LKL_PERF_HIST];
};

#endif
