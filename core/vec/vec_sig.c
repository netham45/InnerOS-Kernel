/*
 * vec_sig.c - lkl_sv_sendsig: the exception route (plan 3.3) and the kick route (plan 3.4).
 *
 * sv_sendsig is called (kern_sig.c: trapsignal 11.4 :2012, postsig :3108) with PROC_LOCK(p) and
 * p_sigacts->ps_mtx held; Linux code may sleep and the frame work may fault, so both are dropped first and
 * retaken afterwards exactly as amd64/linux/linux_sysvec.c linux_rt_sendsig does (11.4: :34 unlock ps_mtx,
 * :48 PROC_UNLOCK; 14.4 retakes at :38-39).  Order: unlock ps_mtx then the proc lock; retake the proc lock
 * then ps_mtx.  sendsig returns to postsig_done()/trap(), which finish the FreeBSD bookkeeping; the
 * register image written to the trapframe is what the thread resumes with.
 *
 * Routes (decided from the ksiginfo):
 *   signo == LKL_KICK_SIG                      kick: lkl_ext_user_resume (exit-to-user work)
 *   hardware si_code (1..0xffff) and signo in {SIGILL, SIGTRAP, SIGFPE, SIGBUS, SIGSEGV}:
 *       T_PAGEFLT  -> lkl_ext_user_page_fault   (the PS5-without-sv_trap route, plan 3.3)
 *       otherwise  -> lkl_ext_user_fault with Linux signal/code/vector numbers
 *   anything else (SI_USER..., kill(1) from FreeBSD) -> vec_ops->forward_signal, default lkl_vec_forward_default
 *       (Linux signal number mapping + lkl_external_task_queue_signal to the thread group)
 */
#include "vec_internal.h"
#include "ext_user_if.h"

#define BSD_SIGILL   4
#define BSD_SIGTRAP  5
#define BSD_SIGFPE   8
#define BSD_SIGBUS   10
#define BSD_SIGSEGV  11
#define VEC_T_BPTFLT 3          /* int3 (machine/trap.h T_BPTFLT) */
#define VEC_T_PROTFLT 9         /* #GP (machine/trap.h T_PROTFLT on both tiers) */
#define VEC_T_TRCTRAP 10        /* #DB (T_TRCTRAP) */

static int
is_hardware(int signo, int code)
{
    switch (signo) {
    case BSD_SIGILL: case BSD_SIGTRAP: case BSD_SIGFPE: case BSD_SIGBUS: case BSD_SIGSEGV:
        return code > 0 && code < 0x10000;      /* SI_USER and friends are 0x10001.. */
    default:
        return 0;
    }
}

