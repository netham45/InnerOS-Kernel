#ifndef WT_STUB_LINUX_SCHED_H
#define WT_STUB_LINUX_SCHED_H
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <linux/types.h>

#define CONFIG_SCHED_INFO 1
#define notrace
#define __no_profile
#define __no_kcsan
#define __no_sanitize_coverage

struct task_struct {
	int pid;
	int tgid;
	int cpu;
	char comm[16];
};

#define task_cpu(p) ((p)->cpu)
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)
#define cmpxchg(ptr, o, n) __sync_val_compare_and_swap((ptr), (o), (n))
#define smp_load_acquire(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define smp_store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
static int wt_stub_fence_word;
#define smp_rmb() ((void)__atomic_load_n(&wt_stub_fence_word, __ATOMIC_ACQUIRE))	/* every shared access in the tracker is atomic, so an acquire load stands in for the read barrier (and TSAN accepts it) */
#define smp_wmb() __atomic_store_n(&wt_stub_fence_word, 0, __ATOMIC_RELEASE)
/* Deliberately no atomic64_t / atomic_t: the tracker's snapshot runs on a host thread without the CPU lease, where kernel atomics (lib/atomic64.c = local_irq_save on UP) are forbidden
 * (docs/KERNEL_LKL_KPI.md "Host-called Linux helpers and the CPU lease"); this stub makes the file fail to compile if one comes back. */
#endif
