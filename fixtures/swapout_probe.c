/* SPDX-License-Identifier: MIT */
/*
 * swapout_probe: programs being swapped out and moved while they run (scripts/core-swapout.py).  One JSON object per line; exit 0 = the run verified.
 *
 *   swapout_probe speed SWAPDEV MIB RECLAIMERS SPINNERS
 *       One program, MIB of memory.  RECLAIMERS threads have a part of it swapped out each (MADV_PAGEOUT, 2 MiB per call) while SPINNERS threads keep the other CPUs in the
 *       program, as a game's do, and one more thread touches fresh pages and notes how long each took: what the program feels of it.
 *   swapout_probe stale SWAPDEV MIB WRITERS SECONDS
 *       WRITERS threads increment a counter in every page of MIB of memory, each in pages of its own, while other threads have the same pages swapped out all the time and
 *       have the kernel move pages together (compact_memory).  A second program takes the freed pages at once, fills them, looks whether they stay as it left them, and gives
 *       them back.  A page still mapped after it was given away shows as an increment that is lost, a counter that isn't the program's, or a filled page that changed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PAGE 4096ul
#define CHUNK (2ul << 20)
#define TAG 0x6f776e6572000000ull

static unsigned char *mem;
static uint64_t bytes;
static unsigned reclaimers, writers;
static volatile int stop;
static pthread_barrier_t go;

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void die(const char *what)
{
	printf("{\"fixture\":\"swapout_probe\",\"event\":\"error\",\"what\":\"%s\",\"errno\":%d}\n", what, errno);
	exit(2);
}

static uint64_t vmstat(const char *key)
{
	char name[64];
	unsigned long long value, found = 0;
	FILE *f = fopen("/proc/vmstat", "r");

	while (f && fscanf(f, "%63s %llu", name, &value) == 2)
		if (!strcmp(name, key))
			found = value;
	if (f)
		fclose(f);
	return found;
}

/* A guest kernel turns its swap disk on by itself: NULL then.  It has no udev: a /dev/NAME that is missing gets a node under /mnt.  zswap would keep the pages in memory. */
static const char *swap_on(const char *dev)
{
	static unsigned char head[PAGE];
	static char made[64];
	const char *name = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;
	uint32_t info[3] = { 1, 0, 0 };
	unsigned major, minor;
	char path[96];
	off_t size;
	FILE *f;
	int fd;

	snprintf(path, sizeof(path), "/sys/block/%s/dev", name);
	if (access(dev, F_OK) && (f = fopen(path, "r")) != NULL) {
		snprintf(made, sizeof(made), "/mnt/%s", name);
		unlink(made);
		if (fscanf(f, "%u:%u", &major, &minor) == 2 && !mknod(made, S_IFBLK | 0600, makedev(major, minor)))
			dev = made;
		fclose(f);
	}
	fd = open("/sys/module/zswap/parameters/enabled", O_WRONLY);
	if (fd >= 0) {
		if (write(fd, "N", 1) != 1)
			die("zswap");
		close(fd);
	}
	f = fopen("/proc/swaps", "r");
	if (f && fgets(path, sizeof(path), f) && fgets(path, sizeof(path), f))
		return NULL;
	fd = open(dev, O_RDWR);
	if (fd < 0 || (size = lseek(fd, 0, SEEK_END)) <= 0)
		die("swap-device");
	info[1] = (uint32_t)(size / PAGE - 1);
	memcpy(head + 1024, info, sizeof(info));
	memcpy(head + PAGE - 10, "SWAPSPACE2", 10);
	if (pwrite(fd, head, PAGE, 0) != (ssize_t)PAGE || fsync(fd))
		die("swap-header");
	close(fd);
	if (swapon(dev, 0))
		die("swapon");
	return dev;
}

static void *map(uint64_t size)
{
	void *p = mmap(NULL, size + CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED)
		die("mmap");
	p = (void *)(((uintptr_t)p + CHUNK - 1) & ~(CHUNK - 1));
	madvise(p, size, MADV_NOHUGEPAGE);
	return p;
}

static void start(void *(*fn)(void *), unsigned long n, pthread_t *id)
{
	if (pthread_create(id, NULL, fn, (void *)n))
		die("thread");
}

/* ---- speed ---- */

