/* Prove FUTEX_WAIT actually slept before checking bind accounting externally. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 32

static unsigned int word;
static atomic_uint ready;
static unsigned int sleeps;

static void *waiter(void *unused)
{
	const struct timespec timeout = { .tv_sec = 2 };
	struct rusage before, after;

	(void)unused;
	for (unsigned int i = 1; i <= ROUNDS; i++) {
		if (getrusage(RUSAGE_THREAD, &before)) {
			perror("getrusage before FUTEX_WAIT");
			exit(1);
		}
		atomic_store_explicit(&ready, i, memory_order_release);
		if (syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &timeout, NULL, 0)) {
			perror("FUTEX_WAIT");
			exit(1);
		}
		if (getrusage(RUSAGE_THREAD, &after)) {
			perror("getrusage after FUTEX_WAIT");
			exit(1);
		}
		sleeps += after.ru_nvcsw > before.ru_nvcsw;
	}
	return NULL;
}

int main(void)
{
	unsigned int wakes = 0;
	struct timespec end, now;
	pthread_t thread;
	int err = pthread_create(&thread, NULL, waiter, NULL);

	if (err) {
		errno = err;
		perror("pthread_create");
		return 1;
	}
	clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_sec += 4;
	while (wakes < ROUNDS) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec > end.tv_sec ||
		    (now.tv_sec == end.tv_sec && now.tv_nsec >= end.tv_nsec))
			break;
		if (atomic_load_explicit(&ready, memory_order_acquire) > wakes) {
			long n = syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);

			if (n < 0) {
				perror("FUTEX_WAKE");
				return 1;
			}
			if (n == 1) {
				wakes++;
				continue;
			}
		}
		sched_yield();
	}
	if (wakes != ROUNDS)
		return 1;
	err = pthread_join(thread, NULL);
	if (err) {
		errno = err;
		perror("pthread_join");
		return 1;
	}
	/* A wake racing a still-running syscall may avoid sleep. Require a
	 * witnessed voluntary switch in at least one round. */
	printf("FUTEX_DIRECT_BLOCK waits=%u wakes=%u sleeps=%u\n", ROUNDS, wakes, sleeps);
	return sleeps == 0;
}
