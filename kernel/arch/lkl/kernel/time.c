#include <linux/clocksource.h>
#include <linux/clockchips.h>
#include <linux/jiffies.h>
#include <linux/hash.h>
#include <linux/ktime.h>
#include <linux/atomic.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/sched/clock.h>
#include <linux/irq_work.h>
#include <linux/pvclock_gtod.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <linux/smp.h>
#include <linux/delay.h>
#include <asm/host_ops.h>
#include <asm/cpu_acct.h>
#include <asm/vdso.h>
#include <asm/cpu.h>
#if defined(LKL_PF) && LKL_PF
#include <linux/bitmap.h>
#include <linux/threads.h>
#include <linux/sched.h>
#include <asm/lkl_pf.h>

u32 lkl_pf_gtid(void)
{
	return current->pid;
}

/* Cache the leader's classification at fork/rename, indexed by global
 * TGID. Native entry code can read it without a lease or task reference. */
static DECLARE_BITMAP(pf_target_groups, PID_MAX_LIMIT);

/* Detailed-trace targets: the PF_TARGET_COMMS default, replaced at boot by
 * `pf_targets=a,b,c` on the kernel command line (INNEROS_PF_TARGETS in the
 * frontend). An empty value selects no target. */
static char pf_targets[256] = PF_TARGET_COMMS;

static int __init pf_targets_setup(char *str)
{
	strscpy(pf_targets, str, sizeof(pf_targets));
	return 1;
}
__setup("pf_targets=", pf_targets_setup);

/* task->comm holds at most TASK_COMM_LEN - 1 bytes, so a longer configured
 * name (Borderlands4.exe) is compared by its truncated form. */
static bool pf_target_comm(const char *comm)
{
	const char *name = pf_targets;
	size_t clen = strnlen(comm, TASK_COMM_LEN);

	while (*name) {
		size_t n = 0;

		while (name[n] && name[n] != ',')
			n++;
		if (n > TASK_COMM_LEN - 1)
			n = TASK_COMM_LEN - 1;
		if (n && n == clen && !strncmp(comm, name, n))
			return true;
		while (*name && *name != ',')
			name++;
		name += (*name != 0);
	}
	return false;
}

void lkl_pf_target_comm_changed(struct task_struct *task)
{
	u32 tgid = task->tgid;

	if (task->group_leader != task || !tgid || tgid >= PID_MAX_LIMIT)
		return;
	if (pf_target_comm(task->comm))
		set_bit(tgid, pf_target_groups);
	else
		clear_bit(tgid, pf_target_groups);
}

int lkl_pf_group_target(u32 tgid);
int lkl_pf_group_target(u32 tgid)
{
	return tgid && tgid < PID_MAX_LIMIT && test_bit(tgid, pf_target_groups);
}

int lkl_pf_target_task(struct task_struct *task)
{
	return task ? lkl_pf_group_target(READ_ONCE(task->tgid)) : 0;
}

int lkl_pf_target(void)
{
	return lkl_pf_target_task(current);
}

enum {
#define PF_KIND(name, value, fields) PF_ID_##name = value,
#include <lkl_pf_kinds_infra.h>
#undef PF_KIND
};

/* A host-only guest helper may record with no guest current. The native
 * current accessors intentionally assert that callers already have one. */
static struct task_struct *pf_bound_task(void)
{
	struct thread_info *ti;
	lkl_thread_t td = lkl_ops->thread_self();

#if defined(CONFIG_LKL_SMP) && defined(CONFIG_LKL_HOST_FREEBSD_KERNEL)
	struct lkl_td_rec *r;

	if (!td)
		return NULL;
	r = READ_ONCE(*(struct lkl_td_rec **)(td + lkl_smp_ops.td_emuldata_off));
	ti = r ? READ_ONCE(r->ti) : NULL;
#else
#ifndef CONFIG_LKL_SMP
	/* UP current is global, not pinned by reading the pointer. */
	if (!lkl_cpu_held_by_self())
		return NULL;
#endif
	ti = current_thread_info();
	if (ti && READ_ONCE(ti->tid) != td)
		return NULL;
#endif
	return ti ? READ_ONCE(ti->task) : NULL;
}

