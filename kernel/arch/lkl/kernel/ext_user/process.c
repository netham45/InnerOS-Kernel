// SPDX-License-Identifier: GPL-2.0
/*
 * Stock Linux process lifecycle for LKL external-user tasks.
 *
 * Linux owns task, mm, signal, file and wait state.  This file only records
 * the native lifecycle operation that must be completed before the new user
 * register image can run in a FreeBSD runner.
 */
#include <linux/binfmts.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/signal.h>
#include <linux/string.h>
#include <uapi/linux/sched.h>

#include <asm/cpu.h>
#include <asm/ext_user.h>
#include <asm/ext_user_cpu_held.h>
#include <asm/external_tasks.h>
#include <asm/thread_info.h>

#include "xstate.h"
#include "ldt.h"
#include "ia32.h"
#define LKL_X64_USER_CS                 0x33UL
#define LKL_X64_USER_SS                 0x2bUL
#define LKL_X64_USER_RFLAGS             0x202UL
#define LKL_X64_XSAVE_SIZE              576U
#define LKL_X64_XFEATURE_FPSSE          3ULL
#define LKL_X64_FCW_DEFAULT             0x037fU
#define LKL_X64_MXCSR_DEFAULT           0x1f80U
#define LKL_X64_MXCSR_MASK_DEFAULT      0x0000ffbfU
#define LKL_X64_MXCSR_OFFSET            24U
#define LKL_X64_MXCSR_MASK_OFFSET       28U

/* Existing external-task ownership transition, exported by the lower patch. */
extern int lkl_external_task_commit(struct lkl_external_task *task);

static void regs_to_external(const struct task_struct *task,
                             struct lkl_ext_user_regs *out)
{
        const struct pt_regs *regs = task_pt_regs(task);

        out->r15 = regs->r15;
        out->r14 = regs->r14;
        out->r13 = regs->r13;
        out->r12 = regs->r12;
        out->rbp = regs->bp;
        out->rbx = regs->bx;
        out->r11 = regs->r11;
        out->r10 = regs->r10;
        out->r9 = regs->r9;
        out->r8 = regs->r8;
        out->rax = regs->ax;
        out->rcx = regs->cx;
        out->rdx = regs->dx;
        out->rsi = regs->si;
        out->rdi = regs->di;
        out->orig_rax = regs->orig_ax;
        out->rip = regs->ip;
        out->cs = regs->cs;
        out->rflags = regs->flags;
        out->rsp = regs->sp;
        out->ss = regs->ss;
        out->fs_base = task->thread.fs_base;
        out->gs_base = task->thread.gs_base;
        lkl_ldt_export((struct task_struct *)task, out);
}

static void reset_xstate(struct lkl_ext_user_xstate *xstate)
{
        memset(xstate, 0, sizeof(*xstate));
        xstate->size = LKL_X64_XSAVE_SIZE;
        xstate->xfeatures = LKL_X64_XFEATURE_FPSSE;
        *(u16 *)&xstate->data[0] = LKL_X64_FCW_DEFAULT;
        *(u32 *)&xstate->data[LKL_X64_MXCSR_OFFSET] = LKL_X64_MXCSR_DEFAULT;
        *(u32 *)&xstate->data[LKL_X64_MXCSR_MASK_OFFSET] =
                LKL_X64_MXCSR_MASK_DEFAULT;
        *(u64 *)&xstate->data[512] = LKL_X64_XFEATURE_FPSSE;
}

static void abort_unpublished_child(struct task_struct *task)
{
        send_sig(SIGKILL, task, 1);
        if (READ_ONCE(task->__state) == TASK_NEW)
                wake_up_new_task(task);
}

unsigned long lkl_ext_user_task_size_of(const struct task_struct *task)
{
	return READ_ONCE(task->thread.ia32_process) ? 0xffffe000UL :
		LKL_EXT_USER_TASK_SIZE;
}

unsigned long lkl_ext_user_task_size(void)
{
	return lkl_ext_user_task_size_of(current);
}

int lkl_ext_user_umip_ldt(struct lkl_external_task *handle)
{
	struct task_struct *task = lkl_ext_user_task_struct_unbound(handle);
	struct mm_struct *mm = task ? READ_ONCE(task->mm) : NULL;

	/* The caller pins its own bound task; a concurrent modify_ldt may
	 * replace the table, but reading its publication serial needs no
	 * dereference of the table being replaced. */
	return mm && READ_ONCE(mm->context.ldt_serial) != 0;
}

