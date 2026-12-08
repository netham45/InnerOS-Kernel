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
enum {
#define PF_KIND(name, value, fields) name = value,
#include "lkl_pf_kinds_mem.h"
#undef PF_KIND
};

void
vec_pf_fault_begin(struct vec_call *c, struct lkl_pf_fault *pf, const struct lkl_ktask *kt)
{
    u64 t;

    c->pf_fault = NULL;
    if (!lkl_pf_active() || kt->linux_tid <= 0 || !lkl_pf_target_for(kt))
        return;
    t = lkl_pf_now_ns();
    if (!lkl_pf_on(t))
        return;
    *pf = (struct lkl_pf_fault) {
        .start = t, .gtid = (u32)kt->linux_tid, .btid = kt->native.tid,
    };
    c->pf_fault = pf;
}

void
vec_pf_fault_end(struct vec_call *c, long action)
{
    const struct lkl_pf_fault *pf = c->pf_fault;
    const u64 limit = (1u << 19) - 1;
    u64 words[3] = { 0, 0, 0 }, end, detail;

    if (!pf)
        return;
    c->pf_fault = NULL;   /* a lifecycle disposition can fall through to register writeback */
    end = lkl_pf_now_ns();
    detail = c->error_code | ((u64)pf->vma_class << 32) |
             (((u64)pf->vm_fault & 0x7fffffu) << 40) |
             ((u64)pf->map_shortage << 63);
    lkl_pf_rec(MEM_FAULT, pf->gtid, pf->start, end, c->address, detail,
               ((u64)pf->btid << 32) | (u32)action);
    for (unsigned int i = 0; i < LKL_PF_FAULT_STAGE_COUNT; i++) {
        u64 ns = pf->ns[i], units = (ns >> 6) + ((ns & 63) >= 32);
        unsigned int bit = i * 19, shift = bit & 63;

        if (units > limit) {
            words[2] |= 1ull << 63;
            units = limit;
        }
        words[bit >> 6] |= units << shift;
        if (shift > 64 - 19)
            words[(bit >> 6) + 1] |= units >> (64 - shift);
    }
    lkl_pf_rec(MEM_FAULT_STAGES, pf->gtid, pf->start, end, words[0], words[1], words[2]);
}
#endif

unsigned lkl_mm_shortage_backoff(void);        /* core/mm/mm_proj.c: nap outside the lease while the host is short of page-table pages */

int
lkl_sv_trap(void *td)
{
    struct lkl_ktask *kt = vec_ktask_of(td);
    struct vec_call c;
    void *tf = TD_FRAME(td);
#if defined(LKL_PF) && LKL_PF
    struct lkl_pf_fault pf;
    u64 backoff;
    unsigned naps;
#endif

    if (!vec_usable(kt)) {
        VEC_STAT(no_task);
        return 1;
    }
#if defined(LKL_PF) && LKL_PF
    vec_pf_fault_begin(&c, &pf, kt);
    vec_pf_entry(kt, tf, LKL_PF_CPU_PC_TRAP, 0);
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
    backoff = c.pf_fault ? lkl_pf_now_ns() : 0;
    naps = lkl_mm_shortage_backoff();
    if (c.pf_fault && naps)
        lkl_pf_fault_add(&pf, LKL_PF_FAULT_BACKOFF, backoff, lkl_pf_now_ns());
#else
    (void)lkl_mm_shortage_backoff();            /* outside the lease: a host short of memory gets its page daemon scheduled instead of a refault storm */
#endif
    (void)vec_handle(td, kt, &c);
    return 0;
}
