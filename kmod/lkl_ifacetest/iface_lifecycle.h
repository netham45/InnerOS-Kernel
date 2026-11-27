#ifndef LKL_IFACETEST_LIFECYCLE_H
#define LKL_IFACETEST_LIFECYCLE_H

struct iface_context;

/* Serialize init/fini with module admission. EBUSY retains the module: native
 * WAITOK operations cannot be interrupted by the case deadline or SIGKILL.
 * Pending heap fixtures, stopped/linked/running threads, native destructors
 * and their event drains all retain ownership until retirement.
 */
int iface_lifecycle_init(void);
int iface_lifecycle_fini(void);
unsigned int iface_lifecycle_active_count(void);

/* Both kimports.NAME and loader.NAME, with identical native-table execution:
 * cpu_copy_thread, kern_thr_alloc, kproc_create, kproc_exit,
 * kproc_kthread_add, kthread_exit, sched_add, sched_fork_thread,
 * thread_alloc, thread_exit, thread_free, thread_link, thread_single.
 * Unknown IDs return ENOENT without acquisition or other side effects.
 * Import/offset bindings and isolation/control must outlive this component.
 *
 * The additional-thread sequence follows core/proc/proc_thread.c and native
 * kern_thr.c. SINGLE_EXIT uses controlled native kernel trampolines entering
 * thread_suspend_check, never a fabricated thread or an ioctl caller exit.
 * Child fixtures are collected on the supervisor after real kern_wait reap.
 * Native kprocs reparent to init: process_dtor and exact thread_dtor events,
 * event drain and PID absence prove module-safe retirement. On 14 the native
 * thread_reap_barrier also serializes native thread reclamation. On 11,
 * quiesce_all_cpus + thread_reap force retirement, but concurrent reapers and
 * the post-event UMA destructor tail are NOT claimed fully reclaimed by an
 * event-entry flag. No module-owned instruction/state is released before its
 * matching native destructor event has been observed and drained.
 * Allocation failures are labelled adapter-boundary injections separately
 * from observed real table calls; no already-sleeping WAITOK is interrupted.
 */
int iface_run_lifecycle(const char *, struct iface_context *);

#endif
