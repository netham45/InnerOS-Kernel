// SPDX-License-Identifier: GPL-2.0
#include <linux/cpumask.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel_stat.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/stat.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/time.h>
#include <linux/time_namespace.h>
#include <linux/irqnr.h>
#include <linux/sched/cputime.h>
#include <linux/tick.h>
#include <asm/vcpu.h>

#ifdef CONFIG_LKL_SMP
#include <asm/cpu.h>
#endif
#ifndef arch_irq_stat_cpu
#define arch_irq_stat_cpu(cpu) 0
#endif
#ifndef arch_irq_stat
#define arch_irq_stat() 0
#endif

#ifndef CONFIG_LKL_SMP
/* LKL: virtual CPU @cpu's share of the aggregate @total: total / N, the remainder to cpu0. */
static u64 lkl_vcpu_share(u64 total, unsigned int cpu)
{
	unsigned int n = lkl_vcpu_count();

	return total / n + (cpu ? 0 : total % n);
}
#endif

u64 get_idle_time(struct kernel_cpustat *kcs, int cpu)
{
	u64 idle, idle_usecs = -1ULL;

	/*
	 * In LKL SMP the carrier retains the tick while its native thread
	 * naps. Use the tick-based idle counter, which also covers the
	 * swapper's missed ticks when it stops the tick in NO_HZ idle.
	 */
	if (IS_ENABLED(CONFIG_LKL_SMP))
		return kcs->cpustat[CPUTIME_IDLE];

	if (cpu_online(cpu))
		idle_usecs = get_cpu_idle_time_us(cpu, NULL);

	if (idle_usecs == -1ULL)
		/* !NO_HZ or cpu offline so we can rely on cpustat.idle */
		idle = kcs->cpustat[CPUTIME_IDLE];
	else
		idle = idle_usecs * NSEC_PER_USEC;

	return idle;
}

static u64 get_iowait_time(struct kernel_cpustat *kcs, int cpu)
{
	u64 iowait, iowait_usecs = -1ULL;

	if (IS_ENABLED(CONFIG_LKL_SMP))
		return kcs->cpustat[CPUTIME_IOWAIT];

	if (cpu_online(cpu))
		iowait_usecs = get_cpu_iowait_time_us(cpu, NULL);

	if (iowait_usecs == -1ULL)
		/* !NO_HZ or cpu offline so we can rely on cpustat.iowait */
		iowait = kcs->cpustat[CPUTIME_IOWAIT];
	else
		iowait = iowait_usecs * NSEC_PER_USEC;

	return iowait;
}

static void show_irq_gap(struct seq_file *p, unsigned int gap)
{
	static const char zeros[] = " 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0";

	while (gap > 0) {
		unsigned int inc;

		inc = min_t(unsigned int, gap, ARRAY_SIZE(zeros) / 2);
		seq_write(p, zeros, 2 * inc);
		gap -= inc;
	}
}

static void show_all_irqs(struct seq_file *p)
{
	unsigned int i, next = 0;

	for_each_active_irq(i) {
		show_irq_gap(p, i - next);
		seq_put_decimal_ull(p, " ", kstat_irqs_usr(i));
		next = i + 1;
	}
	show_irq_gap(p, nr_irqs - next);
}

#ifdef CONFIG_LKL_SMP
static void show_lkl_cpu(struct seq_file *p, unsigned int cpu, u64 uptime)
{
	struct kernel_cpustat stat = { };
	u64 *s = stat.cpustat;
	u64 busy, available;

	if (cpu < nr_cpu_ids && cpu_possible(cpu)) {
		kcpustat_cpu_fetch(&stat, cpu);
		lkl_cputime_unplace_native(cpu, &s[CPUTIME_USER], &s[CPUTIME_NICE]);
	} else {
		s[CPUTIME_IDLE] = uptime;
	}
	lkl_cputime_native_cpu(cpu, &s[CPUTIME_USER], &s[CPUTIME_NICE]);

	/* Idle token time can overlap native userspace on the host CPU. */
	busy = s[CPUTIME_USER] + s[CPUTIME_NICE] + s[CPUTIME_SYSTEM] +
	       s[CPUTIME_IRQ] + s[CPUTIME_SOFTIRQ] + s[CPUTIME_STEAL];
	available = uptime - min(uptime, busy);
	s[CPUTIME_IOWAIT] = min(s[CPUTIME_IOWAIT], available);
	s[CPUTIME_IDLE] = min(s[CPUTIME_IDLE], available - s[CPUTIME_IOWAIT]);

	seq_printf(p, "cpu%d", cpu);
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_USER]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_NICE]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_SYSTEM]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_IDLE]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_IOWAIT]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_IRQ]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_SOFTIRQ]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_STEAL]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_GUEST]));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(s[CPUTIME_GUEST_NICE]));
	seq_putc(p, '\n');
}
#endif

