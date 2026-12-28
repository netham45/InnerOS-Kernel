/* swap_integrity.c: anonymous memory must come back from swap (zswap in front of a block device) exactly as it was written.
 *
 * Why: Borderlands 4 runs at a 3.9 GiB guest with 5 GB of its memory in swap (guest-procmem: rss 2.3 GB, swap 5.2 GB).  In three boots a thread of the game took a first SIGSEGV
 * on a read at 0xffffffffffffffe8 (a field at -0x18 of a NULL pointer) and 12 ms later fetched an instruction at 0 (a call through a NULL function pointer), then did so 43 million
 * times.  The signal path is exact (fixtures/sigfault_wine.c); a pointer or a vtable that reads as ZERO where the game stored a pointer is what a lost write to swap, a stale
 * swap-in or a dropped dirty bit looks like.  This is that test: each half of every page of a region several times the RAM carries a generation number and a pattern that is
 * half random bytes (so zswap and zram really compress) and half zeros with a checksum word last; the two halves belong to two threads, which fault the page in at the same time and write it while
 * the other one has it reclaimed; they re-verify theirs at random, rewrite them (a new generation, the page is now dirty),
 * and, a part of the time, write a page and ask for its reclaim at once (MADV_PAGEOUT: the dirty bit must reach the page before it is swapped out), while the memory pressure of
 * the region itself keeps kswapd and direct reclaim busy.  A mismatch is classified: all zero (a zero page where data was), an OLDER generation (a stale swap-in / lost write),
 * or other (corruption), with the first differing word.
 *
 * usage: swap_integrity run <seconds> <threads> <anon MiB> <swap dev[,swap dev], e.g. /dev/vdd> <zswap 0|1> [pageout_pct=12]     prints JSON lines, one `result`; exit 0 = no mismatch
 *        swap_integrity game <seconds> 1 <anon MiB> <swap dev[,swap dev]> <zswap 0|1> [busy]     what one thread of a game waits for its swapped memory: see game()
 *        swap_integrity fill <seconds> <threads> <anon MiB> <swap dev[,swap dev]> <zswap 0|1>     a program fills more than memory as fast as it can, again and again: see fill_rounds()
 *        an even number of threads; the first device is used first.  /dev/zram0,/dev/vdd is Bazzite's swap: a zram as big as the region, whose cold pages go on to the disk behind it
 * build: gcc -std=gnu11 -O2 -static -pthread -fno-pie -no-pie -o swap_integrity swap_integrity.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PAGE 4096UL
#define HALF (PAGE / 2)
#define WORDS (HALF / 8)

static volatile int g_stop;
static uint8_t *g_base;
static uint64_t g_pages_per_pair;
static int g_pageout_pct = 12;

struct thr {
	pthread_t th;
	int id;
	uint32_t *gen;				/* the generation of each half this thread owns */
	uint64_t ops, writes, pageouts, verified, bad, zero, stale, other;
	char first[4][200];
	int nfirst;
};

static void fill(uint8_t *half, uint64_t idx, uint32_t gen)
{
	uint64_t s = (((idx + 1) * 0x9e3779b97f4a7c15ull) ^ (((uint64_t)gen << 32) | 0x1234567ull)) | 1ull;
	uint64_t *w = (uint64_t *)half;
	unsigned i;

	for (i = 0; i < WORDS / 2; i++) {
		s ^= s << 13; s ^= s >> 7; s ^= s << 17;
		w[i] = s;
	}
	for (; i < WORDS - 1; i++)
		w[i] = 0;
	w[i] = ((uint64_t)gen << 32) ^ idx ^ 0xfeedfacecafebeefull;
}

static int is_zero(const uint8_t *p)
{
	const uint64_t *w = (const uint64_t *)p;
	unsigned i;

	for (i = 0; i < WORDS; i++)
		if (w[i])
			return 0;
	return 1;
}