void lkl_set_personality(bool compat)
{
	current->thread.ia32_process = compat;
	current->thread.ia32_syscall = compat;
}

int lkl_ext_user_ia32_task(struct lkl_external_task *handle)
{
	struct task_struct *task = lkl_ext_user_task_struct_unbound(handle);

	return task ? READ_ONCE(task->thread.ia32_process) : -EINVAL;
}

void start_thread(struct pt_regs *regs, unsigned long entry,
                  unsigned long stack)
{
        struct lkl_ext_user_lifecycle *lifecycle = &current->thread.lifecycle;
        lkl_ldt_init_native_selectors(current);

        memset(regs, 0, sizeof(*regs));
        regs->orig_ax = -1UL;
        regs->ip = entry;
        /* The native 64-bit selectors the task entered with (the register image carries real selectors); the Linux constants only before any entry. */
        regs->cs = current->thread.cs64 ? current->thread.cs64 : LKL_X64_USER_CS;
        regs->flags = LKL_X64_USER_RFLAGS;
        regs->sp = stack;
        regs->ss = current->thread.ss64 ? current->thread.ss64 : LKL_X64_USER_SS;
        current->thread.fs_base = 0;
        current->thread.gs_base = 0;
        current->thread.fs_sel = 0;
        current->thread.gs_sel = 0;
        current->thread.fs_nat = 0;
        current->thread.gs_nat = 0;
        current->thread.fs_hint = current->thread.gs_hint = 0;
        memset(current->thread.tls, 0, sizeof(current->thread.tls));	/* exec clears the TLS slots (flush_thread) */
        memset(current->thread.tls_alias, 0, sizeof(current->thread.tls_alias));
        current->thread.fault.pending = false;
        reset_xstate(&current->thread.xstate);
        /* start_thread cannot return errno; preserve it for the entry caller. */
        lkl_ext_user_push_xstate(current);

        memset(lifecycle, 0, sizeof(*lifecycle));
        lifecycle->action = LKL_EXT_USER_EXEC_IMAGE_READY;
        lifecycle->flags = current->thread.ext_user_exec_inplace ?
                LKL_EXT_USER_EXEC_INPLACE : 0;
        current->thread.ext_user_exec_inplace = false;
        lifecycle->pid = task_tgid_nr(current);
        lifecycle->tid = task_pid_nr(current);
        regs_to_external(current, &lifecycle->regs);
        current->thread.lifecycle_child_task = NULL;
        current->thread.lifecycle_pending = true;
        current->thread.lifecycle_taken = false;
}

void lkl_compat_start_thread(struct pt_regs *regs, unsigned long entry,
			     unsigned long stack)
{
	u64 cs = 0x23;

	start_thread(regs, entry, stack);
	if (lkl_cs_from_linux(current, &cs)) {
		current->thread.xstate_error = -EINVAL;
		return;
	}
	regs->cs = cs;
	current->thread.lifecycle.regs.cs = cs;
}

