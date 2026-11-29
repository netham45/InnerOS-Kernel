// SPDX-License-Identifier: GPL-2.0
#include <linux/completion.h>
#include <linux/cache.h>
#include <linux/cpu.h>
#include <linux/export.h>
#include <linux/irq_work.h>
#include <linux/kthread.h>
#include <linux/sched/mm.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/percpu.h>
#include <linux/mm.h>
#include <linux/smp.h>
#include <asm/cpu.h>
#include <asm/mmu_context.h>
#include <asm/host_ops.h>
#include <asm/sections.h>
#ifdef CONFIG_LKL_EXT_USER_QUARTET
unsigned long __per_cpu_offset[NR_CPUS] __read_mostly;
EXPORT_SYMBOL(__per_cpu_offset);

/*
 * Dynamic per-CPU areas are backed by 16 KiB native mappings on PS5.  The
 * generic 4 KiB atom makes successive units 100 KiB apart, so no alignment
 * of the vmalloc base could make every CPU's alias mapable.
 */
void __init setup_per_cpu_areas(void)
{
	unsigned long delta;
	unsigned int cpu;
	int rc;

	rc = pcpu_embed_first_chunk(PERCPU_MODULE_RESERVE, PERCPU_DYNAMIC_RESERVE,
				    4 * PAGE_SIZE, NULL, NULL);
	if (rc < 0)
		panic("Failed to initialize percpu areas.");

	delta = (unsigned long)pcpu_base_addr - (unsigned long)__per_cpu_start;
	for_each_possible_cpu(cpu)
		__per_cpu_offset[cpu] = delta + pcpu_unit_offsets[cpu];
}
#endif

struct lkl_cpu_boot {
	struct lkl_sem *started;
	struct completion ready;
	struct task_struct *idle;
	int result;
};

static int smp_boot_error;

/* Called after early parameter parsing, before generic per-CPU allocation. */
void __init lkl_smp_init_cpu_maps(void)
{
	cpumask_t possible;
	unsigned int cpu;

	cpumask_clear(&possible);
	for (cpu = 0; cpu < lkl_ncpus(); cpu++)
		cpumask_set_cpu(cpu, &possible);
	init_cpu_possible(&possible);
}

void __init smp_prepare_cpus(unsigned int max_cpus)
{
	init_cpu_present(cpu_possible_mask);
}

static void lkl_start_secondary(void *arg)
{
	struct lkl_cpu_boot *boot = arg;
	struct thread_info *ti = task_thread_info(boot->idle);
	unsigned int cpu = ti->cpu;
	int ret;

	lkl_thread_set_current(ti);
	ti->tid = lkl_ops->thread_self();
	ret = lkl_cpu_boot_get(cpu);
	boot->result = ret;
	lkl_ops->sem_up(boot->started);
	if (ret)
		return;

	/*
	 * fork_idle() creates an mm-less task. As on the boot CPU in
	 * sched_init(), seed its lazy active_mm before it can schedule a
	 * kernel thread: context_switch() lends that mm to mm-less tasks,
	 * and their first exec drops the borrowed reference.
	 */
	mmgrab_lazy_tlb(&init_mm);
	current->active_mm = &init_mm;
	enter_lazy_tlb(&init_mm, current);

	/* Generic CPUHP starts RCU and the local scheduler with IRQs disabled. */
	notify_cpu_starting(cpu);
	lkl_clockevent_init_cpu(cpu);
	set_cpu_online(cpu, true);
	complete(&boot->ready);
	local_irq_enable();
	cpu_startup_entry(CPUHP_AP_ONLINE_IDLE);
}