static void check_half(struct thr *t, uint64_t idx, uint8_t *half, uint32_t gen)
{
	uint8_t want[HALF];
	uint32_t g;
	int cls = 3;
	uint64_t i;

	fill(want, idx, gen);
	t->verified++;
	if (!memcmp(half, want, HALF))
		return;
	t->bad++;
	if (is_zero(half)) {
		t->zero++;
		cls = 0;
	} else {
		for (g = gen > 16 ? gen - 16 : 0; g < gen; g++) {
			fill(want, idx, g);
			if (!memcmp(half, want, HALF)) {
				t->stale++;
				cls = 1;
				break;
			}
		}
		if (cls == 3) {
			t->other++;
			cls = 2;
		}
		fill(want, idx, gen);
	}
	for (i = 0; i < WORDS; i++)
		if (((uint64_t *)half)[i] != ((uint64_t *)want)[i])
			break;
	if (t->nfirst < 4)
		snprintf(t->first[t->nfirst++], sizeof(t->first[0]), "page %llu half %d gen %u: %s, first bad word %llu got %#llx want %#llx", (unsigned long long)idx / 2, (int)(idx & 1), gen,
			 cls == 0 ? "ZERO" : cls == 1 ? "STALE (older generation)" : "CORRUPT", (unsigned long long)i, i < WORDS ? (unsigned long long)((uint64_t *)half)[i] : 0ull,
			 i < WORDS ? (unsigned long long)((uint64_t *)want)[i] : 0ull);
	/* repair so one lost half is not counted again and again */
	fill(half, idx, gen);
}

static uint64_t rnd(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x << 13; x ^= x >> 7; x ^= x << 17;
	return *s = x;
}

static void *worker(void *arg)
{
	struct thr *t = arg;
	uint64_t first = (uint64_t)(t->id / 2) * g_pages_per_pair, seed = 0x2545f4914f6cdd1dull * (uint64_t)(t->id + 1);
	uint8_t *base = g_base + first * PAGE + (t->id & 1) * HALF;
	uint64_t p, r;

	first = first * 2 + (t->id & 1);				/* from here on in halves */
	t->gen = calloc(g_pages_per_pair, sizeof(uint32_t));
	for (p = 0; p < g_pages_per_pair && !g_stop; p++) {		/* the first fill: touching all of it is what pushes the early pages out to swap */
		t->gen[p] = 1;
		fill(base + p * PAGE, first + 2 * p, 1);
	}
	while (!g_stop) {
		uint8_t *half;

		r = rnd(&seed);
		p = r % g_pages_per_pair;
		half = base + p * PAGE;
		check_half(t, first + 2 * p, half, t->gen[p]);
		t->ops++;
		if ((r >> 40) % 100 < 50) {
			t->gen[p]++;
			fill(half, first + 2 * p, t->gen[p]);
			t->writes++;
			if ((int)((r >> 48) % 100) < g_pageout_pct) {
				madvise(half - (t->id & 1) * HALF, PAGE, MADV_PAGEOUT);	/* reclaim right behind the store: the dirty bit must have reached the page */
				t->pageouts++;
				if (!(r & 3))
					check_half(t, first + 2 * p, half, t->gen[p]);	/* and straight back in */
			}
		}
	}
	return NULL;
}

static int write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, text, strlen(text));
	close(fd);
	return n < 0 ? -errno : 0;
}

static const char *dev_node(const char *dev, char *out, size_t n)
{
	const char *name = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;
	char path[96], text[32];
	unsigned maj, min;
	FILE *f;

	if (access(dev, F_OK) == 0)
		return dev;
	snprintf(path, sizeof(path), "/sys/block/%s/dev", name);
	f = fopen(path, "r");
	if (f == NULL || fgets(text, sizeof(text), f) == NULL || sscanf(text, "%u:%u", &maj, &min) != 2) {
		if (f != NULL)
			fclose(f);
		return dev;
	}
	fclose(f);
	snprintf(out, n, "/mnt/%s", name);
	unlink(out);
	return mknod(out, S_IFBLK | 0600, makedev(maj, min)) == 0 ? out : dev;
}

static int mkswap_dev(const char *dev, uint64_t pages)
{
	unsigned char *page = calloc(1, PAGE);
	int fd = open(dev, O_WRONLY);
	uint32_t *hdr;

	if (fd < 0 || page == NULL)
		return -errno;
	hdr = (uint32_t *)(page + 1024);
	hdr[0] = 1;
	hdr[1] = (uint32_t)(pages - 1);
	hdr[2] = 0;
	memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
	if (pwrite(fd, page, PAGE, 0) != (ssize_t)PAGE) {
		close(fd);
		return -errno;
	}
	close(fd);
	free(page);
	return 0;
}

