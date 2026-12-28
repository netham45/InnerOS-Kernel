/*
 * PID 1 of the test kernel of tests/zram_writeback_uml_host.py.  Swap is set up as on the console: our disk, and above it a zram device as Bazzite's zram-generator makes it
 * (zstd, half of memory, priority 100, no backing device).
 *   cold   a program's memory is swapped out and not used again, another's is used every few seconds.  Nothing moves while memory is free.  Then a game wants more than is
 *          free: the first one's pages leave memory for the disk, the second one's stay in zram, the game fits.  All of it comes back as it was, also after swapoff.
 *   full   idle programs have swapped out more than the size the distribution gave zram, and are on the disk.  Then a game uses more than fits, but would fit compressed: what
 *          it swaps out stays in memory, and the game reads next to nothing from the disk.
 *   game   what Borderlands 4 did on the console: a game with half as much memory again as there is, that goes about its world and comes back to places after seconds or
 *          minutes, while the desktop's programs are idle.  Its pages stay in memory: little is read from the disk, and most of what is read along is used.
 *   fill   a program fills twice the memory there is as fast as it can, from four threads, while an idle one is in memory: swap has room for all of it.  Nothing is killed, no
 *          thread stands still, and every page comes back as it was.  Then once more, and the disk answers nothing for 20 seconds: the program waits, and lives.  Memory is full of
 *          compressed pages afterwards, and looking at all of them again takes up to ten minutes on a busy host: there it looks at one page in 16.
 *   race   programs use their pages while these are on their way to the disk and back, and the disk is taken away and added again meanwhile.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096ul
#define WORDS (PAGE / 8)
#define MIB (1ul << 20)
#define COLD (240 * MIB)
#define HOT (16 * MIB)
#define DISK (1024 * MIB)
#define ZRAM (320 * MIB)

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); } } while (0)

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void nap(double s)
{
	struct timespec t = { (time_t)s, (long)((s - (time_t)s) * 1e9) };

	nanosleep(&t, NULL);
}

/* The nth number of a file, the first one after `key` if given. */
static long number(const char *file, const char *key, int nth)
{
	static __thread char buf[8192];
	int fd = open(file, O_RDONLY);
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	char *p = buf, *end;
	long v = -1;

	close(fd);
	buf[n > 0 ? n : 0] = 0;
	if (key && !(p = strstr(buf, key)))
		return -1;
	for (p += key ? strlen(key) : 0; nth >= 0; nth--, p = end) {
		while (*p && (*p < '0' || *p > '9'))
			p++;
		if (!*p)
			return -1;
		v = strtol(p, &end, 10);
	}
	return v;
}

static long zram_bytes(void) { return number("/sys/block/zram0/mm_stat", NULL, 2); }
static long disk_pages(void) { return number("/sys/block/zram0/bd_stat", NULL, 0); }	/* zram's pages that are on the disk */
static long disk_reads(void) { return number("/sys/block/zram0/bd_stat", NULL, 1); }
static long disk_writes(void) { return number("/sys/block/zram0/bd_stat", NULL, 2); }
static long disk_requests(void) { return number("/sys/block/ubda/stat", NULL, 0); }	/* reads the disk was asked for */
static long disk_used_kib(void) { return number("/proc/swaps", "ubda", 1); }

static void put(const char *file, const char *text)
{
	int fd = open(file, O_WRONLY);

	CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
	close(fd);
}

static void swap_on(const char *dev, unsigned long bytes, int prio)
{
	static char page[PAGE];
	uint32_t *h = (uint32_t *)(page + 1024);
	int fd = open(dev, O_RDWR);

	h[0] = 1;
	h[1] = bytes / PAGE - 1;
	memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
	CHECK(fd >= 0 && write(fd, page, PAGE) == (ssize_t)PAGE && fsync(fd) == 0);
	close(fd);
	CHECK(swapon(dev, prio < 0 ? 0 : SWAP_FLAG_PREFER | prio) == 0);
}

static uint64_t next(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return *s;
}

static unsigned noise = WORDS / 2;	/* so much of a page is random and does not compress: half */

static void fill(uint64_t *p, uint64_t id)
{
	uint64_t s = id * 0x9e3779b97f4a7c15ull | 1;

	for (unsigned i = 0; i < noise; i++)
		p[i] = next(&s);
	for (unsigned i = noise; i < WORDS; i++)
		p[i] = id;
}

