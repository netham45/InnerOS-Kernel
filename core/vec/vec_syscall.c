/*
 * vec_syscall.c - sv_fetch_syscall_args / sv_set_syscall_retval of the Linux vector (plan 3.2).
 *
 * The native fetch (amd64/trap.c cpu_fetch_syscall_args) treats codes 0 (SYS_syscall) and 198
 * (SYS___syscall) as indirect syscalls and reads user stack arguments.  For a Linux process those are
 * read and lremovexattr and every argument is in registers, so this replaces it entirely
 * (follows amd64/linux/linux_sysvec.c linux_fetch_syscall_args).
 *
 * IDTVEC(fast_syscall) (amd64/exception.S) stored the user's r10 in TF_RCX and the user's rcx (next
 * rip) in TF_RIP, rflags in TF_RFLAGS.  The Linux register image wants r10 = 4th argument, rcx = the
 * return rip, r11 = the entry rflags: tf_r10 = tf_rcx; tf_rcx = tf_rip; tf_r11 = tf_rflags.
 * (syscallenter calls this again only when a FreeBSD debugger rewrote registers; Linux tasks are not
 * FreeBSD-ptraced, as with Linuxulator the second call is not supported.)
 */
#include "vec_internal.h"
#include "ext_user_if.h"
#include <asm/lkl_vdso32_bridge.h>
#include "../dev/lkl_dev.h"

#if defined(LKL_PF) && LKL_PF
void vec_pf_fetch(void *td);
void vec_pf_retval(void *td);
#endif

/*
 * Which stub did this syscall enter through?  `syscall` -> fast_syscall -> `call amd64_syscall`; `int $0x80` -> int0x80_syscall -> `call ia32_syscall`.  Both stubs
 * call their C handler with the trapframe at the stack pointer, so the return address is the qword at tf - 8, and the instruction before it is `e8 rel32`: the
 * target says which handler (and so which stub) called us.  Exact, no decoding of USER bytes (kernel text only), nothing to patch; measured on 14.4 and 11.4 including
 * a forged frame (docs/KERNEL_LKL_SEGMENT_ABI.md section 11, artifacts/contract-segabi/p5-1/).  Needs the ia32_syscall kimport (VI->ia32_syscall).
 */
int
vec_entry_is_int80(const void *tf)
{
    const u8 *ra;
    s32 rel;

    if (VI->ia32_syscall == NULL)
        return 0;
    ra = *(const u8 *const *)((const u8 *)tf - 8);
    if ((u64)(unsigned long)ra < LKL_VEC_KERNEL_BASE)
        return 0;
    if (ra[-5] != 0xe8)
        return 0;
    __builtin_memcpy(&rel, ra - 4, sizeof(rel));
    return (u64)(unsigned long)ra + (u64)(long long)rel == (u64)(unsigned long)VI->ia32_syscall;
}

void
vec_vdso32_unwind(const void *tf, struct lkl_vec_regs *regs, u64 ip, u32 cs32)
{
    regs->cs = cs32;
    regs->rip = ip;
    regs->rsp = (u32)(regs->rsp + LKL_VDSO32_STACK);
    /* Like a native compat entry, expose the actual selectors, not the
     * base-driven aliases used for a 64-bit program. */
    regs->fs = FLD16(tf, VK->trapframe_tf_fs);
    regs->gs = FLD16(tf, VK->trapframe_tf_gs);
}

void
vec_vdso32_signal(const struct lkl_ktask *kt, const void *tf, struct lkl_vec_regs *regs)
{
    u32 cs32;
    u64 gate = lkl_ext_user_vdso32_entry(kt->handle, &cs32);

    if (!gate)
        return;
    /* Before entering the kernel ECX still holds arg 2; on the way
     * out vec_ia32 has already restored it. A signal frame never has
     * to save long-mode scratch registers or the far-call frame. */
    if (regs->rip == gate + LKL_VDSO32_LONG || regs->rip == gate + LKL_VDSO32_SYSCALL)
        vec_vdso32_unwind(tf, regs, gate, cs32);
    else if (regs->rip == gate + LKL_VDSO32_LRET)
        vec_vdso32_unwind(tf, regs, gate + LKL_VDSO32_RETURN, cs32);
}

static int
vec_fetch_syscall_args(void *td, u8 *sa)
{
    void *tf = TD_FRAME(td);
    u64 *args = (u64 *)(sa + VK->syscall_args_args);
    u64 *retval = (u64 *)((u8 *)td + VK->thread_td_retval);
    u8 *table;
    u64 code;
#if defined(LKL_PF) && LKL_PF
    vec_pf_fetch(td);
#endif

    /* `syscall` entry only: an `int $0x80` frame holds the user's real rcx/r10/r11 (and lkl_dispatch serves it as the i386 ABI, vec_int80). */
    if (TF64(tf, tf_cs) == VK->k_UCODESEL && !vec_entry_is_int80(tf)) {
        TF64(tf, tf_r10) = TF64(tf, tf_rcx);
        TF64(tf, tf_rcx) = TF64(tf, tf_rip);
        TF64(tf, tf_r11) = TF64(tf, tf_rflags);
    }

    code = TF64(tf, tf_rax);
    FLD32(sa, VK->syscall_args_code) = (u32)code;
    if (VK->syscall_args_original_code != LKL_KABI_ABSENT)
        FLD32(sa, VK->syscall_args_original_code) = (u32)code;
    /* One dispatcher entry whatever the number: the Linux x86-64 table lives in LKL. */
    table = FLDPTR((u8 *)TD_PROC(td) + 0, VK->proc_p_sysent);
    table = FLDPTR(table, VK->sysentvec_sv_table);
    FLDPTR(sa, VK->syscall_args_callp) = table;
    if (VK->syscall_args_narg != LKL_KABI_ABSENT)
        FLD32(sa, VK->syscall_args_narg) = 6;

    args[0] = TF64(tf, tf_rdi);
    args[1] = TF64(tf, tf_rsi);
    args[2] = TF64(tf, tf_rdx);
    args[3] = TF64(tf, tf_r10);
    args[4] = TF64(tf, tf_r8);
    args[5] = TF64(tf, tf_r9);
    args[6] = 0;
    args[7] = 0;
    retval[0] = 0;
    retval[1] = TF64(tf, tf_rdx);
    return 0;
}

/* FreeBSD 11.4/14.4 store the fetched record inside the native thread. */
int
lkl_fetch_syscall_args(void *td)
{
    return vec_fetch_syscall_args(td, (u8 *)td + VK->thread_td_sa);
}

/* Stock 11.0's syscallenter owns the record on its stack and passes it to
 * sv_fetch_syscall_args(td, sa).  Never dereference the absent td_sa offset. */
int
lkl_fetch_syscall_args_stack(void *td, void *sa)
{
    return vec_fetch_syscall_args(td, sa);
}

/* lkl_dispatch returns EJUSTRETURN and has already written every register; the other values only occur
 * when something failed before Linux ran (syscallenter error paths, DEAD). */
void
lkl_set_syscall_retval(void *td, int error)
{
    void *tf = TD_FRAME(td);
#if defined(LKL_PF) && LKL_PF
    vec_pf_retval(td);
#endif

    switch (error) {
    case 0:
    case LKL_VEC_EJUSTRETURN:
        return;
    case LKL_VEC_ERESTART:
        TF64(tf, tf_rip) -= 2;              /* re-execute the syscall instruction */
        return;
    default:
        TF64(tf, tf_rax) = (u64)(-(long long)lkl_dev_errno_bsd_to_linux(error));
        return;
    }
}