static uint64_t swap_dev_pages(const char *name)
{
	char path[128], text[32] = { 0 };
	int fd;

	snprintf(path, sizeof(path), "/sys/block/%s/size", name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	if (read(fd, text, sizeof(text) - 1) < 0)
		text[0] = 0;
	close(fd);
	return strtoull(text, NULL, 10) / 8;
}

static int add_swap(const char *arg, uint64_t mib)
{
	const char *name = strrchr(arg, '/') ? strrchr(arg, '/') + 1 : arg, *dev;
	char node[96], path[128], text[32];
	uint64_t pages;
	int rc;

	if (!strncmp(name, "zram", 4) && !swap_dev_pages(name)) {
		snprintf(path, sizeof(path), "/sys/block/%s/disksize", name);
		snprintf(text, sizeof(text), "%lluM", (unsigned long long)mib);
		if ((rc = write_file(path, text)) != 0)
			return rc;
	}
	dev = dev_node(arg, node, sizeof(node));
	pages = swap_dev_pages(name);
	printf("{\"fixture\":\"swap_integrity\",\"event\":\"setup\",\"dev\":\"%s\",\"swap_pages\":%llu}\n", dev, (unsigned long long)pages);
	syscall(SYS_swapoff, dev);				/* the guest's init may have it on already; an earlier run's pages are gone with its process */
	if (pages < 1024)
		return -ENODEV;
	if ((rc = mkswap_dev(dev, pages)) != 0)
		return rc;
	return syscall(SYS_swapon, dev, 0) == 0 ? 0 : -errno;
}

/* The pages zram has read from the disk behind it (nth 1) and written to it (nth 2). */
static uint64_t zram_disk(int nth)
{
	unsigned long long v[3] = { 0 };
	FILE *f = fopen("/sys/block/zram0/bd_stat", "r");

	if (!f)
		return 0;
	if (fscanf(f, "%llu %llu %llu", v, v + 1, v + 2) != 3)
		v[nth] = 0;
	fclose(f);
	return v[nth];
}

static uint64_t vm(const char *key)
{
	char line[256];
	FILE *f = fopen("/proc/vmstat", "r");
	uint64_t v = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		char name[64];
		unsigned long long x;

		if (sscanf(line, "%63s %llu", name, &x) == 2 && !strcmp(name, key))
			v = x;
	}
	fclose(f);
	return v;
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* One page in eight does not compress, the others to about an eighth. */
static void game_fill(uint64_t *w, uint64_t page)
{
	uint64_t s = (page + 1) * 0x9e3779b97f4a7c15ull;
	unsigned i, noise = page % 8 ? PAGE / 64 : PAGE / 8;

	for (i = 0; i < noise; i++)
		w[i] = rnd(&s);
	for (; i < PAGE / 8; i++)
		w[i] = page;
}

/*
 * What Borderlands 4 did on the console (as `game` in tests/zram_writeback_uml/init.c): a world larger than memory, in places of 1 MiB.  Twenty times a second the game thread goes to a place
 * nearby, or travels to any, and uses half of the objects of 32 KiB there, always the same ones, and 32 single pages anywhere; a quarter of the objects it writes.  Timed is its first
 * access to each page: nearly all of it is the wait for swap.  Two rounds over all places come first, then `secs` seconds count.
 */
#define PLACE 256
#define OBJECT 8

/* What a game computes on meanwhile, in memory it uses all the time: the game thread between two pages of its world, and four threads beside it.  No cache keeps the kernel's code and data for the
 * next fault then. */
#define BUSY_BYTES (16u << 20)
#define BUSY_READS 1500
static uint64_t *busy_memory(void)
{
	uint64_t *m = mmap(NULL, BUSY_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

	return m == MAP_FAILED ? NULL : m;
}

static uint64_t busy_work(uint64_t *m, uint64_t *s, unsigned reads)
{
	uint64_t sum = 0;

	while (reads--) {
		uint64_t *w = m + rnd(s) % (BUSY_BYTES / 8);

		sum += *w;
		*w = sum;
	}
	return sum;
}

static void *busy_thread(void *arg)
{
	uint64_t s = (uintptr_t)arg + 2, *m = busy_memory();

	while (m && !g_stop)
		busy_work(m, &s, 1 << 16);
	return NULL;
}

static int game(int secs, uint64_t mib, int busy)
{
	const uint64_t n = mib * 1024 * 1024 / PAGE, places = n / PLACE;
	uint64_t s = 1, place = 0, i, step, steps = 0, faults, major, bad = 0, touched = 0, back = 0, along = 0, used = 0;
	uint64_t *world = mmap(NULL, n * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0), *hot = busy ? busy_memory() : NULL;
	pthread_t beside[4];
	double start = 0, waited = 0, longest = 0, start_run, run, seconds;
	struct rusage a = { 0 }, b;

	if (world == MAP_FAILED || (busy && !hot))
		return 2;
	for (i = 0; busy && i < 4; i++)
		if (pthread_create(&beside[i], NULL, busy_thread, (void *)(uintptr_t)i))
			return 2;
	madvise(world, n * PAGE, MADV_NOHUGEPAGE);
	for (i = 0; i < n; i++)
		game_fill(world + i * (PAGE / 8), i);
	for (step = 0; !start || now() - start < secs; step++) {
		double step_waited = 0, left;

		if (!start && step == 2 * places) {
			start = now();
			waited = longest = touched = 0;
			back = vm("pswpin");
			along = vm("swap_ra");
			used = vm("swap_ra_hit");
			getrusage(RUSAGE_THREAD, &a);
			steps = step;
		}
		if (!start)
			place = step % places;
		else
			place = rnd(&s) % 20 ? (place + places + rnd(&s) % 5 - 2) % places : rnd(&s) % places;
		for (i = 0; i < PLACE + 32; i++) {
			const uint64_t at = i < PLACE ? place * PLACE + i : rnd(&s) % n;
			const uint64_t object = at / OBJECT * 0x9e3779b97f4a7c15ull;
			volatile uint64_t *w = world + at * (PAGE / 8);
			uint64_t last;
			double t;

			if (i < PLACE && object >> 63)
				continue;
			if (start && busy)
				busy_work(hot, &s, BUSY_READS);
			t = now();
			if (i < PLACE && (object >> 61 & 3) == 0)
				w[PAGE / 8 - 1] = at;
			last = w[PAGE / 8 - 1];
			step_waited += now() - t;
			touched++;
			if (at % 8 && last != at)
				bad++;
		}
		waited += step_waited;
		if (step_waited > longest)
			longest = step_waited;
		left = start + (step + 1 - steps) * 0.05 - now();
		if (start && left > 0)
			usleep(left * 1e6);
	}
	getrusage(RUSAGE_THREAD, &b);
	seconds = now() - start;
	back = vm("pswpin") - back;
	along = vm("swap_ra") - along;
	used = vm("swap_ra_hit") - used;
	g_stop = 1;
	for (i = 0; busy && i < 4; i++)
		pthread_join(beside[i], NULL);
	/* Then all of it in order, as a level is loaded: a word of each page. */
	start_run = now();
	for (i = 0; i < n; i++)
		bad += i % 8 && world[i * (PAGE / 8) + PAGE / 8 - 1] != i;
	run = now() - start_run;
	faults = b.ru_minflt - a.ru_minflt + b.ru_majflt - a.ru_majflt;
	major = b.ru_majflt - a.ru_majflt;
	printf("{\"fixture\":\"swap_integrity\",\"event\":\"game\",\"ok\":%s,\"mib\":%llu,\"seconds\":%.1f,\"bad\":%llu,\"waited_ms\":%.0f,\"longest_step_ms\":%.1f,\"touched\":%llu,"
	       "\"faults\":%llu,\"major\":%llu,\"faults_per_s\":%.0f,\"us_per_fault\":%.1f,\"pages_back\":%llu,\"read_along\":%llu,\"used\":%llu,\"in_order_us_per_page\":%.2f}\n",
	       bad ? "false" : "true", (unsigned long long)mib, seconds, (unsigned long long)bad, waited * 1e3, longest * 1e3, (unsigned long long)touched, (unsigned long long)faults,
	       (unsigned long long)major, faults / seconds, waited * 1e6 / (faults ? faults : 1), (unsigned long long)back, (unsigned long long)along,
	       (unsigned long long)used, run * 1e6 / n);
	return bad ? 1 : 0;
}

/*
 * A program whose threads fill more than memory as fast as they can, then look at all of it, and the next one: swap has room for each, so Linux may kill none and no page may take long.
 */
struct filler {
	pthread_t th;
	uint64_t *mem, first, n, bad;
	double longest;
};

static void *filler(void *arg)
{
	struct filler *f = arg;
	uint64_t i;

	for (i = 0; i < f->n; i++) {
		volatile uint64_t *w = f->mem + i * (PAGE / 8);
		double t = now();

		*w = 1;
		t = now() - t;
		if (t > f->longest)
			f->longest = t;
		game_fill(f->mem + i * (PAGE / 8), f->first + i);
	}
	for (i = 0; i < f->n; i++)
		f->bad += (f->first + i) % 8 && f->mem[i * (PAGE / 8) + PAGE / 8 - 1] != f->first + i;
	return NULL;
}

static int fill_rounds(int secs, int nt, uint64_t mib)
{
	const uint64_t n = mib * 1024 * 1024 / PAGE / nt;
	struct filler *f = mmap(NULL, nt * sizeof(*f), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	const double start = now();
	double longest = 0;
	uint64_t bad = 0;
	int rounds = 0, killed = 0, i, status;

	if (f == MAP_FAILED)
		return 2;
	for (; now() - start < secs; rounds++) {
		pid_t pid;

		memset(f, 0, nt * sizeof(*f));
		pid = fork();
		if (pid < 0)
			return 2;
		if (!pid) {
			uint64_t *mem = mmap(NULL, n * nt * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

			if (mem == MAP_FAILED)
				_exit(2);
			madvise(mem, n * nt * PAGE, MADV_NOHUGEPAGE);
			for (i = 0; i < nt; i++) {
				f[i].mem = mem + i * n * (PAGE / 8);
				f[i].first = i * n;
				f[i].n = n;
				if (pthread_create(&f[i].th, NULL, filler, &f[i]))
					_exit(2);
			}
			for (i = 0; i < nt; i++)
				pthread_join(f[i].th, NULL);
			_exit(0);
		}
		if (waitpid(pid, &status, 0) != pid || (WIFEXITED(status) && WEXITSTATUS(status)))
			return 2;
		killed += WIFSIGNALED(status);
		for (i = 0; i < nt; i++) {
			bad += f[i].bad;
			longest = f[i].longest > longest ? f[i].longest : longest;
		}
	}
	printf("{\"fixture\":\"swap_integrity\",\"event\":\"fill\",\"ok\":%s,\"mib\":%llu,\"threads\":%d,\"rounds\":%d,\"seconds\":%.1f,\"killed\":%d,\"bad\":%llu,\"longest_page_ms\":%.1f}\n",
	       killed || bad ? "false" : "true", (unsigned long long)mib, nt, rounds, now() - start, killed, (unsigned long long)bad, longest * 1e3);
	return killed || bad ? 1 : 0;
}

int main(int argc, char **argv)
{
	int secs, nt, i, zswap;
	uint64_t mib, d0[6], d1[6], from_disk, to_disk, bad = 0, ops = 0, zero = 0, stale = 0, other = 0, verified = 0, writes = 0, pageouts = 0;
	const char *keys[6] = { "pswpin", "pswpout", "zswpin", "zswpout", "pgmajfault", "allocstall_normal" };
	struct thr *th;
	char *dev;
	int rc;

	nt = argc > 3 ? atoi(argv[3]) : 0;
	if (argc < 7 || (strcmp(argv[1], "game") && (strcmp(argv[1], "fill") || nt < 1) && (strcmp(argv[1], "run") || nt < 2 || nt % 2))) {
		fprintf(stderr, "usage: swap_integrity run <seconds> <threads, even> <anon MiB> <swap dev[,swap dev]> <zswap 0|1> [pageout_pct]\n");
		return 2;
	}
	secs = atoi(argv[2]);
	mib = strtoull(argv[4], NULL, 10);
	zswap = atoi(argv[6]);
	if (argc > 7)
		g_pageout_pct = atoi(argv[7]);
	write_file("/sys/module/zswap/parameters/enabled", zswap ? "Y" : "N");
	/* "-": no swap, only the verifier's own logic (a native sanity run) */
	for (dev = strcmp(argv[5], "-") ? strtok(argv[5], ",") : NULL; dev; dev = strtok(NULL, ",")) {
		if ((rc = add_swap(dev, mib)) != 0) {
			printf("{\"fixture\":\"swap_integrity\",\"event\":\"result\",\"ok\":false,\"why\":\"%s as swap: errno %d\"}\n", dev, -rc);
			return 2;
		}
	}
	if (!strcmp(argv[1], "game"))
		return game(secs, mib, argc > 7 && !strcmp(argv[7], "busy"));
	if (!strcmp(argv[1], "fill"))
		return fill_rounds(secs, nt, mib);
	g_pages_per_pair = mib * 1024 * 1024 / PAGE / (nt / 2);
	g_base = mmap(NULL, (size_t)g_pages_per_pair * (nt / 2) * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (g_base == MAP_FAILED) {
		printf("{\"fixture\":\"swap_integrity\",\"event\":\"result\",\"ok\":false,\"why\":\"mmap failed\"}\n");
		return 2;
	}
	madvise(g_base, (size_t)g_pages_per_pair * (nt / 2) * PAGE, MADV_NOHUGEPAGE);
	for (i = 0; i < 6; i++)
		d0[i] = vm(keys[i]);
	from_disk = zram_disk(1);
	to_disk = zram_disk(2);
	th = calloc(nt, sizeof(*th));
	for (i = 0; i < nt; i++) {
		th[i].id = i;
		pthread_create(&th[i].th, NULL, worker, &th[i]);
	}
	sleep(secs);
	g_stop = 1;
	for (i = 0; i < nt; i++) {
		int k;

		pthread_join(th[i].th, NULL);
		bad += th[i].bad; ops += th[i].ops; zero += th[i].zero; stale += th[i].stale; other += th[i].other; verified += th[i].verified;
		writes += th[i].writes; pageouts += th[i].pageouts;
		for (k = 0; k < th[i].nfirst; k++)
			printf("{\"fixture\":\"swap_integrity\",\"event\":\"mismatch\",\"thread\":%d,\"what\":\"%s\"}\n", i, th[i].first[k]);
	}
	for (i = 0; i < 6; i++)
		d1[i] = vm(keys[i]) - d0[i];
	printf("{\"fixture\":\"swap_integrity\",\"event\":\"result\",\"ok\":%s,\"threads\":%d,\"mib\":%llu,\"zswap\":%d,\"ops\":%llu,\"verified\":%llu,\"writes\":%llu,\"pageouts\":%llu,"
	       "\"bad\":%llu,\"zero\":%llu,\"stale\":%llu,\"other\":%llu,\"pswpin\":%llu,\"pswpout\":%llu,\"zswpin\":%llu,\"zswpout\":%llu,\"majflt\":%llu,\"allocstall\":%llu,"
	       "\"zram_from_disk\":%llu,\"zram_to_disk\":%llu}\n",
	       bad == 0 ? "true" : "false", nt, (unsigned long long)mib, zswap, (unsigned long long)ops, (unsigned long long)verified, (unsigned long long)writes, (unsigned long long)pageouts,
	       (unsigned long long)bad, (unsigned long long)zero, (unsigned long long)stale, (unsigned long long)other, (unsigned long long)d1[0], (unsigned long long)d1[1],
	       (unsigned long long)d1[2], (unsigned long long)d1[3], (unsigned long long)d1[4], (unsigned long long)d1[5],
	       (unsigned long long)(zram_disk(1) - from_disk), (unsigned long long)(zram_disk(2) - to_disk));
	return bad == 0 ? 0 : 1;
}