static int right(const uint64_t *p, uint64_t id)
{
	uint64_t s = id * 0x9e3779b97f4a7c15ull | 1;

	for (unsigned i = 0; i < noise; i++)
		if (p[i] != next(&s))
			return 0;
	for (unsigned i = noise; i < WORDS; i++)
		if (p[i] != id)
			return 0;
	return 1;
}

static uint64_t *program(size_t bytes, uint64_t id)
{
	uint64_t *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	CHECK(m != MAP_FAILED);
	for (size_t i = 0; i < bytes / PAGE; i++)
		fill(m + i * WORDS, id + i);
	return m;
}

static size_t wrong(const uint64_t *m, size_t bytes, uint64_t id)
{
	size_t n = 0;

	for (size_t i = 0; i < bytes / PAGE; i++)
		n += !right(m + i * WORDS, id + i);
	return n;
}

/* The program in use: back into memory, then swapped out again. */
static long use(uint64_t *hot)
{
	long reads = disk_reads();

	CHECK(wrong(hot, HOT, 1ull << 32) == 0);
	reads = disk_reads() - reads;
	CHECK(madvise(hot, HOT, MADV_PAGEOUT) == 0);
	return reads;
}

static void cold(void)
{
	uint64_t *hot = program(HOT, 1ull << 32), *idle = program(COLD, 1);
	unsigned char *in;
	uint64_t *game;
	size_t size, resident = 0;
	long before, after, hot_reads = 0, reads, requests;
	double start;

	CHECK(madvise(idle, COLD, MADV_PAGEOUT) == 0);
	start = now();
	while (now() - start < 36) {
		use(hot);
		nap(4);
	}
	before = zram_bytes();
	printf("RESULT memory free: zram_mib=%ld on_disk_mib=%ld\n", before >> 20, disk_pages() / 256);
	CHECK(before > (long)COLD / 3);
	CHECK(disk_pages() == 0);

	/* The game: what is free, and nearly all that the idle program's compressed pages take. */
	size = (number("/proc/meminfo", "MemAvailable:", 0) * 1024 + before / 10 * 9) & -PAGE;
	game = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(game != MAP_FAILED);
	start = now();
	for (int round = 0; now() - start < 25; round++) {
		for (size_t i = 0; i < size / PAGE; i++) {
			if (round)
				game[i * WORDS]++;
			else
				fill(game + i * WORDS, i);
			if (i % 32768 == 0)
				hot_reads += use(hot);
		}
		nap(0.2);
	}
	after = zram_bytes();
	in = malloc(size / PAGE);
	CHECK(mincore(game, size, in) == 0);
	for (size_t i = 0; i < size / PAGE; i++)
		resident += in[i] & 1;
	printf("RESULT game: size_mib=%zu in_memory_mib=%zu zram_mib=%ld on_disk_mib=%ld hot_reads_from_disk=%ld\n", size >> 20, resident / 256, after >> 20, disk_pages() / 256, hot_reads);
	CHECK(disk_pages() > (long)(COLD / PAGE) / 2);		/* the idle program left memory */
	CHECK(after < before / 10 * 6);
	CHECK(hot_reads == 0);					/* the one in use did not */
	CHECK(resident > size / PAGE / 10 * 9);			/* the game got the room */
	munmap(game, size);

	/* The program comes back, half of it, 64 KiB with each read of the disk. */
	reads = disk_reads();
	requests = disk_requests();
	start = now();
	CHECK(wrong(idle, COLD / 2, 1) == 0);
	reads = disk_reads() - reads;
	requests = disk_requests() - requests;
	printf("RESULT back: ms=%.0f pages_from_disk=%ld disk_reads=%ld\n", (now() - start) * 1000, reads, requests);
	CHECK(reads > (long)(COLD / PAGE) / 8);
	CHECK(requests * 12 < reads);

	/* The disk goes away with the other half on it. */
	CHECK(swapoff("/dev/ubda") == 0);
	CHECK(disk_pages() == 0);
	CHECK(wrong(idle, COLD, 1) == 0);
	CHECK(wrong(hot, HOT, 1ull << 32) == 0);
	munmap(idle, COLD);
	munmap(hot, HOT);
}

#define FULL_ZRAM (128 * MIB)	/* what the distribution asks for in `full` */
#define FULL_IDLE (384 * MIB)

