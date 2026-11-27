/*
 * vec_build.c - lkl_linux64_vec from a clone of the native vector (split with core/entry/vec.c).
 */
#include "vec_internal.h"

static void
put_size(u8 *p, u32 size, u64 v)
{
    if (size == 1)
        *p = (u8)v;
    else if (size == 4)
        *(a32 *)p = (u32)v;
    else if (size == 2)
        *(a16 *)p = (u16)v;
}

int
lkl_vec_linux64_finish(u8 *vec, u8 *table, u32 nentries)
{
    const struct lkl_kabi *k = VK;
    u8 *e;

    if (vec == NULL || table == NULL || nentries == 0 || k->sizeof_sysent == 0 ||
        k->sysentvec_sv_size == LKL_KABI_ABSENT || k->sysentvec_sv_table == LKL_KABI_ABSENT ||
        k->sysentvec_sv_fetch_syscall_args == LKL_KABI_ABSENT || k->sysentvec_sv_sendsig == LKL_KABI_ABSENT ||
        k->sysentvec_sv_set_syscall_retval == LKL_KABI_ABSENT || k->sysentvec_sv_trap == LKL_KABI_ABSENT ||
        k->sysent_sy_call == LKL_KABI_ABSENT || k->sysent_sy_narg == LKL_KABI_ABSENT ||
        k->sysent_sy_thrcnt == LKL_KABI_ABSENT)
        return LKL_EINVAL;

    /* The single dispatcher entry.  A zeroed entry has no audit event, no dtrace ids, no flags
     * (so no SYF_CAPENABLED); sy_thrcnt = SY_THR_STATIC keeps syscall_thread_enter/exit off it. */
    e = table;
    {
        u32 i;
        for (i = 0; i < k->sizeof_sysent; i++)
            e[i] = 0;
    }
    FLDPTR(e, k->sysent_sy_call) = (void *)&lkl_dispatch;
    put_size(e + k->sysent_sy_narg, k->k_SYSENT_NARG_SIZE, 6);
    FLD32(e, k->sysent_sy_thrcnt) = k->k_SY_THR_STATIC;

    FLD32(vec, k->sysentvec_sv_size) = 1;
    FLDPTR(vec, k->sysentvec_sv_table) = table;
    FLDPTR(vec, k->sysentvec_sv_fetch_syscall_args) =
        (k->capabilities & LKL_KABI_CAP_STACK_SYSCALL_ARGS) ?
        (void *)&lkl_fetch_syscall_args_stack : (void *)&lkl_fetch_syscall_args;
    FLDPTR(vec, k->sysentvec_sv_set_syscall_retval) = (void *)&lkl_set_syscall_retval;
    FLDPTR(vec, k->sysentvec_sv_sendsig) = (void *)&lkl_sv_sendsig;
    FLDPTR(vec, k->sysentvec_sv_trap) = (void *)&lkl_sv_trap;
    if (k->sysentvec_sv_thread_detach != LKL_KABI_ABSENT)
        FLDPTR(vec, k->sysentvec_sv_thread_detach) = (void *)&lkl_sv_thread_detach;
    /* sv_onexit / sv_ontdexit / sv_onexec (14.4 only) stay as cloned: the core never relies on them. */
    return 0;
}
