/* swap_integrity.c: anonymous memory must come back from swap (zswap in front of a block device) exactly as it was written.
 *
 * Why: Borderlands 4 runs at a 3.9 GiB guest with 5 GB of its memory in swap (guest-procmem: rss 2.3 GB, swap 5.2 GB).  In three boots a thread of the game took a first SIGSEGV
 * on a read at 0xffffffffffffffe8 (a field at -0x18 of a NULL pointer) and 12 ms later fetched an instruction at 0 (a call through a NULL function pointer), then did so 43 million
 * times.  The signal path is exact (fixtures/sigfault_wine.c); a pointer or a vtable that reads as ZERO where the game stored a pointer is what a lost write to swap, a stale
 * swap-in or a dropped dirty bit looks like.  This is that test: every page of a region several times the RAM carries a generation number and a full-page pattern that is
 * half random bytes (so zswap really compresses) and half zeros with a checksum word last; threads re-verify pages they own at random, rewrite them (a new generation, the page is now dirty),
 * and, a part of the time, write a page and ask for its reclaim at once (MADV_PAGEOUT: the dirty bit must reach the page before it is swapped out), while the memory pressure of
 * the region itself keeps kswapd and direct reclaim busy.  A mismatch is classified: all-zero page (a zero page where data was), an OLDER generation (a stale swap-in / lost write),
 * or other (corruption), with the first differing word.
 *
 * usage: swap_integrity run <seconds> <threads> <anon MiB> <swap dev, e.g. /dev/vdd> <zswap 0|1> [pageout_pct=12]     prints JSON lines, one `result`; exit 0 = no mismatch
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
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PAGE 4096UL

static volatile int g_stop;
static uint8_t *g_base;
static uint64_t g_pages_per_thread;
static int g_pageout_pct = 12;

struct thr {
	pthread_t th;
	int id;
	uint32_t *gen;				/* the generation of each page this thread owns */
	uint64_t ops, writes, pageouts, verified, bad, zero, stale, other;
	char first[4][200];
	int nfirst;
};

static void fill(uint8_t *page, uint64_t idx, uint32_t gen)
{
	uint64_t s = (((idx + 1) * 0x9e3779b97f4a7c15ull) ^ (((uint64_t)gen << 32) | 0x1234567ull)) | 1ull;
	uint64_t *w = (uint64_t *)page;
	int i;

	for (i = 0; i < 256; i++) {
		s ^= s << 13; s ^= s >> 7; s ^= s << 17;
		w[i] = s;
	}
	for (i = 256; i < 511; i++)
		w[i] = 0;
	w[511] = ((uint64_t)gen << 32) ^ idx ^ 0xfeedfacecafebeefull;
}

static int is_zero(const uint8_t *p)
{
	const uint64_t *w = (const uint64_t *)p;
	int i;

	for (i = 0; i < 512; i++)
		if (w[i])
			return 0;
	return 1;
}