static void full(void)
{
	uint64_t *idle = program(FULL_IDLE, 1), *game, s = 1;
	long before, used, reads = 0, read_kib = 0;
	double start, ms = 0;
	size_t size, n;
	const int rounds = 4;

	CHECK(madvise(idle, FULL_IDLE, MADV_PAGEOUT) == 0);
	nap(31);

	/* A quarter of a page of the game's does not compress.  It uses three halves of the memory there is for it: with a third of it compressed it fits. */
	before = zram_bytes();
	noise = WORDS / 4;
	size = (number("/proc/meminfo", "MemTotal:", 0) * 1024 - 160 * MIB) / 2 * 3 & -PAGE;
	n = size / PAGE;
	game = program(size, 1ull << 40);
	start = now();
	while (now() - start < 5 || (now() - start < 60 && disk_pages() / 256 < (long)(FULL_IDLE / MIB) / 10 * 9))	/* the idle programs' pages leave memory */
		CHECK(right(game + next(&s) % n * WORDS, 1) >= 0);
	for (int round = 0; round < rounds; round++) {
		const long requests = disk_requests(), kib = number("/sys/block/ubda/stat", NULL, 2) / 2;
		size_t bad = 0;

		start = now();
		for (size_t i = 0; i < n; i++) {
			const size_t at = next(&s) % n;

			bad += !right(game + at * WORDS, (1ull << 40) + at);
		}
		CHECK(bad == 0);
		reads += disk_requests() - requests;
		read_kib += number("/sys/block/ubda/stat", NULL, 2) / 2 - kib;
		ms += (now() - start) * 1000;
	}
	used = number("/proc/swaps", "zram0", 1);
	printf("RESULT full: game_mib=%zu zram_before_mib=%ld zram_mib=%ld zram_slots_used_mib=%ld idle_on_disk_mib=%ld; a round of the game: disk_reads=%ld read_mib=%ld ms=%.0f\n", size >> 20,
	       before >> 20, zram_bytes() >> 20, used >> 10, disk_pages() / 256, reads / rounds, read_kib / rounds / 1024, ms / rounds);
	CHECK(reads / rounds < (long)n / 200);
	munmap(game, size);

	/* What the idle programs swapped out is still right, also what found no place on zram. */
	noise = WORDS / 2;
	CHECK(wrong(idle, FULL_IDLE, 1) == 0);
	munmap(idle, FULL_IDLE);
}

#define WORLD (640 * MIB)
#define PLACE 256		/* pages: one place of the world */
#define OBJECT 8		/* pages the game uses one after the other */
#define ALWAYS (48 * MIB)	/* used all the time */
#define STEPS 1800
#define STEP_S 0.05

/* One page in eight does not compress, the others to an eighth. */
static void game_noise(size_t page)
{
	noise = page % 8 ? WORDS / 8 : WORDS;
}

