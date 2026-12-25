/*
 * host_life.h - HL1: lifetimes of the host layer's objects (created / destroyed per kind), read by the core trail (core/entry/trail.c).
 *
 * The counters are cumulative for the life of the blob (a host re-init does not reset them), so created - destroyed is the live count at any instant and two samples give
 * the rate.  Counted with one relaxed atomic add at each create and destroy, under the locks the sites already hold or none.  Kinds:
 *   thr  host kthreads: created (kthread_add succeeded), exited (every exit path), failed (kthread_add error after its ENOMEM retries), retries (ENOMEM pauses of 10 ms)
 *   stk  task stacks handed out / returned (host_stack.c)
 *   tmr  clockevent timers allocated / freed (host_timer.c), failed = no slot or irq source
 *   sem, mtx, tls, mem  registered host-op allocations (host_obj.c): semaphores, mutexes, TLS keys, mem_alloc
 *
 * lkl_host_life_line: one self-contained body (no prefix, no newline) that the trail prints as `ps5: trail <body>` (11 + body + newline <= 199 characters):
 *   host thr=<live>/<created>/<failed> stk=<live>/<created> tmr=<live>/<created>/<failed> sem=<live>/<created> mtx=<live>/<created> tls=<live>/<created> mem=<live>/<created> thr_retry=<n> sp=<hit>/<miss> rs=<hit>/<miss>
 *     sp = lease-side thread_create_on calls served by a parked spare kthread / launched the slow way (host_thread.c), rs = lease-side semaphore / mutex allocations served by the reserve / by malloc(M_WAITOK) (host_obj.c)
 */
#ifndef LKL_HOST_LIFE_H
#define LKL_HOST_LIFE_H

#include "lkl_host.h"

#define LKL_HL_OBJ_KINDS 5u     /* index = HOST_OBJ_* (0 unused) */

struct lkl_host_life {
    lkl_u64 thr_created, thr_exited, thr_failed, thr_retries;
    lkl_u64 stk_created, stk_destroyed;
    lkl_u64 tmr_created, tmr_destroyed, tmr_failed;
    lkl_u64 obj_created[LKL_HL_OBJ_KINDS], obj_destroyed[LKL_HL_OBJ_KINDS];
};

void lkl_host_life_get(struct lkl_host_life *out);
int lkl_host_life_line(char *buf, unsigned long n);

/* host_timer.c: the host_op_time ns at which the 15 s `ps5: stats` line is next due, 0 = not armed yet.  Read by the trail for ovd_ms (stats overdue). */
lkl_u64 host_stats_due_ns(void);
/* The per-file halves (host_thread.c, host_stack.c, host_timer.c); lkl_host_life_get adds the object kinds of host_obj.c. */
void host_thread_life(lkl_u64 *created, lkl_u64 *exited, lkl_u64 *failed, lkl_u64 *retries);
void host_stack_life(lkl_u64 *created, lkl_u64 *destroyed);
void host_timer_life(lkl_u64 *created, lkl_u64 *destroyed, lkl_u64 *failed);

#endif
