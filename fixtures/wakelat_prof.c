/* wakelat_prof.c: wake-to-run latency of a futex waiter, in TWO placements, one process, one JSON line (the K6 probe gates on it).
 * Thread A (waker) does futex_wake(B) then keeps computing in user mode (spin) for SPIN us; B records the TSC when it resumes.  Per placement: latency from the wake call to B
 * running (us, p50/p90/p99/max), the number of iterations in which A saw a gap > 20 us in its own TSC samples (A was preempted or interrupted: `waker_gaps`) and the
 * per-iteration maximum gap's percentiles.
 *   same-CPU   (the unprefixed fields)  both threads pinned to the CPU the process starts on.  The woken waiter runs at once ON the waker's CPU and preempts it: this phase measures
 *              the preemption handoff (wake latency; the waker's gap = the waiter's whole occupancy of the CPU).  A blob whose sched_setaffinity is a no-op (the K6 reference blob
 *              before fbe2bcdb: getcpu always 0, no pin) never co-locates the two threads, so the same-CPU waker gaps of two such blobs are not comparable: the K6 gate judges this
 *              phase on p50 wake latency only; gap percentiles are KPI.
 *   cross-CPU  (the x_ fields)          waker pinned to CPU 0, waiter to CPU 1.  Both a blob with real affinity and one without place the threads identically (different host CPUs), so
 *              the waker gaps are comparable: this is the paired gaps-ratio gate.  The pins are best effort: x_pinned = 1 when both succeeded; 0 when the guest has no CPU 1 (the reference
 *              blob's single Linux CPU: sched_setaffinity to CPU 1 is refused) and the threads were left to the host scheduler, which spreads them over the host CPUs.  The phase always
 *              runs; x_cpus = the number of CPUs the guest reports.
 * usage: wakelat_prof [iterations=2000] [spin_us=300] [settle_us=0: 0 = usleep(200) while the waiter blocks; N = user-mode spin of N us (no syscall: no timer/irq lease traffic)]
 *                     [limit_p50_us] [limit_waker_gaps] (both echoed; the harness enforces them)        build: gcc -O2 -static -pthread */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile int flag, stop, ready, waiter_cpu = -1, waiter_pinned;
