/* wakelat_pin.c = wakelat_prof.c plus a PIN MODE (argv[4]: 0 both threads on the CPU the process starts on (wakelat_prof's behaviour), 1 no affinity at all, 2 waker on CPU 0 and waiter on CPU 1) and the host CPUs the two threads were observed on (sched_getcpu at every iteration: cpu_waker_changes / cpu_waiter_changes / ran_on_waker_cpu).  Original description: wakelat_prof.c (wakelat.c plus a settle mode): wake-to-run latency of a futex waiter on a single CPU.  Thread A (waker) does futex_wake(B) then keeps computing in user mode (spin) for SPIN us;
 * B records the TSC when it resumes.  Reports: latency from the wake call to B running (us, p50/p90/p99/max) and whether A was preempted (gap in A's TSC samples).
 * usage: wakelat_pin [iterations=2000] [spin_us=300] [settle_us=0] [pin_mode=0]   gcc -O2 -static -pthread; prints one JSON line */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
static int pin_mode; static volatile int w_cpu = -1, flag; static volatile uint64_t t_wake, t_run, a_gap_max; static volatile int stop, ready;
static inline uint64_t tsc(void) { unsigned lo, hi; __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
static void *waiter(void *a) { (void)a; if (pin_mode == 2) { cpu_set_t c; CPU_ZERO(&c); CPU_SET(1, &c); sched_setaffinity(0, sizeof c, &c); } while (!stop) { ready = 1; while (flag == 0 && !stop) syscall(SYS_futex, &flag, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0); t_run = tsc(); w_cpu = sched_getcpu(); flag = 0; } return 0; }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 2000; double spin = argc > 2 ? atof(argv[2]) : 300, settle = argc > 3 ? atof(argv[3]) : 0; pthread_t t; cpu_set_t cs; double *lat = malloc(n * sizeof(double)); int preempt_waker = 0, ran_after = 0;
	pin_mode = argc > 4 ? atoi(argv[4]) : 0; double *gapv = malloc(n * sizeof(double)); int same_cpu = 0, total = 0, a_cpu_changes = 0, last_a = -1;
	if (pin_mode == 0) { CPU_ZERO(&cs); CPU_SET(sched_getcpu() < 0 ? 0 : sched_getcpu(), &cs); sched_setaffinity(0, sizeof cs, &cs); }
	else if (pin_mode == 2) { CPU_ZERO(&cs); CPU_SET(0, &cs); sched_setaffinity(0, sizeof cs, &cs); }
	pthread_create(&t, 0, waiter, 0);
	/* tsc per us */
	uint64_t a0 = tsc(); usleep(20000); uint64_t a1 = tsc(); double tpu = (a1 - a0) / 20000.0;
	for (int i = 0; i < n; i++) {
		while (!ready) sched_yield();
		if (settle > 0) { uint64_t se = tsc() + (uint64_t)(settle * tpu); while (tsc() < se) ; } else usleep(200);  /* let B block in futex_wait: usleep (0), or a user-mode spin that takes no syscall and so no timer/irq lease traffic */
		ready = 0; t_run = 0; flag = 1; uint64_t tw = tsc(); syscall(SYS_futex, &flag, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
		uint64_t end = tw + (uint64_t)(spin * tpu), last = tw, gap = 0, now;
		while ((now = tsc()) < end) { if (now - last > gap) gap = now - last; last = now; }
		uint64_t tr = t_run; int ac = sched_getcpu(); if (last_a >= 0 && ac != last_a) a_cpu_changes++; last_a = ac;
		if (tr && tr < end) ran_after++;           /* B ran while A was still in its spin window */
		lat[i] = tr ? (tr > tw ? (tr - tw) / tpu : 0) : -1; if (gap / tpu > 20) preempt_waker++; gapv[i] = gap / tpu;
		while (!t_run) sched_yield();
		total++; if (w_cpu == ac) same_cpu++;
	}
	stop = 1; flag = 1; syscall(SYS_futex, &flag, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); pthread_join(t, 0);
	qsort(gapv, n, sizeof(double), cmp); double g50 = gapv[n/2], g90 = gapv[n*9/10], g99 = gapv[n*99/100], gmax = gapv[n-1];
	int m = 0; for (int i = 0; i < n; i++) if (lat[i] >= 0) lat[m++] = lat[i];
	qsort(lat, m, sizeof(double), cmp);
	{
		/* one JSON line (the K6 probe gates on it): microseconds as integers; the limits are echoed, the harness enforces them */
		printf("{\"probe\":\"wakelat_prof\",\"n\":%d,\"spin_us\":%d,\"settle_us\":%d,\"p50_us\":%d,\"p90_us\":%d,\"p99_us\":%d,\"max_us\":%d,\"ran_inside\":%d,\"waker_gaps\":%d,\"gap_p50_us\":%d,\"gap_p90_us\":%d,\"gap_p99_us\":%d,\"gap_max_us\":%d,\"pin_mode\":%d,\"waiter_on_waker_cpu\":%d,\"waker_cpu_changes\":%d}\n",
		       m, (int)spin, (int)settle, (int)lat[m/2], (int)lat[m*9/10], (int)lat[m*99/100], (int)lat[m-1], ran_after, preempt_waker, (int)g50, (int)g90, (int)g99, (int)gmax, pin_mode, total ? same_cpu : -1, a_cpu_changes);
	}
	return 0;
}