static void pf_note_current(u32 tid, u64 t0, u64 t1)
{
	struct task_struct *task = pf_bound_task();
	u64 stamp = t0, w = lkl_pf_window(t0);
	u64 name0 = 0, name1 = 0;

	if (!task || task->pid != tid)
		return;
	if (!t0 || (t1 > t0 && lkl_pf_window(t1) != w && lkl_pf_on(t1))) {
		stamp = t1;
		w = lkl_pf_window(t1);
	}
	if (READ_ONCE(task->thread.pf_seen_window) == w + 1)
		return;
	if (!lkl_pf_on(stamp)) {
		if (t1 == stamp || !lkl_pf_on(t1))
			return;
		stamp = t1;
		w = lkl_pf_window(t1);
		if (READ_ONCE(task->thread.pf_seen_window) == w + 1)
			return;
	}
	WRITE_ONCE(task->thread.pf_seen_window, w + 1);
	for (unsigned int i = 0; i < 8; ++i) {
		name0 |= (u64)(u8)READ_ONCE(task->comm[i]) << (8 * i);
		name1 |= (u64)(u8)READ_ONCE(task->comm[i + 8]) << (8 * i);
	}
	lkl_ops->pf_rec(PF_ID_THR, tid, stamp, stamp,
			(u32)task->tgid | ((u64)lkl_pf_btid() << 32), name0, name1);
}

void lkl_pf_guest_rec(u32 kind, u32 tid, u64 t0, u64 t1, u64 a, u64 b, u64 c)
{
	if (!lkl_ops || !lkl_ops->pf_rec)
		return;
	if (tid)
		pf_note_current(tid, t0, t1);
	lkl_ops->pf_rec(kind, tid, t0, t1, a, b, c);
}

/* As with lkl_guest_clock_origin_ns(), the caller has no guest CPU lease.
 * The timekeeper readers must not look at current or change IRQ state, so they are the NMI-safe ones: ktime_get() spins with cpu_relax() over an update in progress,
 * and cpu_relax() on a thread that is not Linux's reads a per-CPU pointer it does not have (a fatal fault in the host kernel). */
void lkl_pf_guest_clocks(u64 out[2]);
void lkl_pf_guest_clocks(u64 out[2])
{
	out[0] = ktime_get_mono_fast_ns();
	out[1] = ktime_get_real_fast_ns();
}
#endif

static unsigned long long boot_time;

static u64 lkl_fast_time(void);

/* Busy wait on the TSC line: lkl_ops->time() is a system call on the PS5. */
void __ndelay(unsigned long nsecs)
{
	unsigned long long start = lkl_fast_time();

	while (lkl_fast_time() < start + nsecs)
		cpu_relax();
}

void __udelay(unsigned long usecs)
{
	__ndelay(usecs * NSEC_PER_USEC);
}

void __const_udelay(unsigned long xloops)
{
	__udelay(xloops / 0x10c7ul);
}

void calibrate_delay(void)
{
}

/* Host clock (the clocksource's own line) at which this boot's guest CLOCK_MONOTONIC / CLOCK_MONOTONIC_RAW read 0.  Every BOOT starts the guest's CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW,
 * CLOCK_BOOTTIME and /proc/uptime at zero (stock systemd OnBootSec= timers, `uptime` and journal timestamps are keyed on that); a host that stamps events in its own CLOCK_MONOTONIC (the
 * Wayland compositor's wp_presentation_feedback) subtracts this value to express them on the guest's clock.  0 until the first lkl_guest_clock_origin_ns() call after kernel_init; BSS, so a RESET/BOOT starts it
 * from 0 again and time_init() clears it explicitly. */
