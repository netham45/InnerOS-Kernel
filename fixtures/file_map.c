/* file_map.c: file-backed private mappings as Wine maps PE images (MAP_FIXED over a reservation, RW, partial last page).
 * Checks content == file, zero tail beyond EOF in the last page, COW isolation between mappings, MADV_DONTNEED on a dirtied private
 * file page reverts to the FILE content (not zero, not the dirtied value), mprotect cycles keep dirtied data, MAP_FIXED replacement.
 * usage: file_map [iterations] [threads]; exit 0 ok, 1 mismatch. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 4096UL
#define FPAGES 37UL
#define FSIZE (FPAGES * PG + 1234)   /* partial last page */
static long iters = 500;
static volatile int bad;
static const char *path = "/tmp/file_map.dat";

static uint64_t expect(size_t off) { return (off * 0x9e3779b97f4a7c15ULL) ^ 0x5555aaaa1234ULL; }

static void fail(const char *w, long it, size_t off, uint64_t got, uint64_t want)
{
	fprintf(stderr, "FILEMAP %s iter %ld off 0x%zx got 0x%llx want 0x%llx\n", w, it, off, (unsigned long long)got, (unsigned long long)want);
	bad = 1;
}

static int check_file_at(const volatile uint64_t *p, size_t base, size_t n, const char *w, long it)
{
	for (size_t i = 0; i < n / 8; i++) {
		size_t off = base + i * 8;
		uint64_t want = off + 8 <= FSIZE ? expect(off) : 0;   /* bytes beyond EOF in the last page read zero */
		if (off < FSIZE && off + 8 > FSIZE) {
			/* straddles EOF: compare byte-wise */
			for (size_t b = 0; b < 8; b++) {
				uint8_t g = ((const volatile uint8_t *)p)[off - base + b];
				uint8_t wv = off + b < FSIZE ? (uint8_t)(expect(off) >> (8 * b)) : 0;
				if (g != wv) { fail(w, it, off + b, g, wv); return 1; }
			}
			continue;
		}
		if (p[i] != want) { fail(w, it, off, p[i], want); return 1; }
	}
	return 0;
}

static int check_file(const volatile uint64_t *p, size_t n, const char *w, long it) { return check_file_at(p, 0, n, w, it); }

static void *worker(void *arg)
{
	uint64_t s = 0x1234567 + (uintptr_t)arg * 7919;
	int fd = open(path, O_RDONLY);
	size_t maplen = (FPAGES + 1) * PG;
	for (long it = 0; it < iters && !bad; it++) {
		/* Wine-style: reserve then MAP_FIXED the file over it */
		char *r = mmap(NULL, maplen + 8 * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (r == MAP_FAILED) continue;
		char *m = mmap(r, maplen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0);
		if (m == MAP_FAILED) { munmap(r, maplen + 8 * PG); continue; }
		if (check_file((void *)m, maplen, "fresh file map", it)) return NULL;
		unsigned mode = (s = s * 6364136223846793005ULL + 1442695040888963407ULL) >> 60;
		volatile uint64_t *q = (void *)m;
		switch (mode % 6) {
		case 0: /* COW write, second mapping must still see the file */
			q[(it % FPAGES) * 512] = 0x3ff0000000000000ULL;
			{
				char *m2 = mmap(NULL, maplen, PROT_READ, MAP_PRIVATE, fd, 0);
				if (m2 != MAP_FAILED) {
					if (check_file((void *)m2, maplen, "second mapping after COW in first", it)) return NULL;
					munmap(m2, maplen);
				}
			}
			break;
		case 1: /* dirty then DONTNEED reverts to FILE content */
			for (size_t i = 0; i < FPAGES; i++) q[i * 512] = 0x3ff0000000000000ULL;
			madvise(m, maplen, MADV_DONTNEED);
			check_file((void *)m, maplen, "file page after MADV_DONTNEED", it);
			break;
		case 2: /* mprotect cycle keeps dirtied data */
			q[5 * 512 + 3] = 0x3ff0000000000000ULL;
			mprotect(m, maplen, PROT_READ);
			mprotect(m, maplen, PROT_READ | PROT_WRITE);
			if (q[5 * 512 + 3] != 0x3ff0000000000000ULL) fail("dirtied value after mprotect cycle", it, 5 * 4096 + 24, q[5 * 512 + 3], 0x3ff0000000000000ULL);
			break;
		case 3: /* decommit as Wine does: MAP_FIXED anon PROT_NONE over file pages, then RW must be zero */
			if (mmap(m, maplen, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) != MAP_FAILED) {
				mprotect(m, maplen, PROT_READ | PROT_WRITE);
				for (size_t i = 0; i < maplen / 8; i++) if (q[i]) { fail("anon over file", it, i * 8, q[i], 0); break; }
			}
			break;
		case 4: /* replace the file map with a fresh file map of the same range after dirtying: must show file again */
			q[100] = 0x3ff0000000000000ULL;
			if (mmap(m, maplen, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE, fd, 0) != MAP_FAILED)
				check_file((void *)m, maplen, "file map replaced over dirtied", it);
			break;
		case 5: /* partial protect inside the mapping, dirty both sides */
			mprotect(m + 3 * PG, 2 * PG, PROT_READ);
			q[0] = 0x3ff0000000000000ULL;
			q[20 * 512] = 0x3ff0000000000000ULL;
			mprotect(m + 3 * PG, 2 * PG, PROT_READ | PROT_WRITE);
			check_file_at((void *)(m + 3 * PG), 3 * PG, 2 * PG, "protected middle untouched", it);
			break;
		}
		munmap(r, maplen + 8 * PG);
	}
	close(fd);
	return NULL;
}

int main(int argc, char **argv)
{
	int nt = argc > 2 ? atoi(argv[2]) : 4;
	if (argc > 1) iters = atol(argv[1]);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	for (size_t off = 0; off < FSIZE; off += 8) {
		uint64_t v = expect(off);
		size_t n = FSIZE - off < 8 ? FSIZE - off : 8;
		if (pwrite(fd, &v, n, off) != (ssize_t)n) { perror("pwrite"); return 2; }
	}
	fsync(fd);
	close(fd);
	pthread_t th[32];
	if (nt > 32) nt = 32;
	for (int i = 0; i < nt; i++) pthread_create(&th[i], NULL, worker, (void *)(uintptr_t)(i + 1));
	for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
	unlink(path);
	printf("file_map %s\n", bad ? "FAIL" : "ok");
	return bad;
}
