/*
 * storage.c - LKL_CTL_STORAGE: the guest's data on its disks before the controller is suspended or killed.
 *
 * Linux does the work on a kworker (kernel/arch/lkl/kernel/storage.c).  The request needs the launcher's binding and a CPU lease,
 * which have no bound of their own, so a kernel thread makes it and the caller only waits for the two answers.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_proc.h"
#include "lkl_kimports.h"

extern long lkl_storage_request(int freeze);
extern int lkl_storage_answer(long ticket);

#define POLL_MS 5u

static lkl_u32 storage_active;          /* one request at a time */
static lkl_u32 worker_done = 1;
static long worker_ticket;
static int worker_freeze;

static int request_bound(void *unused)
{
    (void)unused;
    __atomic_store_n(&worker_ticket, lkl_storage_request(worker_freeze), __ATOMIC_RELAXED);
    return 0;
}

static int request_body(void *unused)
{
    return lkl_proc_launcher_run(request_bound, unused);
}

static void storage_worker(void *unused)
{
    (void)unused;
    if (lkl_core_guarded((void *)0, request_body, (void *)0) != 0)
        __atomic_store_n(&worker_ticket, -1, __ATOMIC_RELAXED);
    lkl_core_host_ops.thread_detach();
    __atomic_store_n(&worker_done, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&worker_done);
}

static int answer_errno(int r)
{
    return r > 0 ? LKL_EBUSY : r < 0 ? LKL_EIO : 0;
}

int lkl_core_storage_busy(void)
{
    return !__atomic_load_n(&worker_done, __ATOMIC_ACQUIRE);
}

static int storage_run(lkl_u32 cmd, lkl_u32 timeout_ms)
{
    const lkl_u64 start = lkl_core_host_ops.time();
    const lkl_u64 end = start + (lkl_u64)timeout_ms * 1000000ull;
    /* Starting it is quick unless every guest CPU is busy; the caller asked not to wait for the rest. */
    const lkl_u32 request_ms = timeout_ms ? timeout_ms : 1000;
    lkl_u32 never = 0;
    long ticket;
    int r;

    if (lkl_core_storage_busy())
        return LKL_EBUSY;
    worker_freeze = cmd == LKL_STORAGE_FREEZE;
    __atomic_store_n(&worker_done, 0, __ATOMIC_RELEASE);
    if (!lkl_host_thread_create_bounded(storage_worker, (void *)0, request_ms)) {
        __atomic_store_n(&worker_done, 1, __ATOMIC_RELEASE);
        return LKL_EBUSY;
    }
    if (lkl_core_storage_busy())
        (void)lkl_host_wait_ms_teardown(&worker_done, 0, request_ms);
    if (lkl_core_storage_busy())
        return LKL_EBUSY;
    ticket = __atomic_load_n(&worker_ticket, __ATOMIC_RELAXED);
    if (ticket < 0)
        return LKL_EIO;
    while ((r = lkl_storage_answer(ticket)) > 0 && lkl_core_host_ops.time() < end) {
        if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
            return LKL_ENXIO;
        (void)lkl_host_wait_ms_teardown(&never, 0, POLL_MS);
    }
    return answer_errno(r);
}

int lkl_core_storage(lkl_u32 cmd, lkl_u32 timeout_ms)
{
    int e;

    if (cmd != LKL_STORAGE_SYNC && cmd != LKL_STORAGE_FREEZE)
        return LKL_EINVAL;
    if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING || !lkl_ld32(&lkl_keep.proc_up))
        return LKL_ENXIO;
    if (!lkl_cas32(&storage_active, 0, 1))
        return LKL_EBUSY;
    e = storage_run(cmd, timeout_ms);
    lkl_st32(&storage_active, 0);
    return e;
}

long lkl_core_storage_freeze_bound(void)
{
    const long ticket = lkl_storage_request(1);
    lkl_u32 never = 0;
    int r;

    if (ticket < 0)
        return ticket;
    while ((r = lkl_storage_answer(ticket)) > 0 && lkl_host_wait_ms(&never, 0, POLL_MS) == 2)
        ;                               /* DEAD ends the wait: HALT's own bound declares it */
    return r;
}