static u64 clock_origin_ns;

u64 lkl_guest_clock_origin_ns(void)
{
	u64 o = READ_ONCE(clock_origin_ns), h0, mono, h1;

	if (o || system_state < SYSTEM_RUNNING)	/* the lkl clocksource is the timekeeper's only after clocksource_done_booting(); kernel_init sets RUNNING after every initcall */
		return o;
	h0 = lkl_fast_time();
	mono = ktime_get_mono_fast_ns();	/* never ktime_get_ns() here: lkl_pf_guest_clocks() */
	h1 = lkl_fast_time();
	o = h0 + (h1 - h0) / 2 - mono;	/* the two readings bracket one clock read: their midpoint minus it */
	/* Callers are host threads WITHOUT the CPU lease (the core's SNAPSHOT / ctl path: the compositor polls it while Linux runs).  Neither the generic UP cmpxchg() (local_irq_save/restore of the one
	 * global irqs_enabled flag) nor pr_info() (printk's locks, irq save) may run here: the first call after kernel_init flipped the flag under the lease holder and the guest died with
	 * `BUG: failure at fs/buffer.c:1312/check_irqs_on()` in whatever task held the lease (hwgl2 R4g, lkl-bracc; docs/KERNEL_LKL_KPI.md "Host-called Linux helpers and the CPU lease").  Compiler atomics only, no print:
	 * the value is in the SNAPSHOT (guest_clock_origin_ns). */
	__atomic_compare_exchange_n(&clock_origin_ns, &(u64){ 0 }, o, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
	return __atomic_load_n(&clock_origin_ns, __ATOMIC_SEQ_CST);
}

/*
 * The guest's CLOCK_MONOTONIC now, for a host thread without the CPU lease (LKL_CTL_STATE).  A host process cannot derive it from the
 * origin above: its own CLOCK_MONOTONIC need not be the core's host clock (PS5: 8 to 18 s apart) and the clocksource's TSC line drifts
 * from both (18 ppm measured), so it brackets this reading with two of its own and repeats that.  0 before the clocksource is up.
 */
u64 lkl_guest_monotonic_ns(void)
{
	return system_state < SYSTEM_RUNNING ? 0 : ktime_get_mono_fast_ns();	/* never ktime_get_ns() here: lkl_pf_guest_clocks() */
}

void read_persistent_clock64(struct timespec64 *ts)
{
	*ts = ns_to_timespec64(lkl_ops->wall_time ? lkl_ops->wall_time() :
			       lkl_ops->time());
}

/*
 * The guest's clock is written back to the host's (host_ops set_wall_time):
 * the boot value came from the host, so nothing is written until userspace has
 * synchronised the clock.  The first synchronisation and the ~11 minute
 * updates after it arrive through the NTP code's persistent-clock hook (which
 * is how a slow slew is followed); a step set by hand marks the clock
 * unsynchronised and never reaches that hook, so the timekeeper's notifier reports
 * it.  One work item does every write, so a step seen by both is one write.
 */
static bool host_clock_synced;

static void host_clock_write(struct work_struct *work)
{
	lkl_ops->set_wall_time(ktime_get_real_ns());
}
static DECLARE_WORK(host_clock_work, host_clock_write);

/* The notifier runs inside the timekeeper's write section: no queueing there. */
static void host_clock_kick(struct irq_work *work)
{
	schedule_work(&host_clock_work);
}
static DEFINE_IRQ_WORK(host_clock_irq_work, host_clock_kick);

static int host_clock_changed(struct notifier_block *nb, unsigned long was_set,
			      void *tk)
{
	if (was_set && READ_ONCE(host_clock_synced))
		irq_work_queue(&host_clock_irq_work);
	return NOTIFY_OK;
}
static struct notifier_block host_clock_notifier = {
	.notifier_call = host_clock_changed,
};

/* Called by the NTP code only while the clock is synchronised. */
int update_persistent_clock64(struct timespec64 now)
{
	if (!lkl_ops->set_wall_time)
		return -ENODEV;
	WRITE_ONCE(host_clock_synced, true);
	schedule_work(&host_clock_work);
	return 0;
}

static int __init host_clock_init(void)
{
	if (lkl_ops->set_wall_time)
		pvclock_gtod_register_notifier(&host_clock_notifier);
	return 0;
}
late_initcall(host_clock_init);

/*
 * Scheduler clock - returns current time in nanosec units.
 *
 */
/*
 * Call counts of the two time sources that cost a host clock_gettime() when
 * TSC time is unavailable; see lkl_cpu_acct_clock_snapshot(). Host readers
 * may call the clocksource without holding a token.
 */
static struct lkl_cpu_acct_clock acct_clock = { .version = 1 };

#ifdef CONFIG_LKL_SMP
/*
 * Each system call reads the clock several times: spread by the caller's
 * stack, the only thing every caller has, so that threads on different CPUs
 * don't write the same line.
 */
#define CLOCK_COUNT_BITS 5
static struct {
	u64 sched_clock_calls, clock_read_calls;
} ____cacheline_aligned_in_smp clock_counts[1 << CLOCK_COUNT_BITS];
#define clock_count(field) __atomic_fetch_add( \
	&clock_counts[hash_long((unsigned long)__builtin_frame_address(0) >> 14, \
				CLOCK_COUNT_BITS)].field, 1, __ATOMIC_RELAXED)
