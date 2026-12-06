/*
 * ps5_proctest.h - the first console test of the process-layer adapters (docs/ps5_ad): the sequence core/proc's lkl_endpoint_create uses to make a native endpoint process, without a Linux task.
 *
 * On a core thread of the kproc "lkl" (host thread_create: fork1's parent must be a kproc thread): fork1(RFPROC|RFCFDG|RFSTOPPED) -> the stopped child's first thread -> endpoint_cred_set -> the child's start
 * function through cpu_fork_kthread_handler -> thread lock, CAN_RUN, sched_add -> the child runs, records that it ran and exit1()s -> the parent reaps it with kern_wait6(P_PID, WEXITED|WNOHANG) in a bounded poll.
 * Needs a BOOTED core (host layer up).  Nothing here touches user memory or a Linux task.
 */
#ifndef PS5_PROCTEST_H
#define PS5_PROCTEST_H

#include "ps5_abi.h"

/* Result word: low byte PS5_PROCTEST_*, bits 8..15 = failing step, bits 16.. = detail (errno / status).  0 = every step passed. */
#define PS5_PROCTEST_OK        0
#define PS5_PROCTEST_NOHOST    1   /* no booted core / no kproc */
#define PS5_PROCTEST_THREAD    2   /* the core thread could not be created or did not finish in time */
#define PS5_PROCTEST_FORK      3   /* fork1 failed or returned no process */
#define PS5_PROCTEST_CHILD     4   /* the child never ran or never exited in time */
#define PS5_PROCTEST_REAP      5   /* kern_wait6 failed or returned another pid / status */

/* noreap = the m3j behaviour: leave the kproc's sigacts alone (the exiting child is reparented to proc0 and stays an unreaped zombie there), accept ECHILD as success */
ps5_u32 ps5_proctest(void *td, int noreap);

#endif
