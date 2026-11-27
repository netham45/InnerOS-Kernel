#include <linux/stat.h>
#include <linux/irq.h>
#include <linux/sched.h>
#include <linux/interrupt.h>
#include <linux/jhash.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/net.h>
#include <linux/kdev_t.h>
#include <linux/mount.h>
#include <linux/task_work.h>
#include <linux/syscalls.h>
#include <linux/kthread.h>
#include <linux/platform_device.h>
#include <asm/host_ops.h>
#include <asm/syscalls.h>
#include <asm/syscalls_32.h>
#include <asm/cpu.h>
#include <asm/sched.h>
#include <asm/external_tasks.h>
#include <asm/vcpu.h>

/* The CPUs the guest reports are the host's (asm/vcpu.h), not Linux's one. */
#define sys_sched_getaffinity lkl_sys_sched_getaffinity
#define sys_sched_setaffinity lkl_sys_sched_setaffinity
#define sys_getcpu lkl_sys_getcpu

static asmlinkage long sys_virtio_mmio_device_add(long base, long size,
						  unsigned int irq);

static asmlinkage long sys_new_thread_group_leader(void);

static asmlinkage long sys_umount_dev(unsigned int dev, int flags);

typedef long (*syscall_handler_t)(long arg1, ...);

#undef __SYSCALL
#define __SYSCALL(nr, sym)[nr] = sym,

void *syscall_table[__NR_syscalls] = {
	[0 ... __NR_syscalls - 1] =  sys_ni_syscall,
#include <asm/unistd.h>

#if __BITS_PER_LONG == 32
#include <asm/unistd_32.h>
#endif
};

static long run_syscall(long no, long *params)
{
	long ret;
	syscall_handler_t handler = (syscall_handler_t)syscall_table[no];

	if (no < 0 || no >= __NR_syscalls)
		return -ENOSYS;

	ret = handler(params[0], params[1], params[2], params[3], params[4],
		      params[5]);

	task_work_run();

	return ret;
}


long lkl_syscall(long no, long *params)
{
	struct task_struct *task;
	long ret;
	int task_error = 0;

	ret = lkl_cpu_get();
	if (ret < 0)
		return ret;

	task = lkl_external_syscall_task(
		no == __NR_new_thread_group_leader, &task_error);
	if (!task) {
		ret = task_error;
		goto out;
	}

	switch_to_host_task(task);

	/* the host passes kernel/host pointers; the stub shares init's user mm, so the uaccess policy must be told (uaccess_policy.h) */
	task->thread.lkl_hostcall = true;
	ret = run_syscall(no, params);
	task->thread.lkl_hostcall = false;

	if (no == __NR_reboot) {
		thread_sched_jb();
		return ret;
	}

out:
	lkl_cpu_put();

	return ret;
}


/*
 * When the swapper has
 * nothing to run it wakes this kernel thread, whose host thread releases the
 * CPU lease and sleeps on its scheduling semaphore until a task is selected.
 */
static struct task_struct *idle_host_task;

/* called from idle, don't fail, don't block */
void wakeup_idle_host_task(void)
{
	if (!need_resched() && idle_host_task)
		wake_up_process(idle_host_task);
}

static int idle_host_task_loop(void *unused)
{
	struct thread_info *ti = task_thread_info(current);

	snprintf(current->comm, sizeof(current->comm), "idle_host_task");
	set_thread_flag(TIF_HOST_THREAD);
	idle_host_task = current;
	lkl_sched_park(current);	/* always runnable, never a competitor: its host thread only releases the lease and sleeps */

	for (;;) {
		lkl_cpu_put();
		lkl_ops->sem_down(ti->sched_sem);
		if (idle_host_task == NULL) {
			lkl_ops->thread_exit();
			return 0;
		}
		schedule_tail(ti->prev_sched);
	}
}

int syscalls_init(void)
{
	int ret;
	snprintf(current->comm, sizeof(current->comm), "host0");
	set_thread_flag(TIF_HOST_THREAD);

	/*
	 * Legacy automatic host tasks are auto-reaped until the external-task
	 * adapter explicitly claims PID 1 and restores normal SIGCHLD state.
	 */
	kernel_sigaction(SIGCHLD, SIG_IGN);

	ret = lkl_external_tasks_init(current);
	if (ret)
		return ret;
	/* A kernel thread outside PID 1's thread group and signal state. */
	if (kernel_thread(idle_host_task_loop, NULL, NULL, SIGCHLD) < 0) {
		lkl_external_tasks_cleanup();
		return -1;
	}
	return 0;
}

void syscalls_cleanup(void)
{
	if (idle_host_task) {
		struct thread_info *ti = task_thread_info(idle_host_task);

		idle_host_task = NULL;
		lkl_ops->sem_up(ti->sched_sem);
		lkl_ops->thread_join(ti->tid);
	}
	lkl_external_tasks_cleanup();
}

SYSCALL_DEFINE2(umount_dev, unsigned int, dev, int, flags)
{
	return path_umount_dev(new_decode_dev(dev), flags);
}

SYSCALL_DEFINE3(virtio_mmio_device_add, long, base, long, size, unsigned int,
		irq)
{
	struct platform_device *pdev;
	int ret;

	struct resource res[] = {
		[0] = {
		       .start = base,
		       .end = base + size - 1,
		       .flags = IORESOURCE_MEM,
		       },
		[1] = {
		       .start = irq,
		       .end = irq,
		       .flags = IORESOURCE_IRQ,
		       },
	};

	pdev = platform_device_alloc("virtio-mmio", PLATFORM_DEVID_AUTO);
	if (!pdev) {
		dev_err(&pdev->dev, "%s: Unable to device alloc for virtio-mmio\n", __func__);
		return -ENOMEM;
	}

	ret = platform_device_add_resources(pdev, res, ARRAY_SIZE(res));
	if (ret) {
		dev_err(&pdev->dev, "%s: Unable to add resources for %s%d\n", __func__, pdev->name, pdev->id);
		goto exit_device_put;
	}

	ret = platform_device_add(pdev);
	if (ret < 0) {
		dev_err(&pdev->dev, "%s: Unable to add %s%d\n", __func__, pdev->name, pdev->id);
		goto exit_release_pdev;
	}

	return pdev->id;

exit_release_pdev:
	platform_device_del(pdev);
exit_device_put:
	platform_device_put(pdev);

	return ret;
}


SYSCALL_DEFINE0(new_thread_group_leader)
{
	// No-op here -- actual handling is done in lkl_syscall routine.
	if (current->tgid == current->pid)
		return 0;
	else
		return -1;
}
