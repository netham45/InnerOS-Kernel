/* wakelat.c: wake-to-run latency of a futex waiter on a single CPU.  Thread A (waker) does futex_wake(B) then keeps computing in user mode (spin) for SPIN us;
 * B records the TSC when it resumes.  Reports: latency from the wake call to B running (us, p50/p90/p99/max) and whether A was preempted (gap in A's TSC samples).
 * usage: wakelat [iterations=2000] [spin_us=300]   gcc -O2 -static -pthread */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
static volatile int flag; static volatile uint64_t t_wake, t_run, a_gap_max; static volatile int stop, ready;
static inline uint64_t tsc(void) { unsigned lo, hi; __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
static void *waiter(void *a) { (void)a; while (!stop) { ready = 1; while (flag == 0 && !stop) syscall(SYS_futex, &flag, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0); t_run = tsc(); flag = 0; } return 0; }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 2000; double spin = argc > 2 ? atof(argv[2]) : 300; pthread_t t; cpu_set_t cs; double *lat = malloc(n * sizeof(double)); int preempt_waker = 0, ran_after = 0;
	CPU_ZERO(&cs); CPU_SET(sched_getcpu() < 0 ? 0 : sched_getcpu(), &cs); sched_setaffinity(0, sizeof cs, &cs);
	pthread_create(&t, 0, waiter, 0);
	/* tsc per us */
	uint64_t a0 = tsc(); usleep(20000); uint64_t a1 = tsc(); double tpu = (a1 - a0) / 20000.0;
	for (int i = 0; i < n; i++) {
		while (!ready) sched_yield();
		usleep(200);  /* let B block in futex_wait */
		ready = 0; t_run = 0; flag = 1; uint64_t tw = tsc(); syscall(SYS_futex, &flag, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
		uint64_t end = tw + (uint64_t)(spin * tpu), last = tw, gap = 0, now;
		while ((now = tsc()) < end) { if (now - last > gap) gap = now - last; last = now; }
		uint64_t tr = t_run;
		if (tr && tr < end) ran_after++;           /* B ran while A was still in its spin window */
		lat[i] = tr ? (tr > tw ? (tr - tw) / tpu : 0) : -1; if (gap / tpu > 20) preempt_waker++;
		while (!t_run) sched_yield();
	}
	stop = 1; flag = 1; syscall(SYS_futex, &flag, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); pthread_join(t, 0);
	int m = 0; for (int i = 0; i < n; i++) if (lat[i] >= 0) lat[m++] = lat[i];
	qsort(lat, m, sizeof(double), cmp);
	printf("n=%d spin=%.0fus: waiter latency us p50=%.1f p90=%.1f p99=%.1f max=%.1f; waiter ran INSIDE the waker's %.0f us spin window %d times (%.1f%%), waker saw a >20us gap %d times\n", m, spin, lat[m/2], lat[m*9/10], lat[m*99/100], lat[m-1], spin, ran_after, 100.0 * ran_after / n, preempt_waker);
	return 0;
}
