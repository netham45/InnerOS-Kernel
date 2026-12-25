/*
 * storage.c - LKL_CTL_STORAGE: the guest's data on its disks before the controller is suspended or killed.
 *
 * Linux does the work on kworkers (kernel/arch/lkl/kernel/storage.c).  Waking them needs the launcher's binding and a CPU lease,
 * which have no bound of their own, so a kernel thread does it and the caller only waits for the answer.
 *
 * The controller is also the GPU server: a guest that draws on without it gets errors for everything it asks.  So a freeze ends with the
 * drawing: what the server has is finished, the rest waits.  The disks come first: writing them can need memory that only the server gives back.
 */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_proc.h"
#include "lkl_kimports.h"
#include "lkl_dev.h"

extern lkl_u32 lkl_storage_want(int freeze);
extern long lkl_storage_kick(void);
extern int lkl_storage_answer(lkl_u32 ticket);

#define POLL_MS 5u
#define GPU_FINISH_MS 1000u             /* longer only when the work waits for the guest */
#define START_MS 1000u                  /* for a caller that does not wait: the thread starts at once unless every guest CPU is busy */

static lkl_u32 worker_done = 1;
static int worker_err;

static int kick_bound(void *unused)
{
    (void)unused;
    return lkl_storage_kick() < 0;
}

static int kick_body(void *unused)
{
    return lkl_proc_launcher_run(kick_bound, unused);
}

static void storage_worker(void *unused)
{
    (void)unused;
    __atomic_store_n(&worker_err, lkl_core_guarded((void *)0, kick_body, (void *)0), __ATOMIC_RELAXED);
    lkl_core_host_ops.thread_detach();
    __atomic_store_n(&worker_done, 1, __ATOMIC_RELEASE);
    lkl_host_wake(&worker_done);
}

int lkl_core_storage_busy(void)
{
    return !__atomic_load_n(&worker_done, __ATOMIC_ACQUIRE);
}

/* A worker of an earlier request that has not reached Linux yet carries this one along; one that has may be too early for it, so a
 * worker is started after it. */
int lkl_core_storage(lkl_u32 cmd, lkl_u32 timeout_ms)
{
    lkl_u64 now, end;
    lkl_u32 ticket;
    int r, kicked = 0;

    if (cmd != LKL_STORAGE_SYNC && cmd != LKL_STORAGE_FREEZE)
        return LKL_EINVAL;
    if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING || !lkl_ld32(&lkl_keep.proc_up))
        return LKL_ENXIO;
    now = lkl_core_host_ops.time();
    end = now + (lkl_u64)(timeout_ms ? timeout_ms : START_MS) * 1000000ull;
    ticket = lkl_storage_want(cmd == LKL_STORAGE_FREEZE);
    while ((r = lkl_storage_answer(ticket)) > 0) {
        if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
            return LKL_ENXIO;
        now = lkl_core_host_ops.time();
        if (now >= end)
            return LKL_EBUSY;
        if (!kicked && lkl_cas32(&worker_done, 1, 0)) {
            if (!lkl_host_thread_create_bounded(storage_worker, (void *)0, (lkl_u32)((end - now) / 1000000ull) + 1)) {
                __atomic_store_n(&worker_done, 1, __ATOMIC_RELEASE);
                return LKL_EBUSY;
            }
            kicked = 1;
        } else if (kicked && !lkl_core_storage_busy()) {
            if (__atomic_load_n(&worker_err, __ATOMIC_RELAXED))
                return LKL_EIO;
            if (!timeout_ms)
                return LKL_EBUSY;
        }
        (void)lkl_host_wait_ms_teardown(&worker_done, lkl_ld32(&worker_done), POLL_MS);
    }
    return r ? LKL_EIO : 0;
}

int lkl_core_storage_ctl(lkl_u32 cmd, lkl_u32 timeout_ms)
{
    lkl_u64 start, now;
    lkl_u32 never = 0;
    int e;

    if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
        return LKL_ENXIO;
    start = lkl_core_host_ops.time();
    if (cmd == LKL_STORAGE_SYNC)
        (void)lkl_dev_gpu_hold(LKL_GPU_GO);
    e = lkl_core_storage(cmd, timeout_ms);
    if (cmd != LKL_STORAGE_FREEZE || (e && e != LKL_EIO))
        return e;
    now = lkl_core_host_ops.time();
    start += (lkl_u64)timeout_ms * 1000000ull;      /* the end of the caller's time */
    if (start > now + GPU_FINISH_MS * 1000000ull)
        start = now + GPU_FINISH_MS * 1000000ull;
    while (lkl_dev_gpu_hold(LKL_GPU_FINISH) && lkl_ld32(&lkl_keep.state) == LKL_STATE_RUNNING && lkl_core_host_ops.time() < start)
        (void)lkl_host_wait_ms_teardown(&never, 0, POLL_MS);
    (void)lkl_dev_gpu_hold(LKL_GPU_STILL);
    return e;
}

long lkl_core_storage_freeze_bound(void)
{
    const lkl_u32 ticket = lkl_storage_want(1);
    const long e = lkl_storage_kick();
    lkl_u32 never = 0;
    int r;

    if (e < 0)
        return e;
    while ((r = lkl_storage_answer(ticket)) > 0 && lkl_host_wait_ms(&never, 0, POLL_MS) == 2)
        ;                               /* DEAD ends the wait: HALT's own bound declares it */
    return r;
}