void
lkl_sv_sendsig(void *catcher, void *ksi, void *mask)
{
    void *td = vec_curthread();
    void *proc = TD_PROC(td);
    void *ps = FLDPTR(proc, VK->proc_p_sigacts);
    struct lkl_ktask *kt = vec_ktask_of(td);
    int signo = (int)FLD32(ksi, VK->ksiginfo_ksi_signo);
    int code = (int)FLD32(ksi, VK->ksiginfo_ksi_code);
    int trapno = (int)FLD32(ksi, VK->ksiginfo_ksi_trapno);
    u64 addr = FLD64(ksi, VK->ksiginfo_ksi_addr);
    void *tf = TD_FRAME(td);
    struct vec_call c;
    int forward = 0;
#if defined(LKL_PF) && LKL_PF
    struct lkl_pf_fault pf;
#endif

    (void)catcher;
    (void)mask;
    if (!vec_usable(kt)) {
        VEC_STAT(no_task);
        return;                                 /* nothing can deliver it: the signal is consumed */
    }
#if defined(LKL_PF) && LKL_PF
    vec_pf_entry(kt, tf, is_hardware(signo, code) ? LKL_PF_CPU_PC_TRAP : LKL_PF_CPU_PC_ENTRY, 0);
#endif
    if (signo == (int)VK->k_LKL_KICK_SIG) {
        __atomic_store_n(&kt->kick_pending, 0, __ATOMIC_SEQ_CST);     /* this delivery is the wake */
        c.kind = VC_RESUME;
        VEC_STAT(kicks);
    } else if (is_hardware(signo, code) && trapno == (int)VK->k_T_PAGEFLT &&
               (signo == BSD_SIGSEGV || signo == BSD_SIGBUS)) {
        c.kind = VC_PFAULT;
#if defined(LKL_PF) && LKL_PF
        vec_pf_fault_begin(&c, &pf, kt);
#endif
        c.address = addr;
        c.error_code = (u32)TF64(tf, tf_err);
        VEC_STAT(page_faults);
    } else if (is_hardware(signo, code)) {
        c.kind = VC_FAULT;
        c.signal = lkl_vec_signal_to_linux(signo);
        c.code = lkl_vec_code_to_linux(signo, code);
        c.address = addr;
        c.trap_number = (u32)lkl_vec_trapno_to_linux(trapno);
        if (c.signal == BSD_SIGILL && c.trap_number == 6)
            c.code = 2;                         /* #UD: Linux do_invalid_op always reports ILL_ILLOPN; FreeBSD sends ILL_PRVOPC (5) */
        if (c.signal == BSD_SIGTRAP && trapno == 0)
            c.code = 1;                         /* a stepped syscall: FreeBSD's syscall-return path (amd64_syscall, PSL_T at entry) sends SIGTRAP/TRAP_TRACE with no trap
                                                 * number; x86 Linux's user_single_step_report() reports TRAP_BRKPT (fixtures/ptrace_step.c) */
        if (c.signal == BSD_SIGTRAP && trapno == VEC_T_BPTFLT) {
            /* int3: FreeBSD sends SIGTRAP/TRAP_BRKPT with si_addr = the trapping rip; Linux do_int3_user() force_sig(SIGTRAP): si_code SI_KERNEL (0x80), si_addr 0.  gdb's x86 breakpoint
             * detection (GDB_ARCH_IS_TRAP_BRKPT: si_code == SI_KERNEL) does not take TRAP_BRKPT for its own int3, so every breakpoint was reported as a stray SIGTRAP. */
            c.code = 0x80;
            c.address = 0;
        }
        if (trapno == VEC_T_PROTFLT) {
            /* #GP from user mode: FreeBSD sends SIGBUS/BUS_OBJERR (trap.c T_PROTFLT), Linux do_general_protection() force_sig(SIGSEGV), si_code SI_KERNEL (0x80), si_addr 0.
             * Wine's segv_handler (privileged instructions, segment loads) and every SIGSEGV handler expect that.  Found by fixtures/wine32_sim.c `negative`. */
            c.signal = lkl_vec_signal_to_linux(BSD_SIGSEGV);
            c.code = 0x80;
            c.address = 0;
        }
        c.error_code = (u32)TF64(tf, tf_err);
        if (trapno == VEC_T_TRCTRAP)
            c.error_code = vec_debug_status(kt);        /* it has none of its own: Linux decides from this what happened (lkl_debugreg_trap) */
        VEC_STAT(exceptions);
    } else {
        forward = 1;
        VEC_STAT(forwarded);
    }

    VI->mtx_unlock_flags_(vec_ps_lock(ps), 0, "lkl", 0);
    VI->mtx_unlock_flags_(vec_proc_lock(proc), 0, "lkl", 0);
    if (forward) {
        if (vec_ops != NULL && vec_ops->forward_signal != NULL)
            vec_ops->forward_signal(td, kt, signo, code);
        else
            (void)lkl_vec_forward_default(td, kt, signo, code);
    } else {
        c.action = 0;
        if (c.kind == VC_FAULT && trapno == VEC_T_PROTFLT) {
            /* `int $0x80` where the IDT gate is DPL 0 (PS5): the #GP carries error code 0x402 and the saved rip is the `cd 80`; the process and sigacts locks are NOT held here,
             * so a blocking syscall is as safe as in lkl_dispatch.  Then the narrow decode exception (vec_segemu.c): a user #GP on one of the three forms and selector
             * values of docs/KERNEL_LKL_SEGMENT_ABI.md section 11. */
            int sr = vec_int80_trap_try(td, kt, tf);

            if (sr == 2)
                return;                         /* the thread left */
            if (sr == 1)
                goto resumed;
            sr = vec_segemu_try(td, kt, tf);

            if (sr == 2)
                return;                         /* the thread left */
            if (sr == 1)
                goto resumed;                   /* completed: the registers are written back, the signal is consumed */
            if (vec_umip_try(td, kt, tf))
                goto resumed;                   /* UMIP instruction completed without a Linux signal */
        }
        lkl_vec_regs_from_tf(tf, TD_PCB(td), (u64)-1, &c.regs);
        if (kt->ia32_process && c.regs.cs == VK->k_UCODESEL)
            vec_vdso32_signal(kt, tf, &c.regs);
        if (vec_handle(td, kt, &c) != 0)
            return;                             /* the thread left: exit1 never returns in the kernel */
    }
resumed:
    VI->mtx_lock_flags_(vec_proc_lock(proc), 0, "lkl", 0);
    VI->mtx_lock_flags_(vec_ps_lock(ps), 0, "lkl", 0);
}