#else
#define clock_count(field) (acct_clock.field++)
#endif

/*
 * The scheduler reads the clock several times per ttwu/schedule() and the
 * idle/nohz and hrtimer paths read the clocksource through ktime_get(); on
 * the PS5 lkl_ops->time() is a real system call, so both use the calibrated
 * TSC line whenever the vDSO calibration succeeded.  That is the same line
 * the guest vDSO continues (it is rebased algebraically at every timekeeping
 * update), so kernel and vDSO time stay consistent.  The line is anchored to
 * the host monotonic clock once, at calibration; it then runs at the
 * calibrated TSC frequency, so long-term it may drift from the host clock by
 * the calibration error (the guest has no other time reference).
 */
static u64 lkl_fast_time(void)
{
	u64 ns;

	if (likely(lkl_tsc_time_ns(&ns))) {
#ifdef CONFIG_LKL_SMP
		if (!READ_ONCE(acct_clock.tsc_mode))
			WRITE_ONCE(acct_clock.tsc_mode, 1);
#else
		if (!acct_clock.tsc_mode)
			acct_clock.tsc_mode = 1;
#endif
		return ns;
	}
	return lkl_ops->time();
}

unsigned long long sched_clock(void)
{
	clock_count(sched_clock_calls);
	if (!boot_time)
		return 0;

	return lkl_fast_time() - boot_time;
}

int lkl_cpu_acct_clock_snapshot(struct lkl_cpu_acct_clock *out)
{
	const u64 *src = (const u64 *)&acct_clock;
	u64 *dst = (u64 *)out;
	size_t i;

	BUILD_BUG_ON(sizeof(*out) != 4 * sizeof(u64));
	if (!out)
		return -EINVAL;
	for (i = 0; i < sizeof(*out) / sizeof(u64); i++)
		dst[i] = READ_ONCE(src[i]);
#ifdef CONFIG_LKL_SMP
	for (i = 0; i < ARRAY_SIZE(clock_counts); i++) {
		out->sched_clock_calls += READ_ONCE(clock_counts[i].sched_clock_calls);
		out->clock_read_calls += READ_ONCE(clock_counts[i].clock_read_calls);
	}
#endif
	return 0;
}

static u64 clock_read(struct clocksource *cs)
{
	clock_count(clock_read_calls);
	return lkl_fast_time();
}

