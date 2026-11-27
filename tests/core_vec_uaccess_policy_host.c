/* Host test of kernel/arch/lkl/kernel/ext_user/uaccess_policy.h: the routing of a user-pointer access.  Every combination of the four inputs against an
 * independent table, plus the named situations (usermode helper, kthread_use_mm, host call, io_thread, bound endpoint). */
#include <stdio.h>
#include "uaccess_policy.h"

static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    /* independent reference over all 32 inputs: index = active | io<<1 | hostcall<<2 | user_mm<<3 | managed<<4 */
    for (int i = 0; i < 32; i++) {
        int active = i & 1, io = (i >> 1) & 1, host = (i >> 2) & 1, um = (i >> 3) & 1, mg = (i >> 4) & 1;
        enum lkl_uaccess_route want;

        if (active || io)
            want = LKL_UA_MM;                   /* an endpoint task / io_uring worker: always the Linux MM */
        else if (host)
            want = LKL_UA_RAW;                  /* lkl_syscall: host pointers, whatever mm the stub shares */
        else if (!um)
            want = LKL_UA_RAW;                  /* kernel thread: kernel pointers */
        else if (mg)
            want = LKL_UA_MM;                   /* UNBOUND task with a managed user mm: usermode helper exec, kthread_use_mm, exit paths */
        else
            want = LKL_UA_DENY;                 /* a user mm without the context: never raw */
        CHECK(lkl_uaccess_route_of(active, io, host, um, mg) == want);
    }
    /* the invariant: a task with a user mm that is neither a host call nor ... is never routed raw */
    for (int i = 0; i < 32; i++)
        if (((i >> 3) & 1) && !((i >> 2) & 1))
            CHECK(lkl_uaccess_route_of(i & 1, (i >> 1) & 1, 0, 1, (i >> 4) & 1) != LKL_UA_RAW);
    /* named situations */
    CHECK(lkl_uaccess_route_of(0, 0, 0, 1, 1) == LKL_UA_MM);   /* call_usermodehelper_exec_async -> kernel_execve -> padzero -> __clear_user: the P0 */
    CHECK(lkl_uaccess_route_of(0, 0, 1, 1, 1) == LKL_UA_RAW);  /* lkl_syscall stub sharing init's mm (boot: mount with kernel pointers) */
    CHECK(lkl_uaccess_route_of(0, 0, 0, 0, 0) == LKL_UA_RAW);  /* a kernel thread */
    CHECK(lkl_uaccess_route_of(1, 0, 0, 1, 1) == LKL_UA_MM);   /* an endpoint task */
    CHECK(lkl_uaccess_route_of(0, 1, 0, 1, 1) == LKL_UA_MM);   /* io_uring worker */
    printf("{\"test\":\"core_vec_uaccess_policy_host\",\"checks\":%d,\"failures\":%d}\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