int __cpu_up(unsigned int cpu, struct task_struct *idle)
{
	struct lkl_cpu_boot boot;
	struct task_struct *host;
	lkl_thread_t tid;
	int ret;

	if (IS_ERR(idle)) {
		ret = PTR_ERR(idle);
		goto failed;
	}

	ret = lkl_clockevent_alloc_cpu(cpu);
	if (ret)
		goto failed;
	host = lkl_create_idle_host(cpu);
	if (IS_ERR(host)) {
		ret = PTR_ERR(host);
		goto free_timer;
	}

	/*
	 * The no-token phase signals only a host semaphore. After acquiring
	 * its token the AP uses a Linux completion, so we can schedule while
	 * it runs the CPUHP callbacks.
	 */
	boot.started = lkl_ops->sem_alloc(0);
	if (!boot.started) {
		ret = -ENOMEM;
		goto stop_host;
	}

	boot.idle = idle;
	init_completion(&boot.ready);
	tid = lkl_ops->thread_create(lkl_start_secondary, &boot);
	if (!tid) {
		ret = -ENOMEM;
		goto free_sem;
	}

	lkl_ops->sem_down(boot.started);
	ret = boot.result;
	if (ret) {
		lkl_ops->thread_join(tid);
		task_thread_info(idle)->tid = 0;
		goto free_sem;
	}

	wait_for_completion(&boot.ready);
	lkl_ops->sem_free(boot.started);

	wake_up_process(host);
	return 0;

free_sem:
	lkl_ops->sem_free(boot.started);
stop_host:
	kthread_stop(host);
free_timer:
	lkl_clockevent_free_cpu(cpu);
failed:
	if (!smp_boot_error)
		smp_boot_error = ret;
	return ret;
}

void __init smp_cpus_done(unsigned int max_cpus)
{
	/* Pick up any IPIs the newly online CPUs queued during bringup. */
	lkl_cpu_poll_irqs();
}

int lkl_smp_boot_status(void)
{
	if (smp_boot_error)
		return smp_boot_error;
	/* Generic CPUHP can fail before or after the architecture callback. */
	if (num_online_cpus() != lkl_ncpus() ||
	    cpumask_weight(cpu_active_mask) != lkl_ncpus())
		return -ENODEV;
	return 0;
}

void arch_smp_send_reschedule(int cpu)
{
	lkl_cpu_kick(cpu, LKL_CPU_EV_RESCHED);
}

void arch_send_call_function_ipi_mask(const struct cpumask *mask)
{
	int cpu;

	for_each_cpu(cpu, mask)
		lkl_cpu_kick(cpu, LKL_CPU_EV_CALL);
}

void arch_send_call_function_single_ipi(int cpu)
{
	lkl_cpu_kick(cpu, LKL_CPU_EV_CALL_SINGLE);
}

void arch_irq_work_raise(void)
{
	lkl_cpu_kick(raw_smp_processor_id(), LKL_CPU_EV_IRQ_WORK);
}

void __noreturn lkl_smp_stop_this_cpu(void)
{
	set_cpu_online(raw_smp_processor_id(), false);
	lkl_cpu_stop_local();
}

void smp_send_stop(void)
{
	int cpu, self = raw_smp_processor_id();
	u64 start;

	for_each_online_cpu(cpu) {
		if (cpu != self)
			lkl_cpu_kick(cpu, LKL_CPU_EV_STOP);
	}

	/* A peer with IRQs disabled may never reach a poll point during panic. */
	start = lkl_ops->time();
	while (num_online_cpus() > cpu_online(self) &&
	       lkl_ops->time() - start < NSEC_PER_SEC)
		cpu_relax();
}

/* After shutdown has excluded token holders, retire the real swapper hosts. */
void lkl_smp_cleanup(void)
{
	unsigned int cpu;

	for_each_possible_cpu(cpu) {
		struct task_struct *task;
		struct thread_info *ti;

		task = idle_task(cpu);
		if (!task)
			continue;
		ti = task_thread_info(task);
		if (ti->tid) {
			WRITE_ONCE(ti->dead, true);
			lkl_ops->sem_up(ti->sched_sem);
			lkl_ops->thread_join(ti->tid);
		}
		/* threads_cleanup() owns the boot swapper's semaphore. */
		if (cpu)
			lkl_ops->sem_free(ti->sched_sem);
	}
}