void
lkl_sv_thread_detach(void *td)
{
    struct lkl_ktask *kt = vec_ktask_of(td);

    if (kt != NULL && vec_ops != NULL && vec_ops->thread_detach != NULL)
        vec_ops->thread_detach(td, kt);
}

/* FreeBSD signal number -> Linux (sys/sys/signal.h vs asm-generic/signal.h); 0 = no equivalent. */
int
lkl_vec_signal_forward_map(int s)
{
    static const signed char map[32] = {
        0,
        1, 2, 3, 4, 5, 6,       /* HUP INT QUIT ILL TRAP ABRT */
        0,                      /* 7  EMT: none */
        8, 9,                   /* FPE KILL */
        7,                      /* 10 BUS */
        11,                     /* 11 SEGV */
        31,                     /* 12 SYS */
        13, 14, 15,             /* PIPE ALRM TERM */
        23,                     /* 16 URG */
        19,                     /* 17 STOP */
        20,                     /* 18 TSTP */
        18,                     /* 19 CONT */
        17,                     /* 20 CHLD */
        21, 22,                 /* TTIN TTOU */
        29,                     /* 23 IO */
        24, 25, 26, 27,         /* XCPU XFSZ VTALRM PROF */
        28,                     /* 28 WINCH */
        0,                      /* 29 INFO: none */
        10, 12                  /* 30 USR1 -> 10, 31 USR2 -> 12 */
    };

    /* FreeBSD real-time signals SIGRTMIN(65).. -> Linux 34.. (glibc's first user RT signal); anything above 94, in
     * particular the reserved kick (126), has no Linux equivalent. */
    if (s >= 65 && s <= 94)
        return s - 31;
    return s > 0 && s < 32 ? map[s] : 0;
}

int
lkl_vec_forward_default(void *td, struct lkl_ktask *kt, int bsd_signo, int bsd_code)
{
    struct lkl_vec_siginfo si;
    int linux_sig = lkl_vec_signal_forward_map(bsd_signo);
    unsigned i;

    (void)td;
    (void)bsd_code;
    if (linux_sig == 0 || !vec_usable(kt))
        return 0;
    for (i = 0; i < sizeof(si); i++)
        ((u8 *)&si)[i] = 0;
    si.signo = linux_sig;
    si.code = 0;                    /* SI_USER */
    return lkl_external_task_queue_signal(kt->handle, &si);
}