int lkl_ext_user_copy_thread(struct task_struct *task,
                             const struct kernel_clone_args *args)
{
        struct pt_regs *childregs;
        int ret;

        if (!task || !args || !lkl_ext_user_active())
                return -EINVAL;
        if (current->thread.lifecycle_pending ||
            current->thread.lifecycle_child_task)
                return -EBUSY;

        childregs = task_pt_regs(task);
        *childregs = *task_pt_regs(current);
        childregs->ax = 0;
        if (args->stack)
                childregs->sp = args->stack;
        /* dup_task_struct copied the parent's endpoint cookie, not ownership. */
        memset(&task->thread.xstate_ops, 0, sizeof(task->thread.xstate_ops));
        task->thread.xstate_ctx = (struct lkl_native_thread){};
        task->thread.xstate_error = 0;
        ret = lkl_ext_user_pull_xstate(current);
        if (ret)
                return ret;
        task->thread.xstate.size = current->thread.xstate.size;
        task->thread.xstate.reserved = current->thread.xstate.reserved;
        task->thread.xstate.xfeatures = current->thread.xstate.xfeatures;
        memcpy(task->thread.xstate.data, current->thread.xstate.data,
               current->thread.xstate.size);
        task->thread.fs_base = current->thread.fs_base;
        task->thread.gs_base = current->thread.gs_base;
        task->thread.fs_sel = current->thread.fs_sel;
        task->thread.gs_sel = current->thread.gs_sel;
        task->thread.fs_nat = current->thread.fs_nat;
        task->thread.gs_nat = current->thread.gs_nat;
        task->thread.fs_hint = current->thread.fs_hint;
        task->thread.gs_hint = current->thread.gs_hint;
        if (args->flags & CLONE_SETTLS) {
                if (!task->thread.ia32_process) {
                        task->thread.fs_base = args->tls;
                        task->thread.fs_sel = 0;
                }
        }
        /* The TLS array: the child starts with its parent's entries; an ELF32 CLONE_SETTLS descriptor (a user_desc) replaces one.  A child that shares the mm takes its own aliases, a fork
         * child keeps the indices of its copy of the table (ext_user/ldt.c lkl_tls_clone). */
        ret = lkl_tls_clone(task, args->flags, (args->flags & CLONE_SETTLS) && task->thread.ia32_process ? args->tls : 0);
        if (ret)
                return ret;
        /* A thread shares its native process (and so its native LDT); any other child is a new native process with an empty LDT, filled at its first entry. */
        if (!(args->flags & CLONE_THREAD)) {
                task->thread.ldt_applied = 0;
                task->thread.ldt_applied_n = 0;
        }
        memset(&task->thread.fault, 0, sizeof(task->thread.fault));
        memset(&task->thread.lifecycle, 0, sizeof(task->thread.lifecycle));
        task->thread.lifecycle_child_task = NULL;
        task->thread.ext_user_active = false;
        task->thread.lifecycle_pending = false;
        task->thread.lifecycle_taken = false;
        task->thread.ext_user_signal_deliveries = 0;
        task->thread.ext_user_signal_returns = 0;
#ifdef CONFIG_LKL_SMP
	if (lkl_sched_host_priority_alloc(task))
		return -ENOMEM;
#endif
        set_tsk_thread_flag(task, TIF_HOST_THREAD);
#ifdef CONFIG_LKL_SMP
	/* Native fork/clone inherits the creator's host priority, not the
	 * child's Linux class/nice after RESET_ON_FORK. */
	WRITE_ONCE(task->thread.host_priority.requested, 0);
	WRITE_ONCE(task->thread.host_priority.applied, 0);
	lkl_sched_host_priority_changed(task);
#endif

        current->thread.lifecycle.flags = args->flags;
        current->thread.lifecycle.tls = task->thread.fs_base;
        current->thread.lifecycle_child_task = task;
        return 0;
}


bool lkl_ext_user_defer_child_start(void)
{
        return lkl_ext_user_active();
}


long lkl_ext_user_post_syscall(struct lkl_external_task *handle,
                               struct lkl_ext_user_regs *regs)
{
        struct lkl_ext_user_lifecycle *lifecycle;
        struct lkl_external_task *child_handle;
        struct task_struct *child;
        u64 flags;
        int ret;

        if (!handle || !regs || !lkl_ext_user_active())
                return -EINVAL;
        if (current->thread.xstate_error)
                return current->thread.xstate_error;
        lifecycle = &current->thread.lifecycle;
        child = current->thread.lifecycle_child_task;
        if (!child)
                return current->thread.lifecycle_pending ? lifecycle->action : 0;
        if ((s64)regs->rax < 0) {
                current->thread.lifecycle_child_task = NULL;
                memset(lifecycle, 0, sizeof(*lifecycle));
                return 0;
        }
        flags = lifecycle->flags;
        if ((pid_t)regs->rax != task_pid_vnr(child)) {
                current->thread.lifecycle_child_task = NULL;
                abort_unpublished_child(child);
                memset(lifecycle, 0, sizeof(*lifecycle));
                return -EIO;
        }
        {
                u64 acct_t0 = lkl_cpu_acct_tsc();

                ret = lkl_ext_user_adopt_task(handle, child, flags,
                                              &child_handle);
                lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_CLONE_ADOPT,
                                    lkl_cpu_acct_tsc() - acct_t0, 0);
        }
        if (ret) {
                current->thread.lifecycle_child_task = NULL;
                abort_unpublished_child(child);
                memset(lifecycle, 0, sizeof(*lifecycle));
                return ret;
        }
        lifecycle->action = flags & CLONE_THREAD ?
                LKL_EXT_USER_NEW_THREAD : LKL_EXT_USER_FORK_CHILD;
        lifecycle->pid = task_tgid_nr(child);
        lifecycle->tid = task_pid_nr(child);
        lifecycle->exit_code = 0;
        lifecycle->exit_signal = child->exit_signal;
        lifecycle->tls = child->thread.fs_base;
        lifecycle->child = child_handle;
        regs_to_external(child, &lifecycle->regs);
        current->thread.lifecycle_pending = true;
        current->thread.lifecycle_taken = false;
        return lifecycle->action;
}