static void *reclaim(void *arg)
{
	uint64_t at = (uint64_t)arg * CHUNK;

	pthread_barrier_wait(&go);
	for (; at < bytes; at += reclaimers * CHUNK)
		if (madvise(mem + at, CHUNK, MADV_PAGEOUT))
			die("pageout");
	return NULL;
}

static void *spin(void *arg)
{
	while (!stop)
		__asm__ volatile("pause");
	return arg;
}

static uint64_t touch_worst, touch_count;

static void *touch(void *arg)
{
	const uint64_t size = 64ul << 20;
	unsigned char *fresh = map(size);
	uint64_t at = 0;

	while (!stop) {
		uint64_t t = now_ns();

		fresh[at] = 1;
		t = now_ns() - t;
		if (t > touch_worst)
			touch_worst = t;
		touch_count++;
		at += PAGE;
		if (at == size) {
			madvise(fresh, size, MADV_DONTNEED);
			at = 0;
		}
	}
	return arg;
}

static int speed(unsigned spinners)
{
	pthread_t r[16], s[17];
	uint64_t i, t, out;

	mem = map(bytes);
	for (i = 0; i < bytes; i += PAGE)
		*(uint64_t *)(mem + i) = i ^ TAG;
	pthread_barrier_init(&go, NULL, reclaimers + 1);
	for (i = 0; i < reclaimers; i++)
		start(reclaim, i, &r[i]);
	for (i = 0; i < spinners; i++)
		start(spin, i, &s[i]);
	start(touch, 0, &s[spinners]);
	usleep(200000);
	touch_worst = 0;
	out = vmstat("pswpout");
	pthread_barrier_wait(&go);
	t = now_ns();
	for (i = 0; i < reclaimers; i++)
		pthread_join(r[i], NULL);
	t = now_ns() - t;
	stop = 1;
	for (i = 0; i <= spinners; i++)
		pthread_join(s[i], NULL);
	out = vmstat("pswpout") - out;
	for (i = 0; i < bytes; i += PAGE)
		if (*(uint64_t *)(mem + i) != (i ^ TAG))
			die("wrong-after-swap");
	printf("{\"fixture\":\"swapout_probe\",\"event\":\"result\",\"mode\":\"speed\",\"mib\":%llu,\"reclaimers\":%u,\"spinners\":%u,\"ms\":%llu,\"pswpout\":%llu,\"mib_per_s\":%llu,"
	       "\"touches\":%llu,\"slowest_touch_us\":%llu}\n", (unsigned long long)(bytes >> 20), reclaimers, spinners, (unsigned long long)(t / 1000000), (unsigned long long)out,
	       (unsigned long long)((out * PAGE >> 20) * 1000000000ull / t), (unsigned long long)touch_count, (unsigned long long)(touch_worst / 1000));
	return out * PAGE < bytes / 10 * 9;	/* most of it must have gone to swap for the time to mean anything */
}

/* ---- stale ---- */

struct cell {
	uint64_t tag, count;
};

static struct {
	uint64_t writes, lost, foreign;
} seen[16];

static void *write_counts(void *arg)
{
	const unsigned long me = (unsigned long)arg;
	const uint64_t pages = bytes / PAGE / writers;
	uint64_t *want = calloc(pages, sizeof(*want)), i, x = me * 0x9e3779b97f4a7c15ull + 1;

	if (!want)
		die("calloc");
	pthread_barrier_wait(&go);
	while (!stop) {
		volatile struct cell *c;
		uint64_t tag, count;

		x ^= x << 13, x ^= x >> 7, x ^= x << 17;
		i = x % pages;
		c = (volatile struct cell *)(mem + (i * writers + me) * PAGE + (i % 200) * sizeof(*c));
		tag = c->tag;
		count = c->count;
		if (tag != (TAG ^ i))
			seen[me].foreign++;
		else if (count != want[i])
			seen[me].lost++;
		c->tag = TAG ^ i;
		c->count = want[i] = count + 1;
		seen[me].writes++;
	}
	return arg;
}

static void *swap_out(void *arg)
{
	uint64_t at = (uint64_t)arg * CHUNK;

	pthread_barrier_wait(&go);
	while (!stop) {
		madvise(mem + at % bytes, CHUNK, MADV_PAGEOUT);
		at += CHUNK;
	}
	return NULL;
}

