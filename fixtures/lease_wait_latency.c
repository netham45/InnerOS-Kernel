/*
 * lease_wait_latency.c - how long does a guest thread wait to ENTER Linux while another task is inside one long kernel loop?
 *
 * HOGS threads loop read(/dev/zero, 32 MiB): one syscall = a long in-kernel clear_user loop with a cond_resched() per page, holding the
 * CPU lease the whole time unless the lease courtesy parks it.  One probe thread times getppid() (a real syscall entry that must take the
 * lease) and records the worst and the p99.9.  Without the courtesy the probe waits out each read (tens of ms); with it, about the
 * courtesy threshold (~300 us) plus the park.
 *
 *   ./lease_wait_latency <seconds> <hogs> <limit-us>      exit 1 when the worst probe latency exceeds limit-us (0 = report only)
 *   prints one JSON line.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CHUNK (32u << 20)
static volatile int stop;
static unsigned long long reads;

static unsigned long long now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
}

static void *hog(void *arg)
{
	char *buf = malloc(CHUNK);
	int fd = open("/dev/zero", O_RDONLY);

	(void)arg;
	if (!buf || fd < 0)
		return NULL;
	while (!stop) {
		if (read(fd, buf, CHUNK) > 0)
			__atomic_fetch_add(&reads, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static int cmp(const void *a, const void *b)
{
	unsigned long long x = *(const unsigned long long *)a, y = *(const unsigned long long *)b;

	return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 10, hogs = argc > 2 ? atoi(argv[2]) : 1;
	unsigned long long limit_ns = (argc > 3 ? strtoull(argv[3], 0, 10) : 0) * 1000ull;
	unsigned long long end = now_ns() + (unsigned long long)secs * 1000000000ull, *lat, n = 0, cap = 4u << 20;
	pthread_t t[64];

	if (hogs > 64)
		hogs = 64;
	lat = malloc(cap * sizeof(*lat));
	for (int i = 0; i < hogs; i++)
		pthread_create(&t[i], NULL, hog, NULL);
	usleep(100000);
	while (now_ns() < end && n < cap) {
		unsigned long long a = now_ns();

		syscall(SYS_getppid);
		lat[n++] = now_ns() - a;
	}
	stop = 1;
	for (int i = 0; i < hogs; i++)
		pthread_join(t[i], NULL);
	qsort(lat, n, sizeof(*lat), cmp);
	printf("{\"probe\":\"lease_wait_latency\",\"seconds\":%d,\"hogs\":%d,\"probes\":%llu,\"hog_reads\":%llu,\"p50_us\":%llu,\"p99_us\":%llu,\"p999_us\":%llu,\"max_us\":%llu,\"limit_us\":%llu}\n",
	       secs, hogs, n, reads, lat[n / 2] / 1000, lat[n * 99 / 100] / 1000, lat[n * 999 / 1000] / 1000, lat[n - 1] / 1000, limit_ns / 1000);
	return limit_ns && lat[n - 1] > limit_ns ? 1 : 0;
}