static struct clocksource clocksource = {
	.name	= "inneros",
	.rating = 499,
	.read	= clock_read,
	.flags	= CLOCK_SOURCE_IS_CONTINUOUS,
	.mask	= CLOCKSOURCE_MASK(64),
};

#ifdef CONFIG_LKL_SMP
static struct lkl_clockevent {
	struct clock_event_device evt;
	void *timer;
} clockevents[NR_CPUS];

/*
 * The host timer API has no callback cookie. Bind the CPU at allocation
 * through a distinct callback; the host IRQ thread has no Linux CPU.
 */
#define LKL_TIMER_CALLBACK(cpu)					\
static void timer_fn_##cpu(void)					\
{								\
	lkl_cpu_kick(cpu, LKL_CPU_EV_TIMER);			\
}
LKL_TIMER_CALLBACK(0)
LKL_TIMER_CALLBACK(1)
LKL_TIMER_CALLBACK(2)
LKL_TIMER_CALLBACK(3)
LKL_TIMER_CALLBACK(4)
LKL_TIMER_CALLBACK(5)
LKL_TIMER_CALLBACK(6)
LKL_TIMER_CALLBACK(7)
LKL_TIMER_CALLBACK(8)
LKL_TIMER_CALLBACK(9)
LKL_TIMER_CALLBACK(10)
LKL_TIMER_CALLBACK(11)
LKL_TIMER_CALLBACK(12)
LKL_TIMER_CALLBACK(13)
LKL_TIMER_CALLBACK(14)
LKL_TIMER_CALLBACK(15)
#undef LKL_TIMER_CALLBACK

static void (*const timer_fns[])(void) = {
	timer_fn_0, timer_fn_1, timer_fn_2, timer_fn_3,
	timer_fn_4, timer_fn_5, timer_fn_6, timer_fn_7,
	timer_fn_8, timer_fn_9, timer_fn_10, timer_fn_11,
	timer_fn_12, timer_fn_13, timer_fn_14, timer_fn_15,
};

static void *clockevent_timer(struct clock_event_device *evt)
{
	return container_of(evt, struct lkl_clockevent, evt)->timer;
}
#else
static void *timer;
static int timer_irq;

static void timer_fn(void)
{
	lkl_trigger_irq(timer_irq);
}

static void *clockevent_timer(struct clock_event_device *evt)
{
	return timer;
}
#endif

static int clockevent_set_state_shutdown(struct clock_event_device *evt)
{
	u64 t0 = lkl_cpu_acct_tsc();
	int ret = 0;

#ifdef CONFIG_LKL_SMP
	ret = lkl_ops->timer_set_oneshot(clockevent_timer(evt), 0);
#else
	if (timer) {
		lkl_ops->timer_free(timer);
		timer = NULL;
	}
#endif

	lkl_cpu_acct_ph_add(LKL_CPU_ACCT_PH_TIMER_SHUTDOWN,
			    lkl_cpu_acct_tsc() - t0, 0);
	return ret;
}

#ifndef CONFIG_LKL_SMP
static int clockevent_set_state_oneshot(struct clock_event_device *evt)
{
	timer = lkl_ops->timer_alloc(timer_fn);
	if (!timer)
		return -ENOMEM;

	return 0;
}

static irqreturn_t timer_irq_handler(int irq, void *dev_id)
{
	struct clock_event_device *dev = (struct clock_event_device *)dev_id;

	dev->event_handler(dev);

	return IRQ_HANDLED;
}
#endif

static int clockevent_next_event(unsigned long ns,
				 struct clock_event_device *evt)
{
	u64 t0 = lkl_cpu_acct_tsc();
	int ret;

	lkl_sched_profile_event(LKL_SCHED_PROFILE_TIMER_REPROGRAM);
	ret = lkl_ops->timer_set_oneshot(clockevent_timer(evt), ns);
	lkl_cpu_acct_ph_add_aux(LKL_CPU_ACCT_PH_TIMER_SET,
				lkl_cpu_acct_tsc() - t0, 0, ns >> 10);
	return ret;
}