static void game(void)
{
	const size_t n = WORLD / PAGE, places = n / PLACE;
	uint64_t *idle = program(128 * MIB, 1), *world, *always, s = 1;
	long requests, kib, along, used, faults, cache = 0;
	double waited = 0, longest = 0, start;
	size_t place = 0, bad = 0;

	CHECK(madvise(idle, 128 * MIB, MADV_PAGEOUT) == 0);
	always = program(ALWAYS, 1ull << 41);
	world = mmap(NULL, WORLD, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(world != MAP_FAILED);
	for (size_t i = 0; i < n; i++) {
		game_noise(i);
		fill(world + i * WORDS, (1ull << 40) + i);
	}

	requests = disk_requests();
	kib = number("/sys/block/ubda/stat", NULL, 2) / 2;
	along = number("/proc/vmstat", "swap_ra ", 0);
	used = number("/proc/vmstat", "swap_ra_hit ", 0);
	faults = number("/proc/vmstat", "pgmajfault ", 0);
	start = now();
	for (int step = 0; step < STEPS; step++) {
		double step_waited = 0;

		for (size_t i = 0; i < ALWAYS / PAGE; i++)
			always[i * WORDS]++;
		/* It walks to a place nearby, or travels to any. */
		place = next(&s) % 20 ? (place + places + next(&s) % 5 - 2) % places : next(&s) % places;
		for (size_t i = 0; i < PLACE + 32; i++) {
			/* half of the objects there, always the same ones, and single pages anywhere */
			const size_t at = i < PLACE ? place * PLACE + i : next(&s) % n;
			uint64_t object = at / OBJECT * 0x9e3779b97f4a7c15ull;
			double t;

			if (i < PLACE && object >> 63)
				continue;
			t = now();
			*(volatile uint64_t *)(world + at * WORDS);
			step_waited += now() - t;
			game_noise(at);
			bad += !right(world + at * WORDS, (1ull << 40) + at);
		}
		waited += step_waited;
		if (step_waited > longest)
			longest = step_waited;
		if (step % 20 == 0) {
			const long cached = number("/proc/meminfo", "SwapCached:", 0) / 1024;

			cache = cached > cache ? cached : cache;
		}
		if (now() - start < (step + 1) * STEP_S)
			nap((step + 1) * STEP_S - (now() - start));
	}
	CHECK(bad == 0);
	requests = disk_requests() - requests;
	kib = number("/sys/block/ubda/stat", NULL, 2) / 2 - kib;
	along = number("/proc/vmstat", "swap_ra ", 0) - along;
	used = number("/proc/vmstat", "swap_ra_hit ", 0) - used;
	faults = number("/proc/vmstat", "pgmajfault ", 0) - faults;
	printf("RESULT game: s=%.0f waited_ms=%.0f longest_step_ms=%.0f major_faults=%ld disk_reads=%ld read_mib=%ld read_along=%ld used=%ld swap_cached_max_mib=%ld zram_mib=%ld on_disk_mib=%ld\n",
	       now() - start, waited * 1000, longest * 1000, faults, requests, kib / 1024, along, used, cache, zram_bytes() >> 20, disk_pages() / 256);
	CHECK(requests < faults / 20);
	CHECK(along < 1000 || used * 2 > along);
	noise = WORDS / 2;
	CHECK(wrong(idle, 128 * MIB, 1) == 0);
	munmap(idle, 128 * MIB);
	munmap(always, ALWAYS);
	munmap(world, WORLD);
}

#define FILL (1024 * MIB)
#define FILLERS 4
#define FILL_STALL_MS 2000	/* 0.1 to 0.7 s, by how busy the host is */
#define DISK_STOPS_S 20

static struct {
	double longest, start, end;
	size_t bad;
} *filled;	/* shared with the program that fills: it may be killed */

static uint64_t *fill_at;
static size_t look_every = 1;

/* /dev/dm-0 is the disk; DM_SUSPEND_FLAG: it takes requests and answers none until it is called without. */
static void disk_control(unsigned long what, unsigned flags)
{
	static struct {
		struct dm_ioctl io;
		struct dm_target_spec spec;
		char params[32];
	} c;
	static int fd = -1;

	if (fd < 0)
		fd = open("/dev/mapper/control", O_RDWR);
	memset(&c, 0, sizeof(c));
	c.io.version[0] = DM_VERSION_MAJOR;
	c.io.data_size = sizeof(c);
	c.io.data_start = sizeof(c.io);
	c.io.flags = flags;
	strcpy(c.io.name, "disk");
	if (what == DM_TABLE_LOAD) {
		c.io.target_count = 1;
		c.spec.length = DISK / 512;
		strcpy(c.spec.target_type, "linear");
		strcpy(c.params, "/dev/ubda 0");
	}
	CHECK(ioctl(fd, what, &c) == 0);
}

static void *filler(void *arg)
{
	const size_t me = (uintptr_t)arg, n = FILL / PAGE / FILLERS;
	uint64_t *m = fill_at + me * n * WORDS;

	filled[me].start = now();
	for (size_t i = 0; i < n; i++) {
		const double t = now();

		*(volatile uint64_t *)(m + i * WORDS) = 1;
		filled[me].end = now();
		if (filled[me].end - t > filled[me].longest)
			filled[me].longest = filled[me].end - t;
		fill(m + i * WORDS, (me << 40) + i);
	}
	for (size_t i = 0; i < n; i += look_every)
		filled[me].bad += !right(m + i * WORDS, (me << 40) + i);
	return NULL;
}

static void fill_fast(int disk_stops)
{
	uint64_t *idle = program(64 * MIB, 1ull << 48);
	const long killed = number("/proc/vmstat", "oom_kill ", 0);
	double longest = 0, start = now(), took = 0, ended;
	size_t bad = 0;
	int status = -1;
	pid_t pid;

	look_every = disk_stops ? 16 : 1;
	filled = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(filled != MAP_FAILED);
	pid = fork();
	if (!pid) {
		pthread_t t[FILLERS];

		munmap(idle, 64 * MIB);
		fill_at = mmap(NULL, FILL, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		for (uintptr_t i = 0; i < FILLERS; i++)
			if (pthread_create(&t[i], NULL, filler, (void *)i))
				_exit(2);
		for (int i = 0; i < FILLERS; i++)
			pthread_join(t[i], NULL);
		_exit(0);
	}
	CHECK(pid > 0);
	if (disk_stops) {
		while (now() - start < 60 && disk_pages() < 64 * 256)
			nap(0.1);
		disk_control(DM_DEV_SUSPEND, DM_SUSPEND_FLAG | DM_NOFLUSH_FLAG | DM_SKIP_LOCKFS_FLAG);
		nap(DISK_STOPS_S);
		disk_control(DM_DEV_SUSPEND, 0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	ended = now() - start;
	for (int i = 0; i < FILLERS; i++) {
		bad += filled[i].bad;
		longest = filled[i].longest > longest ? filled[i].longest : longest;
		took = filled[i].end - start > took ? filled[i].end - start : took;
	}
	printf("RESULT fill%s: s=%.1f looked_s=%.1f longest_stall_ms=%.0f wrong=%zu killed=%ld swapped_out_mib=%ld\n", disk_stops ? ", the disk stops" : "", took, ended - took, longest * 1000, bad,
	       number("/proc/vmstat", "oom_kill ", 0) - killed, number("/proc/vmstat", "pswpout ", 0) / 256);
	CHECK(status == 0);
	CHECK(number("/proc/vmstat", "oom_kill ", 0) == killed);
	CHECK(bad == 0);
	CHECK(longest * 1000 < FILL_STALL_MS + disk_stops * DISK_STOPS_S * 1000);
	CHECK(wrong(idle, 64 * MIB, 1ull << 48) == 0);
	munmap(idle, 64 * MIB);
	munmap(filled, PAGE);
}

static atomic_int stop, away;	/* away: the disk goes, and there is no room for the hog without it */
#define WORKERS 4
#define OWN (32 * MIB)

static void *worker(void *arg)
{
	const uint64_t me = (uint64_t)(uintptr_t)arg + 1, pages = OWN / PAGE;
	uint32_t *gen = calloc(pages, sizeof(*gen));
	uint64_t *m = program(OWN, me << 40), s = me, bad = 0, ops = 0;

	while (!stop) {
		uint64_t i = next(&s) % pages;
		uint64_t n = 1 + next(&s) % 32;

		if (i + n > pages)
			n = pages - i;
		switch (next(&s) % 4) {
		case 0:
		case 1:
			madvise(m + i * WORDS, n * PAGE, MADV_PAGEOUT);
			break;
		case 2:
			bad += !right(m + i * WORDS, (me << 40) + i + ((uint64_t)gen[i] << 20));
			break;
		case 3:
			bad += !right(m + i * WORDS, (me << 40) + i + ((uint64_t)gen[i] << 20));
			gen[i] = (gen[i] + 1) % (1 << 18);
			fill(m + i * WORDS, (me << 40) + i + ((uint64_t)gen[i] << 20));
			break;
		}
		if (++ops % 16 == 0)
			nap(0.001);
	}
	for (uint64_t i = 0; i < pages; i++)
		bad += !right(m + i * WORDS, (me << 40) + i + ((uint64_t)gen[i] << 20));
	if (bad)
		printf("FAIL worker %lu: %lu pages wrong\n", (unsigned long)me, (unsigned long)bad);
	munmap(m, OWN);
	free(gen);
	return (void *)(uintptr_t)ops;
}

/* Keeps memory short: with it the programs want more than there is. */
static void *hog(void *arg)
{
	(void)arg;
	while (!stop) {
		const size_t size = (number("/proc/meminfo", "MemTotal:", 0) * 1024 - 48 * MIB) & -PAGE;
		uint64_t *m;

		if (away) {
			away = 2;
			nap(0.1);
			continue;
		}
		m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		for (size_t i = 0; !stop && !away; i = (i + 1) % (size / PAGE)) {
			if (m[i * WORDS])
				m[i * WORDS]++;
			else
				fill(m + i * WORDS, i + 1);
			if (i % 4096 == 0)
				nap(0.005);
		}
		munmap(m, size);
	}
	return NULL;
}

static void race(void)
{
	pthread_t t[WORKERS], h;
	unsigned long ops = 0;
	void *r;

	for (uintptr_t i = 0; i < WORKERS; i++)
		CHECK(pthread_create(&t[i], NULL, worker, (void *)i) == 0);
	CHECK(pthread_create(&h, NULL, hog, NULL) == 0);
	for (int i = 0; i < 3; i++) {
		const long written = disk_writes(), reads = disk_reads();
		const double start = now();

		/* Until 64 MiB more went out and 16 came back: on a slow machine memory gets short late. */
		do {
			nap(1);
			printf("race %d: s=%.0f free_mib=%ld swapped_out_mib=%ld zram_mib=%ld on_disk_mib=%ld written_mib=%ld read_mib=%ld\n", i, now() - start,
			       number("/proc/meminfo", "MemFree:", 0) / 1024, number("/proc/vmstat", "pswpout", 0) / 256, zram_bytes() >> 20, disk_pages() / 256,
			       disk_writes() / 256, disk_reads() / 256);
		} while (now() - start < 150 && (disk_writes() - written < 64 * 256 || disk_reads() - reads < 16 * 256));
		CHECK(disk_writes() - written >= 64 * 256);
		CHECK(disk_reads() - reads >= 16 * 256);
		away = 1;
		while (away == 1)
			nap(0.01);
		printf("RESULT race: the disk goes with %ld MiB on it\n", disk_pages() / 256);
		CHECK(disk_pages() > 0);
		if (swapoff("/dev/ubda") == 0) {
			CHECK(disk_pages() == 0);
			swap_on("/dev/ubda", DISK, -1);
		} else {
			CHECK(errno == ENOMEM);		/* no room for it: the disk stays */
			printf("RESULT race: swapoff had no memory\n");
		}
		away = 0;
	}
	stop = 1;
	for (int i = 0; i < WORKERS; i++) {
		pthread_join(t[i], &r);
		ops += (uintptr_t)r;
	}
	pthread_join(h, NULL);
	printf("RESULT race: ops=%lu\n", ops);
}

int main(int argc, char **argv)
{
	const char *name = "cold";
	unsigned long zram = ZRAM;
	char size[32];

	setvbuf(stdout, NULL, _IOLBF, 0);
	CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0 && mount("dev", "/dev", "devtmpfs", 0, NULL) == 0 && mount("sys", "/sys", "sysfs", 0, NULL) == 0);
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "race") || !strcmp(argv[i], "full") || !strcmp(argv[i], "game") || !strcmp(argv[i], "fill"))
			name = argv[i];
	if (!strcmp(name, "full"))
		zram = FULL_ZRAM;
	if (!strcmp(name, "fill")) {
		CHECK(mlockall(MCL_CURRENT) == 0);	/* it starts the disk again */
		disk_control(DM_DEV_CREATE, 0);
		disk_control(DM_TABLE_LOAD, 0);
		disk_control(DM_DEV_SUSPEND, 0);
	}
	swap_on(strcmp(name, "fill") ? "/dev/ubda" : "/dev/dm-0", DISK, -1);
	put("/sys/block/zram0/comp_algorithm", "zstd");
	snprintf(size, sizeof(size), "%lu", zram);
	put("/sys/block/zram0/disksize", size);
	/* mkswap takes the device's own size */
	swap_on("/dev/zram0", number("/sys/block/zram0/size", NULL, 0) * 512ul, 100);

	if (!strcmp(name, "race"))
		race();
	else if (!strcmp(name, "full"))
		full();
	else if (!strcmp(name, "game"))
		game();
	else if (!strcmp(name, "fill")) {
		fill_fast(0);
		fill_fast(1);
	} else
		cold();

	/* Nothing is left behind on the disk, and both devices can go. */
	CHECK(swapoff("/dev/zram0") == 0);
	nap(0.5);
	/* but the swap header, which mkswap wrote and nobody reads again */
	CHECK(disk_pages() <= 1);
	if (!strcmp(name, "race"))
		CHECK(disk_used_kib() < 1024);
	put("/sys/block/zram0/reset", "1");
	CHECK(!strcmp(name, "cold") || swapoff(strcmp(name, "fill") ? "/dev/ubda" : "/dev/dm-0") == 0);
	printf("DONE %s %d\n", name, fails);
	reboot(RB_POWER_OFF);
	return 0;
}