static volatile uint64_t t_run;
static inline uint64_t tsc(void) { unsigned lo, hi; __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
static int pin(int cpu) { cpu_set_t c; CPU_ZERO(&c); CPU_SET(cpu, &c); return sched_setaffinity(0, sizeof c, &c) == 0; }
static void *waiter(void *a)
{
	if (waiter_cpu >= 0)
		waiter_pinned = pin(waiter_cpu);
	(void)a;
	while (!stop) {
		ready = 1;
		while (flag == 0 && !stop)
			syscall(SYS_futex, &flag, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0);
		t_run = tsc();
		flag = 0;
	}
	return 0;
}
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

struct phase { int pinned, n, p50, p90, p99, max, ran_inside, gaps, gap_p50, gap_p90, gap_p99, gap_max; };

/* One placement.  waker_cpu < 0: pin the waker to the CPU it is on (waiter inherits it); otherwise waker on waker_cpu and the waiter on wcpu. */
static void run_phase(struct phase *r, int n, double spin, double settle, double tpu, int waker_cpu, int wcpu)
{
	double *lat = malloc(n * sizeof(double)), *gapv = malloc(n * sizeof(double));
	pthread_t t;
	int preempt_waker = 0, ran_after = 0, m = 0, waker_pinned = 1;

	flag = stop = ready = waiter_pinned = 0;
	waiter_cpu = wcpu;
	if (waker_cpu < 0) {
		int c = sched_getcpu();
		pin(c < 0 ? 0 : c);
	} else {
		waker_pinned = pin(waker_cpu);
	}
	pthread_create(&t, 0, waiter, 0);
	for (int i = 0; i < n; i++) {
		while (!ready)
			sched_yield();
		if (settle > 0) { uint64_t se = tsc() + (uint64_t)(settle * tpu); while (tsc() < se) ; } else usleep(200);
		ready = 0; t_run = 0; flag = 1;
		uint64_t tw = tsc();
		syscall(SYS_futex, &flag, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
		uint64_t end = tw + (uint64_t)(spin * tpu), last = tw, gap = 0, now;
		while ((now = tsc()) < end) { if (now - last > gap) gap = now - last; last = now; }
		uint64_t tr = t_run;
		if (tr && tr < end) ran_after++;           /* B ran while A was still in its spin window */
		lat[i] = tr ? (tr > tw ? (tr - tw) / tpu : 0) : -1;
		gapv[i] = gap / tpu;
		if (gapv[i] > 20) preempt_waker++;
		while (!t_run) sched_yield();
	}
	stop = 1; flag = 1; syscall(SYS_futex, &flag, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); pthread_join(t, 0);
	r->pinned = waker_pinned && (wcpu < 0 || waiter_pinned);
	for (int i = 0; i < n; i++) if (lat[i] >= 0) lat[m++] = lat[i];
	qsort(lat, m, sizeof(double), cmp);
	qsort(gapv, n, sizeof(double), cmp);
	r->n = m; r->p50 = (int)lat[m / 2]; r->p90 = (int)lat[m * 9 / 10]; r->p99 = (int)lat[m * 99 / 100]; r->max = (int)lat[m - 1];
	r->ran_inside = ran_after; r->gaps = preempt_waker;
	r->gap_p50 = (int)gapv[n / 2]; r->gap_p90 = (int)gapv[n * 9 / 10]; r->gap_p99 = (int)gapv[n * 99 / 100]; r->gap_max = (int)gapv[n - 1];
	free(lat); free(gapv);
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 2000;
	double spin = argc > 2 ? atof(argv[2]) : 300, settle = argc > 3 ? atof(argv[3]) : 0;
	long p50_lim = argc > 4 ? atol(argv[4]) : 0, gaps_lim = argc > 5 ? atol(argv[5]) : 0;
	struct phase same, cross;
	cpu_set_t all;

	CPU_ZERO(&all);
	sched_getaffinity(0, sizeof all, &all);
	uint64_t a0 = tsc(); usleep(20000); uint64_t a1 = tsc();
	double tpu = (a1 - a0) / 20000.0;
	run_phase(&same, n, spin, settle, tpu, -1, -1);
	run_phase(&cross, n, spin, settle, tpu, 0, 1);
	/* one JSON line (the K6 probe gates on it): microseconds as integers; the limits are echoed, the harness enforces them */
	printf("{\"probe\":\"wakelat_prof\",\"n\":%d,\"spin_us\":%d,\"settle_us\":%d,\"p50_us\":%d,\"p90_us\":%d,\"p99_us\":%d,\"max_us\":%d,\"ran_inside\":%d,\"waker_gaps\":%d,"
	       "\"gap_p50_us\":%d,\"gap_p90_us\":%d,\"gap_p99_us\":%d,\"gap_max_us\":%d,"
	       "\"x_cpus\":%d,\"x_pinned\":%d,\"x_n\":%d,\"x_p50_us\":%d,\"x_p90_us\":%d,\"x_p99_us\":%d,\"x_max_us\":%d,\"x_ran_inside\":%d,\"x_waker_gaps\":%d,"
	       "\"x_gap_p50_us\":%d,\"x_gap_p90_us\":%d,\"x_gap_p99_us\":%d,\"x_gap_max_us\":%d,\"limit_p50_us\":%ld,\"limit_gaps\":%ld}\n",
	       same.n, (int)spin, (int)settle, same.p50, same.p90, same.p99, same.max, same.ran_inside, same.gaps,
	       same.gap_p50, same.gap_p90, same.gap_p99, same.gap_max,
	       CPU_COUNT(&all), cross.pinned, cross.n, cross.p50, cross.p90, cross.p99, cross.max, cross.ran_inside, cross.gaps,
	       cross.gap_p50, cross.gap_p90, cross.gap_p99, cross.gap_max, p50_lim, gaps_lim);
	return 0;
}