static void check_page(struct thr *t, uint64_t idx, uint8_t *page, uint32_t gen)
{
	uint8_t want[PAGE];
	uint32_t g;
	int cls = 3;
	uint64_t i;

	fill(want, idx, gen);
	t->verified++;
	if (!memcmp(page, want, PAGE))
		return;
	t->bad++;
	if (is_zero(page)) {
		t->zero++;
		cls = 0;
	} else {
		for (g = gen > 16 ? gen - 16 : 0; g < gen; g++) {
			fill(want, idx, g);
			if (!memcmp(page, want, PAGE)) {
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
	for (i = 0; i < 512; i++)
		if (((uint64_t *)page)[i] != ((uint64_t *)want)[i])
			break;
	if (t->nfirst < 4)
		snprintf(t->first[t->nfirst++], sizeof(t->first[0]), "page %llu gen %u: %s, first bad word %llu got %#llx want %#llx", (unsigned long long)idx, gen,
			 cls == 0 ? "ZERO PAGE" : cls == 1 ? "STALE (older generation)" : "CORRUPT", (unsigned long long)i, i < 512 ? (unsigned long long)((uint64_t *)page)[i] : 0ull,
			 i < 512 ? (unsigned long long)((uint64_t *)want)[i] : 0ull);
	/* repair so one lost page is not counted again and again */
	fill(page, idx, gen);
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
	uint64_t first = (uint64_t)t->id * g_pages_per_thread, seed = 0x2545f4914f6cdd1dull * (uint64_t)(t->id + 1);
	uint64_t p, r;

	t->gen = calloc(g_pages_per_thread, sizeof(uint32_t));
	for (p = 0; p < g_pages_per_thread && !g_stop; p++) {		/* the first fill: touching all of it is what pushes the early pages out to swap */
		t->gen[p] = 1;
		fill(g_base + (first + p) * PAGE, first + p, 1);
	}
	while (!g_stop) {
		uint8_t *page;

		r = rnd(&seed);
		p = r % g_pages_per_thread;
		page = g_base + (first + p) * PAGE;
		check_page(t, first + p, page, t->gen[p]);
		t->ops++;
		if ((r >> 40) % 100 < 50) {
			t->gen[p]++;
			fill(page, first + p, t->gen[p]);
			t->writes++;
			if ((int)((r >> 48) % 100) < g_pageout_pct) {
				madvise(page, PAGE, MADV_PAGEOUT);	/* reclaim right behind the store: the dirty bit must have reached the page */
				t->pageouts++;
				if (!(r & 3))
					check_page(t, first + p, page, t->gen[p]);	/* and straight back in */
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

int main(int argc, char **argv)
{
	int secs, nt, i, zswap;
	uint64_t mib, pages, swap_pages = 0, d0[6], d1[6], bad = 0, ops = 0, zero = 0, stale = 0, other = 0, verified = 0, writes = 0, pageouts = 0;
	const char *keys[6] = { "pswpin", "pswpout", "zswpin", "zswpout", "pgmajfault", "allocstall_normal" };
	struct thr *th;
	char node[96], path[128];
	const char *dev;
	int fd, rc;

	if (argc < 7 || strcmp(argv[1], "run")) {
		fprintf(stderr, "usage: swap_integrity run <seconds> <threads> <anon MiB> <swap dev> <zswap 0|1> [pageout_pct]\n");
		return 2;
	}
	secs = atoi(argv[2]);
	nt = atoi(argv[3]);
	mib = strtoull(argv[4], NULL, 10);
	zswap = atoi(argv[6]);
	if (argc > 7)
		g_pageout_pct = atoi(argv[7]);
	if (!strcmp(argv[5], "-")) {			/* no swap: only the verifier's own logic (a native sanity run) */
		dev = "-";
		swap_pages = 0;
		goto run;
	}
	dev = dev_node(argv[5], node, sizeof(node));
	snprintf(path, sizeof(path), "/sys/block/%s/size", strrchr(argv[5], '/') ? strrchr(argv[5], '/') + 1 : argv[5]);
	fd = open(path, O_RDONLY);
	if (fd >= 0) {
		char text[32] = { 0 };

		if (read(fd, text, sizeof(text) - 1) > 0)
			swap_pages = strtoull(text, NULL, 10) / 8;
		close(fd);
	}
	rc = write_file("/sys/module/zswap/parameters/enabled", zswap ? "Y" : "N");
	printf("{\"fixture\":\"swap_integrity\",\"event\":\"setup\",\"zswap_write\":%d,\"dev\":\"%s\",\"swap_pages\":%llu}\n", rc, dev, (unsigned long long)swap_pages);
	syscall(SYS_swapoff, dev);				/* the guest's init may have it on already; an earlier run's pages are gone with its process */
	if (swap_pages < 1024 || (rc = mkswap_dev(dev, swap_pages)) != 0 || syscall(SYS_swapon, dev, 0) != 0) {
		printf("{\"fixture\":\"swap_integrity\",\"event\":\"result\",\"ok\":false,\"why\":\"swapon failed errno %d\"}\n", errno);
		return 2;
	}
run:
	pages = mib * 1024 * 1024 / PAGE;
	g_pages_per_thread = pages / nt;
	g_base = mmap(NULL, (size_t)g_pages_per_thread * nt * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (g_base == MAP_FAILED) {
		printf("{\"fixture\":\"swap_integrity\",\"event\":\"result\",\"ok\":false,\"why\":\"mmap failed\"}\n");
		return 2;
	}
	madvise(g_base, (size_t)g_pages_per_thread * nt * PAGE, MADV_NOHUGEPAGE);
	for (i = 0; i < 6; i++)
		d0[i] = vm(keys[i]);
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
	       "\"bad\":%llu,\"zero\":%llu,\"stale\":%llu,\"other\":%llu,\"pswpin\":%llu,\"pswpout\":%llu,\"zswpin\":%llu,\"zswpout\":%llu,\"majflt\":%llu,\"allocstall\":%llu}\n",
	       bad == 0 ? "true" : "false", nt, (unsigned long long)mib, zswap, (unsigned long long)ops, (unsigned long long)verified, (unsigned long long)writes, (unsigned long long)pageouts,
	       (unsigned long long)bad, (unsigned long long)zero, (unsigned long long)stale, (unsigned long long)other, (unsigned long long)d1[0], (unsigned long long)d1[1],
	       (unsigned long long)d1[2], (unsigned long long)d1[3], (unsigned long long)d1[4], (unsigned long long)d1[5]);
	return bad == 0 ? 0 : 1;
}
