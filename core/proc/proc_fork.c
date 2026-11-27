/*
 * proc_fork.c - FORK_CHILD (plan 3.5): a Linux fork/vfork/clone-without-CLONE_THREAD created a child task; give it
 * its own endpoint process (lkl-spawn kthread -> fork1 from the kproc, vmspace + placeholder, bind, vmproj attach,
 * xstate, lifecycle_started on the PARENT which commits the child).  Runs on the parent's BSD thread.  CLONE_VM
 * children get a second, separate vmproj on their own vmspace; the Linux mm is shared and the kernel fans
 * UNMAP/PROTECT out to both opaques (plan 4.1).  vfork parks the parent in Linux until the child execs or exits.
 */
#include "proc_internal.h"

int
proc_fork_child(void *td, struct lkl_endpoint *parent, struct lkl_vec_regs *regs)
{
    struct lkl_et_lifecycle lc;
    const u8 *comm = (const u8 *)TD_PROC(td) + VK->proc_p_comm;
    char name[20];
    int pid = 0, err, r;
    unsigned i;

    r = lkl_ext_user_take_lifecycle(parent->handle, &lc);
    if (r < 0 || lc.action != LKL_EXT_USER_FORK_CHILD || lc.child == NULL) {
        PST(fork_failed);
        regs->rax = (u64)(-(long long)LKL_VEC_ENOSYS_LINUX);
        return LKL_VEC_RESUME;
    }
    {
        char c16[16];

        if (lkl_external_task_get_comm(lc.child, c16) == 0) {              /* the Linux comm of the child (inherits the parent's) */
            for (i = 0; i < 15 && c16[i] != '\0'; i++)
                name[i] = c16[i];
        } else {
            for (i = 0; i < 19 && comm[i] != 0; i++)
                name[i] = (char)comm[i];
        }
        name[i] = '\0';
    }
    err = PROC_INJECT(PI_FORK_CREATE) ? LKL_ENOMEM : lkl_endpoint_create(lc.child, parent->handle, LKL_EXT_USER_FORK_CHILD, &lc.regs, name, &pid);
    if (err != 0) {
        PST(fork_failed);
        (void)lkl_ext_user_lifecycle_abort(parent->handle);   /* rolls the prepared child back, clears the parent's record */
        regs->rax = (u64)(-(long long)LKL_ENOMEM);
        return LKL_VEC_RESUME;
    }
    PST(forks);
    {   /* LKL_BOOT_F_TRACE: the child's caller-visible pid; the lifecycle record precedes any syscall record of the child */
        struct lkl_et_identity cid;
        int cpid = pid;

        if (vec_trace_on() && lkl_external_task_get_identity(lc.child, &cid) == 0)
            cpid = cid.ns_pid > 0 ? cid.ns_pid : cid.thread_group_id;
        vec_trace_fork(&parent->kt, cpid, 0);
    }
    if (lc.flags & LNX_CLONE_VFORK) {
        PST(vforks);
        /* Parent stays in Linux (killable) until the child execs or exits; then lkl_ext_user_resume delivers signals. */
        return lkl_vec_vfork_wait(td, &parent->kt, regs) ? LKL_VEC_NORETURN : LKL_VEC_DONE;
    }
    return LKL_VEC_RESUME;
}