long lkl_ext_user_post_exit(struct lkl_external_task *handle)
{
        struct lkl_ext_user_lifecycle *lifecycle;
        struct task_struct *task;
        int ret;

        if (!handle)
                return -EINVAL;
        task = lkl_ext_user_task_struct_unbound(handle);
        if (task)
                task = lkl_ext_user_task_struct(handle);
        if (!task)
                return -EPERM;
        lifecycle = &task->thread.lifecycle;
        memset(lifecycle, 0, sizeof(*lifecycle));
        lifecycle->action = LKL_EXT_USER_EXIT;
        /*
         * Lifecycle identities are the global (init_pid_ns) numbers, the same
         * ones lkl_external_task_get_identity() and find_get_task() use, so
         * the host never compares namespace-relative IDs (a task in a nested
         * pid namespace, e.g. a browser sandbox, has different vnr IDs).
         * release_task() detaches the PID links before an external driver's
         * deferred EXIT action can be collected; the cached IDs read here
         * remain valid through final task_struct release, and de_thread()
         * also updates task->pid when it exchanges leader TIDs.
         */
        lifecycle->pid = task_tgid_nr(task);
        lifecycle->tid = task_pid_nr(task);
        if (lifecycle->pid <= 0)
                lifecycle->pid = READ_ONCE(task->tgid);
        if (lifecycle->tid <= 0)
                lifecycle->tid = READ_ONCE(task->pid);
        lifecycle->flags = task->exit_code & 0x80 ?
                LKL_EXT_USER_EXIT_CORE_DUMP : 0;
        lifecycle->exit_code = (task->exit_code >> 8) & 0xff;
        lifecycle->exit_signal = task->exit_code & 0x7f;
        task->thread.lifecycle_child_task = NULL;
        task->thread.lifecycle_pending = true;
        task->thread.lifecycle_taken = false;
        ret = lkl_ext_user_task_exited(handle);
        return ret ? ret : LKL_EXT_USER_EXIT;
}

int lkl_ext_user_take_lifecycle_cpu_held(struct lkl_external_task *handle,
                                         struct lkl_ext_user_lifecycle *lifecycle)
{
        struct task_struct *task;

        if (!handle || !lifecycle)
                return -EINVAL;
        task = lkl_ext_user_task_struct_unbound(handle);
        if (!task || !task->thread.lifecycle_pending ||
            task->thread.lifecycle_taken)
                return !task ? -EPERM : -EAGAIN;
        *lifecycle = task->thread.lifecycle;
        task->thread.lifecycle_taken = true;
        return 0;
}

int lkl_ext_user_take_lifecycle(struct lkl_external_task *handle,
                                struct lkl_ext_user_lifecycle *lifecycle)
{
        int ret;

        if (!handle || !lifecycle)
                return -EINVAL;
        ret = lkl_cpu_get();

        if (ret < 0)
                return ret;
        ret = lkl_ext_user_take_lifecycle_cpu_held(handle, lifecycle);
        lkl_cpu_put();
        return ret;
}

int lkl_ext_user_lifecycle_started_cpu_held(struct lkl_external_task *handle,
                                           enum lkl_ext_user_action action)
{
        struct lkl_external_task *child = NULL;
        struct task_struct *task;
        int ret;

        if (!handle || action <= LKL_EXT_USER_RESUME ||
            action > LKL_EXT_USER_FORK_CHILD)
                return -EINVAL;
        task = lkl_ext_user_task_struct_unbound(handle);
        if (!task || !task->thread.lifecycle_pending ||
            !task->thread.lifecycle_taken ||
            task->thread.lifecycle.action != action) {
                ret = !task ? -EPERM : -EINVAL;
                goto out;
        }
        if (action == LKL_EXT_USER_NEW_THREAD ||
            action == LKL_EXT_USER_FORK_CHILD)
                child = task->thread.lifecycle.child;

