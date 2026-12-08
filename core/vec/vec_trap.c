/*
 * vec_trap.c - lkl_sv_trap: user page faults go to Linux (plan 3.3).
 *
 * trap() (amd64/trap.c: 11.4 :343, 14.4 :391) calls p_sysent->sv_trap for every user T_PAGEFLT before
 * trap_pfault; a return of 0 means handled.  tf_addr holds %cr2 and tf_err the CPU error code.  Linux
 * handle_mm_fault either projects the page (pmap_enter) or selects SIGSEGV/SIGBUS and returns the handler
 * register image; either way the registers are written back and this returns 0, so FreeBSD vm_fault never
 * sees the Linux range.  The early return skips userret(); the doreti path services pending ASTs.
 * A thread without a usable ktask returns 1: the native path runs and fails on the NONE/NONE placeholder (KERN_PROTECTION_FAILURE -> SIGSEGV; never MAP_NOFAULT: it panics).
 */
#include "vec_internal.h"
#if defined(LKL_PF) && LKL_PF
#include "lkl_pf.h"
enum {
#define PF_KIND(name, value, fields) name = value,
#include "lkl_pf_kinds_mem.h"
#undef PF_KIND
};
#endif

unsigned lkl_mm_shortage_backoff(void);        /* core/mm/mm_proj.c: nap outside the lease while the host is short of page-table pages */

int
lkl_sv_trap(void *td)
{
    struct lkl_ktask *kt = vec_ktask_of(td);
    struct vec_call c;
    void *tf = TD_FRAME(td);
#if defined(LKL_PF) && LKL_PF
    u64 t0, backoff;
    u32 tid, btid;
    unsigned naps;
#endif

    if (!vec_usable(kt)) {
        VEC_STAT(no_task);
        return 1;
    }
#if defined(LKL_PF) && LKL_PF
    t0 = lkl_pf_now_ns();
    tid = lkl_pf_on(t0) ? (u32)kt->linux_tid : 0;
    btid = tid ? kt->native.tid : 0;
    vec_pf_entry(kt, tf, LKL_PF_CPU_PC_TRAP);
#endif
    VEC_STAT(page_faults);
    c.kind = VC_PFAULT;
    lkl_vec_regs_from_tf(tf, TD_PCB(td), (u64)-1, &c.regs);
    if (kt->ia32_process && c.regs.cs == VK->k_UCODESEL)
        vec_vdso32_signal(kt, tf, &c.regs);
    c.address = TF64(tf, tf_addr);
    c.error_code = (u32)TF64(tf, tf_err);
    c.action = 0;
#if defined(LKL_PF) && LKL_PF
    backoff = tid ? lkl_pf_now_ns() : 0;
    naps = lkl_mm_shortage_backoff();

    if (tid && naps)
        lkl_pf_rec(MEM_FAULT_BACKOFF, tid, backoff, lkl_pf_now_ns(),
                   c.address, c.error_code, naps);
#else
    (void)lkl_mm_shortage_backoff();            /* outside the lease: a host short of memory gets its page daemon scheduled instead of a refault storm */
#endif
    (void)vec_handle(td, kt, &c);
#if defined(LKL_PF) && LKL_PF
    if (tid)
        lkl_pf_rec(MEM_FAULT, tid, t0, lkl_pf_now_ns(), c.address, c.error_code, btid);
#endif
    return 0;
}
