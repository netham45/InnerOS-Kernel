/*
 * threads_many.c - how many threads can ONE guest process have alive at the same time?
 *
 *   ./threads_many <threads> [rounds] [hold-ms]      creates <threads> threads that all stay alive (blocked on one futex-backed barrier) until the last
 *   one exists, then releases and joins them; repeated <rounds> times (reservations must be refunded: round 2 must work as well as round 1).
 *   prints one JSON line {"threads":N,"created":C,"first_errno":E,"alive_threads_status":T,...} and exits 1 when created < threads.
 * Linux limits one process's threads only by threads-max, RLIMIT_NPROC, memory and vm.max_map_count; a guest that stops earlier (EAGAIN at
 * a few hundred) has a product limit.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static pthread_barrier_t barrier;
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t c = PTHREAD_COND_INITIALIZER;
static int release;

static void *worker(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&m);
	while (!release)
		pthread_cond_wait(&c, &m);
	pthread_mutex_unlock(&m);
	return NULL;
}

static int status_threads(void)
{
	char line[256];
	int n = -1;
	FILE *f = fopen("/proc/self/status", "r");

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "Threads: %d", &n) == 1)
			break;
	fclose(f);
	return n;
}

int main(int argc, char **argv)
{
	int want = argc > 1 ? atoi(argv[1]) : 2000, rounds = argc > 2 ? atoi(argv[2]) : 2, hold_ms = argc > 3 ? atoi(argv[3]) : 0, rc = 0;
	pthread_t *t = calloc((size_t)want, sizeof(*t));
	pthread_attr_t attr;

	(void)barrier;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 64 * 1024);
	for (int r = 1; r <= rounds; r++) {
		int created = 0, first_errno = 0, alive;
		struct timespec a, b;

		release = 0;
		clock_gettime(CLOCK_MONOTONIC, &a);
		for (; created < want; created++) {
			int e = pthread_create(&t[created], &attr, worker, NULL);

			if (e) {
				first_errno = e;
				break;
			}
		}
		alive = status_threads();
		clock_gettime(CLOCK_MONOTONIC, &b);
		if (hold_ms)
			usleep((useconds_t)hold_ms * 1000);	/* all threads alive: the caller samples wired memory now */
		pthread_mutex_lock(&m);
		release = 1;
		pthread_cond_broadcast(&c);
		pthread_mutex_unlock(&m);
		for (int i = 0; i < created; i++)
			pthread_join(t[i], NULL);
		printf("{\"round\":%d,\"threads\":%d,\"created\":%d,\"first_errno\":%d,\"first_errno_text\":\"%s\",\"alive_threads_status\":%d,\"create_ms\":%ld}\n", r, want,
		       created, first_errno, first_errno ? strerror(first_errno) : "", alive,
		       (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000));
		fflush(stdout);
		if (created < want)
			rc = 1;
	}
	return rc;
}
