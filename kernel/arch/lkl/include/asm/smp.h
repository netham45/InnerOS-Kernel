/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_SMP_H
#define _ASM_LKL_SMP_H

#ifdef CONFIG_LKL_SMP
#define raw_smp_processor_id() (current_thread_info()->cpu)

struct cpumask;
struct task_struct;

void arch_send_call_function_ipi_mask(const struct cpumask *mask);
void arch_send_call_function_single_ipi(int cpu);

#define LKL_CPU_EV_STOP 64UL
void lkl_smp_init_cpu_maps(void);
int lkl_smp_boot_status(void);
void lkl_smp_cleanup(void);
void __noreturn lkl_smp_stop_this_cpu(void);

void lkl_irq_queue(int cpu, int irq);
unsigned int lkl_irq_resteer_cpu(int cpu);
int lkl_clockevent_alloc_cpu(unsigned int cpu);
void lkl_clockevent_init_cpu(unsigned int cpu);
void lkl_clockevent_run(unsigned int cpu);
void lkl_clockevent_free_cpu(unsigned int cpu);

struct task_struct *lkl_create_idle_host(unsigned int cpu);
#endif /* CONFIG_LKL_SMP */

#endif /* _ASM_LKL_SMP_H */