static void *compact(void *arg)
{
	int fd = open("/proc/sys/vm/compact_memory", O_WRONLY);

	while (fd >= 0 && !stop) {
		if (write(fd, "1", 1) != 1)
			break;
		usleep(20000);
	}
	return arg;
}

/* The second program: takes pages as they come free. */
static int taker(uint64_t size, int seconds)
{
	const uint64_t until = now_ns() + (uint64_t)seconds * 1000000000ull;
	uint64_t round, i, k, wrong = 0;

	for (round = 1; now_ns() < until; round++) {
		uint64_t *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

		if (p == MAP_FAILED)
			return 3;
		for (i = 0; i < size / 8; i++)
			p[i] = round;
		for (k = 0; k < 4; k++)
			for (i = 0; i < size / 8; i++)
				wrong += p[i] != round;
		munmap(p, size);
	}
	printf("{\"fixture\":\"swapout_probe\",\"event\":\"taker\",\"rounds\":%llu,\"wrong\":%llu}\n", (unsigned long long)round, (unsigned long long)wrong);
	fflush(stdout);
	return wrong != 0;
}

static int stale(int seconds)
{
	uint64_t i, writes = 0, lost = 0, foreign = 0, out, moved, others = 0;
	pthread_t w[16], r[2], c;
	int status;
	pid_t pid = fork();

	if (pid == 0)
		_exit(taker(32ul << 20, seconds));
	bytes = bytes / CHUNK * CHUNK;
	mem = map(bytes);
	for (i = 0; i < bytes / PAGE / writers * writers; i++) {
		const uint64_t n = i / writers;

		((struct cell *)(mem + i * PAGE))[n % 200].tag = TAG ^ n;
	}
	out = vmstat("pswpout");
	moved = vmstat("pgmigrate_success");
	pthread_barrier_init(&go, NULL, writers + 2);
	for (i = 0; i < writers; i++)
		start(write_counts, i, &w[i]);
	for (i = 0; i < 2; i++)
		start(swap_out, i * (bytes / CHUNK / 2), &r[i]);
	start(compact, 0, &c);
	waitpid(pid, &status, 0);
	stop = 1;
	for (i = 0; i < writers; i++)
		pthread_join(w[i], NULL);
	for (i = 0; i < 2; i++)
		pthread_join(r[i], NULL);
	pthread_join(c, NULL);
	for (i = 0; i < writers; i++) {
		writes += seen[i].writes;
		lost += seen[i].lost;
		foreign += seen[i].foreign;
	}
	others = WIFEXITED(status) ? (uint64_t)WEXITSTATUS(status) : 99;
	out = vmstat("pswpout") - out;
	moved = vmstat("pgmigrate_success") - moved;
	printf("{\"fixture\":\"swapout_probe\",\"event\":\"result\",\"mode\":\"stale\",\"seconds\":%d,\"writes\":%llu,\"lost\":%llu,\"foreign\":%llu,\"taker_status\":%llu,\"pswpout\":%llu,"
	       "\"moved\":%llu}\n", seconds, (unsigned long long)writes, (unsigned long long)lost, (unsigned long long)foreign, (unsigned long long)others, (unsigned long long)out,
	       (unsigned long long)moved);
	return lost || foreign || others || out < 10000;
}

int main(int argc, char **argv)
{
	const char *dev;
	int bad;

	if (argc != 6)
		die("usage");
	setvbuf(stdout, NULL, _IOLBF, 0);
	bytes = strtoull(argv[3], NULL, 0) << 20;
	dev = swap_on(argv[2]);
	if (!strcmp(argv[1], "speed")) {
		reclaimers = (unsigned)atoi(argv[4]);
		if (!reclaimers || reclaimers > 16 || atoi(argv[5]) < 0 || atoi(argv[5]) > 16)
			die("usage");
		bad = speed((unsigned)atoi(argv[5]));
	} else {
		writers = (unsigned)atoi(argv[4]);
		if (!writers || writers > 14)
			die("usage");
		bad = stale(atoi(argv[5]));
	}
	if (mem)
		munmap(mem, bytes);
	if (dev && swapoff(dev))
		die("swapoff");
	return bad;
}
