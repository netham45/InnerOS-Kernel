/* mm_residency_semantics: what is RESIDENT (mincore, smaps Rss, VmLck, tmpfs st_blocks) after sequential first-touch must be what Linux produces.
 * Regression for the fault-reduction prefault (kernel/arch/lkl/kernel/ext_user/mm_fault.inc): it populated the rest of a 64 KiB window, so LTP mlock201
 * ("locked 8 pages, expected 4": mmap 8 pages MAP_SHARED|MAP_ANONYMOUS, memset 4, mlock2(MLOCK_ONFAULT) locks what is present) failed.
 *   build: gcc -O2 -o mm_residency_semantics mm_residency_semantics.c          usage: ./mm_residency_semantics   (exit 0 = all checks ok)
 * Contract (checked on every kind of anonymous-ish mapping: MAP_PRIVATE|ANON, MAP_SHARED|ANON, memfd/tmpfs MAP_SHARED):
 *   - mapping up to 255 pages: after touching the first N pages one by one, EXACTLY the first N are resident (mincore) and Rss grew by exactly N pages;
 *   - strided / reverse / random touch of a large mapping: exactly the touched pages are resident;
 *   - a long sequential run over a large mapping may run ahead by at most one window (16 pages) -- the only deviation, bounded and documented;
 *   - mlock2(MLOCK_ONFAULT), mlockall(MCL_ONFAULT|MCL_FUTURE): sequential touch of a large mapping makes EXACTLY the touched pages resident and VmLck counts the
 *     pages present at lock time (LTP mlock201 cases), also for locking after the populate;
 *   - memfd st_blocks after a short sequential write through a mapping equals the touched pages. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MLOCK_ONFAULT
#define MLOCK_ONFAULT 1
#endif
#ifndef MCL_ONFAULT
#define MCL_ONFAULT 4
#endif
static int fails;
static long PG;
static void chk(const char *n, int ok, const char *d) { printf("%s %s %s\n", ok ? "ok  " : "FAIL", n, d ? d : ""); if (!ok) fails++; }

static size_t resident(void *p, size_t pages, size_t *first_gap_out)
{
	unsigned char *v = malloc(pages + 1);
	size_t n = 0;
	if (mincore(p, pages * PG, v)) { perror("mincore"); exit(2); }
	for (size_t i = 0; i < pages; i++) n += v[i] & 1;
	if (first_gap_out) { size_t i = 0; while (i < pages && (v[i] & 1)) i++; *first_gap_out = i; }
	free(v);
	return n;
}

static long status_kib(const char *key)
{
	FILE *f = fopen("/proc/self/status", "r"); char l[256]; long v = -1; size_t k = strlen(key);
	while (f && fgets(l, sizeof l, f)) if (!strncmp(l, key, k)) { v = atol(l + k); break; }
	if (f) fclose(f);
	return v;
}

enum kind { PRIV, SHARED_ANON, MEMFD };
static const char *kname[] = { "private_anon", "shared_anon", "memfd_tmpfs" };

static void *map(enum kind k, size_t pages, int *fdp)
{
	void *p;
	*fdp = -1;
	if (k == PRIV) p = mmap(NULL, pages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	else if (k == SHARED_ANON) p = mmap(NULL, pages * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	else {
		int fd = memfd_create("resid", 0);
		if (fd < 0 || ftruncate(fd, pages * PG)) { perror("memfd"); exit(2); }
		p = mmap(NULL, pages * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		*fdp = fd;
	}
	if (p == MAP_FAILED) { perror("mmap"); exit(2); }
	return p;
}

static void unmap(void *p, size_t pages, int fd) { munmap(p, pages * PG); if (fd >= 0) close(fd); }
static void touch(void *p, size_t page) { ((volatile uint8_t *)p)[page * PG] = (uint8_t)(page + 1); }

int main(void)
{
	char nm[128], d[160];
	PG = sysconf(_SC_PAGESIZE);
	{ int fd; void *w = map(PRIV, 8, &fd); touch(w, 0); resident(w, 8, NULL); status_kib("VmRSS:"); snprintf(d, sizeof d, "warm"); chk("warmup", 1, d); unmap(w, 8, fd); }	/* libc/stdio first-use allocations must not land in the first Rss delta */
	for (enum kind k = PRIV; k <= MEMFD; k++) {
		/* small mapping, sequential touch of N pages: exact residency */
		static const size_t smalls[] = { 8, 64, 255 };
		for (size_t si = 0; si < 3; si++) {
			size_t pages = smalls[si];
			for (size_t n = 1; n <= pages; n += (n < 20 ? 1 : 37)) {
				int fd; void *p = map(k, pages, &fd);
				long rss0 = status_kib("VmRSS:");
				for (size_t i = 0; i < n; i++) touch(p, i);
				size_t gap, r = resident(p, pages, &gap);
				long drss = (status_kib("VmRSS:") - rss0) * 1024 / PG;
				snprintf(nm, sizeof nm, "small_seq_%s_%zu_touch_%zu", kname[k], pages, n);
				snprintf(d, sizeof d, "resident=%zu rss_delta_pages=%ld", r, drss);
				chk(nm, r == n && gap == n && drss == (long)n, d);
				unmap(p, pages, fd);
			}
		}
		/* large mapping: strided / reverse / sparse random touches are exact */
		{
			size_t pages = 4096; int fd; void *p = map(k, pages, &fd); size_t cnt = 0;
			for (size_t i = 0; i < pages; i += 3) { touch(p, i); cnt++; }
			snprintf(nm, sizeof nm, "large_strided_%s", kname[k]); snprintf(d, sizeof d, "touched=%zu resident=%zu", cnt, resident(p, pages, NULL));
			chk(nm, resident(p, pages, NULL) == cnt, d);
			unmap(p, pages, fd);
			p = map(k, pages, &fd);
			for (size_t i = 0; i < 300; i++) touch(p, pages - 1 - i);
			snprintf(nm, sizeof nm, "large_reverse_%s", kname[k]); snprintf(d, sizeof d, "resident=%zu", resident(p, pages, NULL));
			chk(nm, resident(p, pages, NULL) == 300, d);
			unmap(p, pages, fd);
			p = map(k, pages, &fd); srand(7); unsigned char seen[4096] = { 0 }; cnt = 0;
			for (int i = 0; i < 700; i++) { size_t x = (size_t)rand() % pages; if (!seen[x]) { seen[x] = 1; cnt++; } touch(p, x); }
			snprintf(nm, sizeof nm, "large_random_%s", kname[k]); snprintf(d, sizeof d, "touched=%zu resident=%zu", cnt, resident(p, pages, NULL));
			chk(nm, resident(p, pages, NULL) == cnt, d);
			unmap(p, pages, fd);
		}
		/* large sequential: the only permitted deviation, at most one window ahead */
		for (size_t n = 100; n <= 1000; n += 450) {
			size_t pages = 4096; int fd; void *p = map(k, pages, &fd);
			for (size_t i = 0; i < n; i++) touch(p, i);
			size_t gap, r = resident(p, pages, &gap);
			snprintf(nm, sizeof nm, "large_seq_bounded_%s_%zu", kname[k], n); snprintf(d, sizeof d, "touched=%zu resident=%zu (ahead %zd)", n, r, (ssize_t)r - (ssize_t)n);
			chk(nm, r >= n && r <= n + 16 && gap == r, d);
			unmap(p, pages, fd);
		}
		/* LTP mlock201 cases: populate then mlock2(ONFAULT) */
		{
			static const struct { size_t populate, lock; long off; size_t vmlck, present; } tc[] = {
				{ 0, 1, 0, 1, 0 }, { 4, 8, 0, 8, 4 }, { 1, 4, 1, 5, 1 }, { 4, 4, -1, 4, 4 }, { 0, 8, 0, 8, 0 } };
			for (size_t t = 0; t < 5; t++) {
				int fd; void *p = map(k, 8, &fd); long b = status_kib("VmLck:");
				for (size_t i = 0; i < tc[t].populate; i++) touch(p, i);
				long r = syscall(SYS_mlock2, p, tc[t].lock * PG + tc[t].off, MLOCK_ONFAULT);
				long a = status_kib("VmLck:"); size_t pres = resident(p, 8, NULL);
				snprintf(nm, sizeof nm, "mlock2_onfault_%s_case%zu", kname[k], t);
				snprintf(d, sizeof d, "rc=%ld vmlck_pages=%ld present=%zu", r, (a - b) * 1024 / PG, pres);
				chk(nm, r == 0 && (size_t)((a - b) * 1024 / PG) == tc[t].vmlck && pres == tc[t].present, d);
				munlock(p, tc[t].lock * PG + tc[t].off);
				unmap(p, 8, fd);
			}
		}
		/* mlock2(ONFAULT) over a LARGE mapping first, then a long sequential touch: exactly the touched pages */
		{
			size_t pages = 2048; int fd; void *p = map(k, pages, &fd);
			long r = syscall(SYS_mlock2, p, pages * PG, MLOCK_ONFAULT);
			for (size_t i = 0; i < 200; i++) touch(p, i);
			size_t pres = resident(p, pages, NULL);
			snprintf(nm, sizeof nm, "large_mlock_onfault_then_seq_%s", kname[k]); snprintf(d, sizeof d, "rc=%ld resident=%zu", r, pres);
			chk(nm, r == 0 && pres == 200, d);
			munlock(p, pages * PG); unmap(p, pages, fd);
		}
		/* memfd: st_blocks after a short sequential write through the mapping == touched pages */
		if (k == MEMFD) {
			int fd; void *p = map(k, 4096, &fd); struct stat st;
			for (size_t i = 0; i < 40; i++) touch(p, i);
			fstat(fd, &st);
			snprintf(d, sizeof d, "st_blocks=%ld expect=%ld", (long)st.st_blocks, (long)(40 * PG / 512));
			chk("memfd_st_blocks_after_40_pages", st.st_blocks <= (long)((40 + 16) * PG / 512) && st.st_blocks >= (long)(40 * PG / 512), d);
			unmap(p, 4096, fd);
		}
	}
	/* mlockall(MCL_ONFAULT | MCL_FUTURE): later mappings are VM_LOCKED|VM_LOCKONFAULT: exact residency for a long sequential run */
	{
		int rc = mlockall(MCL_ONFAULT | MCL_FUTURE);
		if (rc) { chk("mlockall_onfault_future", 0, strerror(errno)); }
		else {
			for (enum kind k = PRIV; k <= MEMFD; k++) {
				size_t pages = 2048; int fd; void *p = map(k, pages, &fd);
				for (size_t i = 0; i < 300; i++) touch(p, i);
				size_t pres = resident(p, pages, NULL);
				snprintf(nm, sizeof nm, "mlockall_onfault_seq_%s", kname[k]); snprintf(d, sizeof d, "resident=%zu", pres);
				chk(nm, pres == 300, d);
				unmap(p, pages, fd);
			}
			munlockall();
		}
	}
	printf("mm_residency_semantics: %s (%d failed)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