static int show_stat(struct seq_file *p, void *v)
{
	int i, j;
	u64 user, nice, system, idle, iowait, irq, softirq, steal;
	u64 guest, guest_nice;
	u64 sum = 0;
	u64 sum_softirq = 0;
	unsigned int per_softirq_sums[NR_SOFTIRQS] = {0};
	struct timespec64 boottime;
	const unsigned int cpus = lkl_vcpu_count();
	u64 uptime;

#ifdef CONFIG_LKL_SMP
	lkl_cputime_sync_native();
#endif

	user = nice = system = idle = iowait =
		irq = softirq = steal = 0;
	guest = guest_nice = 0;
	getboottime64(&boottime);
	/* shift boot timestamp according to the timens offset */
	timens_sub_boottime(&boottime);

	for_each_possible_cpu(i) {
		struct kernel_cpustat kcpustat;
		u64 *cpustat = kcpustat.cpustat;

		kcpustat_cpu_fetch(&kcpustat, i);
#ifdef CONFIG_LKL_SMP
		lkl_cputime_unplace_native(i, &cpustat[CPUTIME_USER], &cpustat[CPUTIME_NICE]);
#endif

		user		+= cpustat[CPUTIME_USER];
		nice		+= cpustat[CPUTIME_NICE];
		system		+= cpustat[CPUTIME_SYSTEM];
		idle		+= get_idle_time(&kcpustat, i);
		iowait		+= get_iowait_time(&kcpustat, i);
		irq		+= cpustat[CPUTIME_IRQ];
		softirq		+= cpustat[CPUTIME_SOFTIRQ];
		steal		+= cpustat[CPUTIME_STEAL];
		guest		+= cpustat[CPUTIME_GUEST];
		guest_nice	+= cpustat[CPUTIME_GUEST_NICE];
		sum		+= kstat_cpu_irqs_sum(i);
		sum		+= arch_irq_stat_cpu(i);

		for (j = 0; j < NR_SOFTIRQS; j++) {
			unsigned int softirq_stat = kstat_softirqs_cpu(j, i);

			per_softirq_sums[j] += softirq_stat;
			sum_softirq += softirq_stat;
		}
	}
	sum += arch_irq_stat();

#ifdef CONFIG_LKL_SMP
	for (i = 0; i < cpus; i++)
		lkl_cputime_native_cpu(i, &user, &nice);
#endif
	uptime = ktime_get_boottime_ns();

	/*
	 * Off-lease native user threads run on the reported host CPUs even
	 * while Linux's CPU tokens are idle. They are accounted separately,
	 * so don't report overlapping native execution as spare capacity.
	 * UP has only one token and projects its idle count onto N host CPUs.
	 */
	{
		const u64 capacity = uptime * cpus;
		const u64 busy = user + nice + system + irq + softirq + steal;
		const u64 available = capacity - min(capacity, busy);

		if (IS_ENABLED(CONFIG_LKL_SMP)) {
			/* Capacity for native threads with no matching Linux token. */
			u64 unrepresented = uptime * (cpus - num_possible_cpus());

			iowait = min(iowait, available);
			idle = min(idle + unrepresented, available - iowait);
		} else if (available > iowait) {
			idle = max(idle, available - iowait);
		}
	}

	seq_put_decimal_ull(p, "cpu  ", nsec_to_clock_t(user));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(nice));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(system));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(idle));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(iowait));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(irq));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(softirq));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(steal));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(guest));
	seq_put_decimal_ull(p, " ", nsec_to_clock_t(guest_nice));
	seq_putc(p, '\n');

	for (i = 0; i < cpus; i++) {
#ifdef CONFIG_LKL_SMP
		show_lkl_cpu(p, i, uptime);
#else
		/* UP still projects one Linux CPU onto the host topology. */
		seq_printf(p, "cpu%d", i);
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(user), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(nice), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(system), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(idle), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(iowait), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(irq), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(softirq), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(steal), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(guest), i));
		seq_put_decimal_ull(p, " ", lkl_vcpu_share(nsec_to_clock_t(guest_nice), i));
		seq_putc(p, '\n');
#endif
	}
	seq_put_decimal_ull(p, "intr ", (unsigned long long)sum);

	show_all_irqs(p);

	seq_printf(p,
		"\nctxt %llu\n"
		"btime %llu\n"
		"processes %lu\n"
		"procs_running %u\n"
		"procs_blocked %u\n",
		nr_context_switches(),
		(unsigned long long)boottime.tv_sec,
		total_forks,
		nr_running(),
		nr_iowait());

	seq_put_decimal_ull(p, "softirq ", (unsigned long long)sum_softirq);

	for (i = 0; i < NR_SOFTIRQS; i++)
		seq_put_decimal_ull(p, " ", per_softirq_sums[i]);
	seq_putc(p, '\n');

	return 0;
}

static int stat_open(struct inode *inode, struct file *file)
{
	unsigned int size = 1024 + 128 * lkl_vcpu_count(); /* LKL: one line per reported virtual CPU */

	/* minimum size to display an interrupt count : 2 bytes */
	size += 2 * nr_irqs;
	return single_open_size(file, show_stat, NULL, size);
}

static const struct proc_ops stat_proc_ops = {
	.proc_flags	= PROC_ENTRY_PERMANENT,
	.proc_open	= stat_open,
	.proc_read_iter	= seq_read_iter,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init proc_stat_init(void)
{
	proc_create("stat", 0, NULL, &stat_proc_ops);
	return 0;
}
fs_initcall(proc_stat_init);
