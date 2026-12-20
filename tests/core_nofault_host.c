/* core_nofault_host.c - host test of kernel/arch/lkl/include/asm/lkl_nofault.h, the predicate behind copy_from_kernel_nofault_allowed() in arch/lkl/kernel/stacktrace.c.
 *
 * The 2026-12-20 session crash: the guest's frame-chain watchdog called sched_show_task() on a kworker; print_worker_info() ran copy_from_kernel_nofault(&wq,
 * &pwq->wq, ...) with pwq == NULL, i.e. a load from address 8.  This port has no exception-table fixup (__get_kernel_nofault is a plain load), so the host faulted
 * ("core: FAULT trap=c err=0 cr2=8"), the guest died (dead_reason=3) and the app left for the PS5 dashboard.
 *
 * Here a faithful copy of the upstream print_worker_info() read sequence (mm/maccess.c copy_from_kernel_nofault with the plain-load __get_kernel_nofault of
 * asm/uaccess.h) runs on a worker whose current_pwq is NULL.  With the hook it returns -ERANGE and never loads; without the hook (the OLD behaviour: always true)
 * the load really happens, proven in a forked child that MUST die of SIGSEGV, so the test can fail.  Exit 0 = all passed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../kernel/arch/lkl/include/asm/lkl_nofault.h"

static int g_checks, g_failed;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct pool_workqueue { void *pool; void *wq; };                 /* wq at offset 8, as in the kernel */
struct workqueue_struct { char pad[0x2c0]; char name[24]; };
struct worker { void *current_func; struct pool_workqueue *current_pwq; char desc[24]; };

typedef int (*allowed_fn)(const void *, size_t);
static int allowed_new(const void *p, size_t n) { return lkl_nofault_addr_ok((unsigned long)p, n); }
static int allowed_old(const void *p, size_t n) { (void)p; (void)n; return 1; }   /* the __weak default that was in effect */

/* mm/maccess.c copy_from_kernel_nofault(), u64 loop only (all the callers below are 8-byte pointers), with __get_kernel_nofault as a plain load. */
__attribute__((no_sanitize("undefined", "address")))
static long copy_from_kernel_nofault(allowed_fn allowed, void *dst, const void *src, size_t size)
{
    if (!allowed(src, size))
        return -ERANGE;
    while (size >= 8) {
        *(unsigned long *)dst = *(const volatile unsigned long *)src;
        dst = (char *)dst + 8; src = (const char *)src + 8; size -= 8;
    }
    return 0;
}

/* kernel/workqueue.c print_worker_info(): returns the number of copies the kernel would have made unchecked */
__attribute__((no_sanitize("undefined", "address")))
static int print_worker_info_reads(allowed_fn allowed, struct worker *worker, long *rc_out)
{
    void *fn = NULL;
    struct pool_workqueue *pwq = NULL;
    struct workqueue_struct *wq = NULL;
    char name[24] = { 0 };
    int n = 0;

    rc_out[0] = copy_from_kernel_nofault(allowed, &fn, &worker->current_func, sizeof(fn)); n++;
    rc_out[1] = copy_from_kernel_nofault(allowed, &pwq, &worker->current_pwq, sizeof(pwq)); n++;
    rc_out[2] = copy_from_kernel_nofault(allowed, &wq, &pwq->wq, sizeof(wq)); n++;          /* pwq == NULL: address 8 */
    rc_out[3] = copy_from_kernel_nofault(allowed, name, wq->name, sizeof(name) - 1); n++;   /* wq == NULL: the name offset */
    return n;
}

int main(void)
{
    struct worker idle = { .current_func = NULL, .current_pwq = NULL };     /* a kworker between work items */
    struct workqueue_struct wqs = { .name = "events_unbound" };
    struct pool_workqueue pwq = { .pool = NULL, .wq = &wqs };
    struct worker busy = { .current_func = (void *)0x1234, .current_pwq = &pwq };
    long rc[4];

    /* the predicate */
    CHECK(offsetof(struct pool_workqueue, wq) == 8);
    CHECK(!lkl_nofault_addr_ok(0, 8));
    CHECK(!lkl_nofault_addr_ok(8, 8));                               /* the crash: &pwq->wq of a NULL pwq */
    CHECK(!lkl_nofault_addr_ok(offsetof(struct workqueue_struct, name), 23));   /* &wq->name of a NULL wq */
    CHECK(!lkl_nofault_addr_ok(LKL_NOFAULT_FLOOR - 1, 1));
    CHECK(lkl_nofault_addr_ok(LKL_NOFAULT_FLOOR, 1));
    CHECK(lkl_nofault_addr_ok(0xffffff8021b9d450ul, 8));             /* a real kernel pointer of the session */
    CHECK(lkl_nofault_addr_ok(0xffff89576f90eea0ul, 8));
    CHECK(!lkl_nofault_addr_ok(~0ul - 3, 8));                        /* wraps */
    CHECK(lkl_nofault_addr_ok(0x7fffffff0000ul, 0));
    CHECK(lkl_nofault_addr_ok((unsigned long)&busy, sizeof(busy)));  /* ordinary host data */

    /* the idle worker: every read after the first two is refused, not performed */
    CHECK(print_worker_info_reads(allowed_new, &idle, rc) == 4);
    CHECK(rc[0] == 0 && rc[1] == 0 && rc[2] == -ERANGE && rc[3] == -ERANGE);
    /* a worker running a work item still reads everything */
    CHECK(print_worker_info_reads(allowed_new, &busy, rc) == 4);
    CHECK(rc[0] == 0 && rc[1] == 0 && rc[2] == 0 && rc[3] == 0);

    /* the OLD behaviour (hook always true) faults on the idle worker: the test can fail */
    {
        pid_t p;
        int st = 0;

        p = fork();
        if (p == 0) { signal(SIGSEGV, SIG_DFL); print_worker_info_reads(allowed_old, &idle, rc); _exit(0); }
        waitpid(p, &st, 0);
        CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    }

    printf("core_nofault_host: %d checks, %d failed\n", g_checks, g_failed);
    puts(g_failed ? "FAIL" : "OK");
    return g_failed ? 1 : 0;
}