        if (child) {
                ret = lkl_external_task_commit_cpu_held(child);
                if (ret)
                        return ret;
        }
        task = lkl_ext_user_task_struct_unbound(handle);
        if (!task || !task->thread.lifecycle_pending ||
            task->thread.lifecycle.action != action ||
            task->thread.lifecycle.child != child) {
                ret = -EIO;
                goto out;
        }
        task->thread.lifecycle_child_task = NULL;
        memset(&task->thread.lifecycle, 0, sizeof(task->thread.lifecycle));
        task->thread.lifecycle_pending = false;
        task->thread.lifecycle_taken = false;
        ret = 0;
out:
        return ret;
}

int lkl_ext_user_lifecycle_started(struct lkl_external_task *handle,
                                   enum lkl_ext_user_action action)
{
#ifdef CONFIG_LKL_SMP
        bool commit_child = action == LKL_EXT_USER_NEW_THREAD ||
                            action == LKL_EXT_USER_FORK_CHILD;
        int ret = commit_child ? lkl_host_control_begin() : lkl_cpu_get();
#else
        int ret = lkl_cpu_get();
#endif

        if (ret < 0)
                return ret;
        ret = lkl_ext_user_lifecycle_started_cpu_held(handle, action);
#ifdef CONFIG_LKL_SMP
        if (commit_child)
                lkl_host_control_end();
        else
                lkl_cpu_put();
#else
        lkl_cpu_put();
#endif
        return ret;
}

int lkl_ext_user_lifecycle_abort(struct lkl_external_task *handle)
{
        struct lkl_external_task *child;
        struct task_struct *task;
        int ret = lkl_cpu_get();

        if (ret < 0)
                return ret;
        task = lkl_ext_user_task_struct_unbound(handle);
        if (!task || !task->thread.lifecycle_pending ||
            !task->thread.lifecycle_taken ||
            (task->thread.lifecycle.action != LKL_EXT_USER_NEW_THREAD &&
             task->thread.lifecycle.action != LKL_EXT_USER_FORK_CHILD) ||
            !task->thread.lifecycle.child) {
                ret = !task ? -EPERM : -EINVAL;
                lkl_cpu_put();
                return ret;
        }
        child = task->thread.lifecycle.child;
        task->thread.lifecycle_child_task = NULL;
        memset(&task->thread.lifecycle, 0, sizeof(task->thread.lifecycle));
        task->thread.lifecycle_pending = false;
        task->thread.lifecycle_taken = false;
        /*
         * The record is cleared; the lease is released BEFORE the rollback: lkl_external_task_rollback() takes the lease itself and then switches tasks
         * (exit_commit_locked, switch_to_host_task), which requires cpu.count == 1.  Called with the lease held here it nested to count 2 and the
         * first switch hit lkl_bug("bad count while changing owner"): any failed native thread/fork child creation (native memory exhausted: ~2100
         * threads on an 11.4 VM, an ENOMEM from kern_thr_alloc / the host stack pool) killed the whole core (DEAD, dead_reason 1) instead of failing
         * the clone with ENOMEM.
         */
        lkl_cpu_put();
        /* The child was never published: undo its creation (needs the parent bound to this thread). */
        return lkl_external_task_rollback(child);
}

long lkl_ext_user_exec_cpu_held(struct lkl_external_task *handle, const char *path,
                              const char *const argv[], const char *const envp[])
{
        struct task_struct *task;
        int ret;

        if (!handle || !path || !argv || !envp)
                return -EINVAL;
        ret = lkl_ext_user_begin_cpu_held(handle);
        if (ret)
                return ret;
        task = lkl_ext_user_task_struct(handle);
        if (!task) {
                ret = -EPERM;
                goto out;
        }
        if (task->thread.lifecycle_pending ||
            task->thread.lifecycle_child_task) {
                ret = -EBUSY;
                goto out;
        }
        ret = kernel_execve(path, argv, envp);
        if (!ret && task->thread.xstate_error)
                ret = task->thread.xstate_error;
        if (!ret && task->thread.lifecycle_pending &&
            task->thread.lifecycle.action == LKL_EXT_USER_EXEC_IMAGE_READY)
                ret = LKL_EXT_USER_EXEC_IMAGE_READY;
out:
        lkl_ext_user_end_cpu_held(handle);
        return ret;
}

long lkl_ext_user_exec(struct lkl_external_task *handle, const char *path,
                     const char *const argv[], const char *const envp[])
{
        long ret = lkl_cpu_get();

        if (ret < 0)
                return ret;
        ret = lkl_ext_user_exec_cpu_held(handle, path, argv, envp);
        lkl_cpu_put();
        return ret;
}