#ifdef CONFIG_LKL_SMP
int lkl_clockevent_alloc_cpu(unsigned int cpu)
{
	BUILD_BUG_ON(NR_CPUS > ARRAY_SIZE(timer_fns));
	if (!lkl_ops->timer_alloc || !lkl_ops->timer_free ||
	    !lkl_ops->timer_set_oneshot || !lkl_ops->time)
		return -ENODEV;

	clockevents[cpu].timer = lkl_ops->timer_alloc(timer_fns[cpu]);
	return clockevents[cpu].timer ? 0 : -ENOMEM;
}

void lkl_clockevent_init_cpu(unsigned int cpu)
{
	struct clock_event_device *evt = &clockevents[cpu].evt;

	evt->name = "inneros";
	evt->features = CLOCK_EVT_FEAT_ONESHOT;
	evt->set_next_event = clockevent_next_event;
	evt->set_state_shutdown = clockevent_set_state_shutdown;
	evt->cpumask = cpumask_of(cpu);
	clockevents_config_and_register(evt, NSEC_PER_SEC, 1, ULONG_MAX);
}

void lkl_clockevent_run(unsigned int cpu)
{
	struct clock_event_device *evt = &clockevents[cpu].evt;

	/*
	 * A queued expiry can outlive the last CPU token. In particular,
	 * threads_cleanup() can restore IRQs while emitting a shutdown WARN;
	 * never re-enter hrtimer_interrupt once the shutdown gate is closed.
	 */
	if (!lkl_cpu_stopping() && clockevent_state_oneshot(evt))
		evt->event_handler(evt);
}

void lkl_clockevent_free_cpu(unsigned int cpu)
{
	struct lkl_clockevent *ce = &clockevents[cpu];

	if (ce->timer) {
		lkl_ops->timer_free(ce->timer);
		ce->timer = NULL;
	}
}
#else
static struct clock_event_device clockevent = {
	.name			= "inneros",
	.features		= CLOCK_EVT_FEAT_ONESHOT,
	.set_state_oneshot	= clockevent_set_state_oneshot,
	.set_next_event		= clockevent_next_event,
	.set_state_shutdown	= clockevent_set_state_shutdown,
};
#endif

void __init time_init(void)
{
	int ret;
#ifndef CONFIG_LKL_SMP
	unsigned long timer_irq_flags = IRQF_NOBALANCING | IRQF_TIMER;
#endif

	if (!lkl_ops->timer_alloc || !lkl_ops->timer_free ||
	    !lkl_ops->timer_set_oneshot || !lkl_ops->time) {
		pr_err("InnerOS: no time or timer support provided by host\n");
		return;
	}
	ret = lkl_vdso_time_init();
	if (!ret)
		clocksource.vdso_clock_mode = VDSO_CLOCKMODE_LKL_TSC;
	else
		pr_warn("InnerOS: external vDSO clock unavailable: %d\n", ret);

#ifndef CONFIG_LKL_SMP
	timer_irq = lkl_get_free_irq("timer");
	ret = request_irq(timer_irq, timer_irq_handler, timer_irq_flags,
			  "timer", &clockevent);
	if (ret)
		pr_err("InnerOS: failed to request timer IRQ %u\n", timer_irq);
#endif

	ret = clocksource_register_khz(&clocksource, 1000000);
	if (ret)
		pr_err("InnerOS: unable to register clocksource\n");

#ifdef CONFIG_LKL_SMP
	lkl_clockevent_init_cpu(0);
#else
	clockevents_config_and_register(&clockevent, NSEC_PER_SEC, 1, ULONG_MAX);
#endif

	WRITE_ONCE(clock_origin_ns, 0);
	boot_time = lkl_ops->time();
#ifndef CONFIG_LKL_SMP
	pr_info("InnerOS: time and timers initialized (IRQ %d)\n", timer_irq);
#endif
}
