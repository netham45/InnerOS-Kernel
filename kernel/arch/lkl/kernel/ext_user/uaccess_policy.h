/* SPDX-License-Identifier: GPL-2.0 */
/*
 * uaccess_policy.h - which way a user-pointer access of the CURRENT task is routed (pure: tests/core_vec_uaccess_policy_host.c compiles this file).
 *
 * AGENTS.md invariant: a Linux guest address is never a supervisor pointer.  User memory is only ever reached through the Linux MM (page-table walk, fault via
 * handle_mm_fault, the page mapped transiently).  The one raw route is the library-call ABI: lkl_syscall() (the host/loader calling into Linux) passes ordinary
 * host/kernel pointers, on a host-call task that SHARES init's user mm (create_host_task: CLONE_VM from host0) but is not a user process; and a task without a user mm
 * (a kernel thread) passes kernel pointers too.  A user mm is otherwise never accessed raw, whether or not the task is bound to an endpoint:
 *
 *   endpoint-bound task (ext_user_active) or io_thread marker       -> MM
 *   inside lkl_syscall (thread.lkl_hostcall)                          -> RAW   (the pointer is a kernel/host pointer by the ABI, whatever mm the stub shares)
 *   no user mm (current->mm NULL or init_mm)                         -> RAW   (kernel thread: kernel pointers)
 *   a user mm that has the ext_user context (every mm: init_new_context) -> MM   (an UNBOUND task with a user mm: a usermode helper exec'ing, a kthread
 *                                                                       that kthread_use_mm()ed it, exit_mm paths: it walks the Linux page tables)
 *   a user mm without the context (cannot exist: defensive)          -> DENY  (-EFAULT; never raw)
 *
 * History: the old rule was "raw unless (bound AND managed mm)": an unbound task with a user mm (call_usermodehelper -> kernel_execve -> padzero ->
 * __clear_user) memset an unprojected Linux VA from kernel mode, the native fault killed the core (artifacts/coredump-pipe-native14).  The first fix (every
 * unbound user-mm task goes through the MM) broke boot: the host-call stubs share init's mm and pass kernel pointers (artifacts/contract-uaccess, boot errno 14).
 */
#ifndef LKL_EXT_USER_UACCESS_POLICY_H
#define LKL_EXT_USER_UACCESS_POLICY_H

enum lkl_uaccess_route {
	LKL_UA_MM = 0,
	LKL_UA_RAW = 1,
	LKL_UA_DENY = 2,
};

static inline enum lkl_uaccess_route lkl_uaccess_route_of(int active, int io_marker, int hostcall, int has_user_mm, int mm_managed)
{
	if (active || io_marker)
		return LKL_UA_MM;
	if (hostcall || !has_user_mm)
		return LKL_UA_RAW;
	return mm_managed ? LKL_UA_MM : LKL_UA_DENY;
}

#endif
