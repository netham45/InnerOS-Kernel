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

unsigned lkl_mm_shortage_backoff(void);        /* core/mm/mm_proj.c: nap outside the lease while the host is short of page-table pages */

int
lkl_sv_trap(void *td)
{
    struct lkl_ktask *kt = vec_ktask_of(td);
    struct vec_call c;
    void *tf = TD_FRAME(td);

    if (!vec_usable(kt)) {
        VEC_STAT(no_task);
        return 1;
    }
    VEC_STAT(page_faults);
    c.kind = VC_PFAULT;
    lkl_vec_regs_from_tf(tf, TD_PCB(td), (u64)-1, &c.regs);
    if (kt->ia32_process && c.regs.cs == VK->k_UCODESEL)
        vec_vdso32_signal(kt, tf, &c.regs);
    c.address = TF64(tf, tf_addr);
    c.error_code = (u32)TF64(tf, tf_err);
    c.action = 0;
    (void)lkl_mm_shortage_backoff();            /* outside the lease: a host short of memory gets its page daemon scheduled instead of a refault storm */
    (void)vec_handle(td, kt, &c);
    return 0;
}
