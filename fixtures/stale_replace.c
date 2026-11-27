/* stale_replace.c: replacing a mapping must stop every other thread's access to the OLD pages before the call returns, and the new pages must be zero.
 *
 * Extends zero_fill.c (single-threaded per region) with concurrent READERS and WRITERS on the replaced VA, the shape of Wine's decommit/recommit of heap and
 * stack memory while other threads of the process keep running.  One REPLACER thread loops over the operations below on one region; READER threads
 * read random words of it, WRITER threads store tagged words into it, all without any lock.  Invariants (a violation prints a line and fails the run):
 *   OLD    after the replacer published epoch E (release, AFTER the replacing call returned) no reader may read a word tagged OLD with generation < E
 *          (the replacer fills the region with OLD|generation before each replacement), and a scan by the replacer (user view AND pread of /proc/self/mem,
 *          the Linux view) finds only 0 or WRITER-tagged words;
 *   HOLE   while the replacer has published an odd hole counter (region unmapped / PROT_NONE, published AFTER the call returned, retracted BEFORE the next call)
 *          no read may succeed (a success is a stale native mapping surviving the replacement).
 * Operations (mode letters): n MAP_FIXED|PROT_NONE over dirty RW then mprotect RW (Wine decommit/recommit); u munmap + mmap(MAP_FIXED_NOREPLACE) at the same VA;
 *   d madvise(MADV_DONTNEED); f MAP_FIXED RW over; v mremap(MREMAP_FIXED) away and back (the old VA must be a hole in between); s mremap shrink then grow in place
 *   (the shrunk tail must be a hole, the regrown tail zero); r MADV_FREE (old data MAY legally persist: stress only, no OLD invariant).
 * usage: stale_replace [seconds=10] [readers=3] [writers=2] [pages=64] [modes=nudfvsr]
 * exit 0 = no violation, 1 = violation(s), 2 = setup error.  Prints per-mode counters (ops, hole-faults, violations). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_FREE
#define MADV_FREE 8
#endif

#define PG 4096UL
#define OLD_MAGIC 0x01234567ULL
#define WR_MAGIC 0x76543210ULL
#define NMODES 7

static const char MODES[] = "nudfvsr";
static volatile int stop;
static unsigned char *R;			/* the replaced region (fixed VA) */
static size_t NPG, LEN;
static int procmem;
static uint64_t epoch;				/* published by the replacer, release, after the replacing call returned */
static uint64_t hole;				/* odd = region (or tail) unmapped / PROT_NONE */
static size_t hole_from;			/* first byte offset of the current hole (0 = whole region) */
static unsigned long long ops[NMODES], viol[NMODES], segv_reads[NMODES], reads_ok[NMODES];
static volatile int cur_mode;			/* the mode currently running (for attribution only) */
static const char *want;

static __thread sigjmp_buf jb;
static __thread volatile int armed;

static void on_segv(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si; (void)uc;
	if (armed)
		siglongjmp(jb, 1);
	_exit(3);
}

static void vio(int mode, const char *what, size_t off, uint64_t val)
{
	__atomic_add_fetch(&viol[mode], 1, __ATOMIC_RELAXED);
	if (__atomic_load_n(&viol[mode], __ATOMIC_RELAXED) <= 4)
		fprintf(stderr, "VIOLATION mode %c: %s at +0x%zx value 0x%llx\n", MODES[mode], what, off, (unsigned long long)val);
}

static uint64_t rng(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

static void *reader(void *arg)
{
	static __thread uint64_t s;			/* thread-local: survives siglongjmp */
	s = 0x9e3779b97f4a7c15ULL * ((uintptr_t)arg + 1);
	while (!stop) {
		size_t w = rng(&s) % (LEN / 8), off = w * 8;
		uint64_t h1 = __atomic_load_n(&hole, __ATOMIC_ACQUIRE), e = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
		volatile size_t hf = h1 & 1 ? hole_from : 0;
		int m = cur_mode;
		volatile uint64_t *p = (volatile uint64_t *)(R + off);
		uint64_t v;
		if (sigsetjmp(jb, 1)) {
			armed = 0;
			__atomic_add_fetch(&segv_reads[m], 1, __ATOMIC_RELAXED);
			continue;
		}
		armed = 1;
		v = *p;
		armed = 0;
		__atomic_add_fetch(&reads_ok[m], 1, __ATOMIC_RELAXED);
		if ((h1 & 1) && __atomic_load_n(&hole, __ATOMIC_ACQUIRE) == h1 && off >= hf)
			vio(m, "read succeeded in the published hole", off, v);
		if ((v >> 32) == OLD_MAGIC && (uint64_t)(uint32_t)v < e)
			vio(m, "read OLD data after the replacing call returned", off, v);
	}
	return NULL;
}

static void *writer(void *arg)
{
	static __thread uint64_t s;
	s = 0xd1342543de82ef95ULL * ((uintptr_t)arg + 1);
	while (!stop) {
		size_t off = (rng(&s) % (LEN / 8)) * 8;
		volatile uint64_t *p = (volatile uint64_t *)(R + off);
		if (sigsetjmp(jb, 1)) { armed = 0; continue; }
		armed = 1;
		*p = (WR_MAGIC << 32) | (uint32_t)(uintptr_t)arg;
		armed = 0;
	}
	return NULL;
}

static void fill_old(uint64_t gen)
{
	volatile uint64_t *p = (volatile uint64_t *)R;
	for (size_t i = 0; i < LEN / 8; i++)
		p[i] = (OLD_MAGIC << 32) | (uint32_t)gen;
}

static int scan(int mode, size_t from, size_t to, int must_be_zero_or_wr)
{
	int bad = 0;
	unsigned char *tmp = malloc(to - from);
	volatile uint64_t *p = (volatile uint64_t *)(R + from);
	for (size_t i = 0; i < (to - from) / 8; i++) {
		uint64_t v = p[i];
		if (must_be_zero_or_wr && v && (v >> 32) != WR_MAGIC) { vio(mode, "user view: stale word after replacement", from + i * 8, v); bad = 1; break; }
	}
	if (tmp && pread(procmem, tmp, to - from, (off_t)(uintptr_t)(R + from)) == (ssize_t)(to - from)) {
		const uint64_t *q = (const uint64_t *)tmp;
		for (size_t i = 0; i < (to - from) / 8; i++)
			if (must_be_zero_or_wr && q[i] && (q[i] >> 32) != WR_MAGIC) { vio(mode, "kernel view (/proc/self/mem): stale word after replacement", from + i * 8, q[i]); bad = 1; break; }
	} else if (tmp) {
		vio(mode, "pread(/proc/self/mem) failed", from, 0);
	}
	free(tmp);
	return bad;
}

static void hole_begin(size_t from) { hole_from = from; __atomic_add_fetch(&hole, 1, __ATOMIC_RELEASE); }	/* odd: publish AFTER the call returned */
static void hole_end(void) { __atomic_add_fetch(&hole, 1, __ATOMIC_RELEASE); }					/* even: retract BEFORE the next call */

#define DIE(msg) do { perror(msg); exit(2); } while (0)

static void *replacer(void *arg)
{
	uint64_t gen = 1;
	unsigned char *alt = arg;			/* spare VA range for mremap move */
	while (!stop) {
		for (int m = 0; m < NMODES && !stop; m++) {
			char c = MODES[m];
			if (!strchr(want, c)) continue;
			cur_mode = m;
			fill_old(gen);
			switch (c) {
			case 'n':
				if (mmap(R, LEN, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) != (void *)R) DIE("mmap none");
				hole_begin(0);
				for (volatile int spin = 0; spin < 2000; spin++) ;
				hole_end();
				if (mprotect(R, LEN, PROT_READ | PROT_WRITE)) DIE("mprotect");
				break;
			case 'u':
				if (munmap(R, LEN)) DIE("munmap");
				hole_begin(0);
				for (volatile int spin = 0; spin < 2000; spin++) ;
				hole_end();
				if (mmap(R, LEN, PROT_READ | PROT_WRITE, MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != (void *)R) DIE("mmap norepl");
				break;
			case 'd':
				if (madvise(R, LEN, MADV_DONTNEED)) DIE("madvise dontneed");
				break;
			case 'f':
				if (mmap(R, LEN, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != (void *)R) DIE("mmap fixed rw");
				break;
			case 'v':
				if (mremap(R, LEN, LEN, MREMAP_MAYMOVE | MREMAP_FIXED, alt) != (void *)alt) DIE("mremap away");
				hole_begin(0);
				for (volatile int spin = 0; spin < 2000; spin++) ;
				hole_end();
				if (mremap(alt, LEN, LEN, MREMAP_MAYMOVE | MREMAP_FIXED, R) != (void *)R) DIE("mremap back");
				/* data moved with the pages: it is OLD|gen by design, not stale; no OLD/zero invariant for this mode */
				break;
			case 's': {
				size_t keep = (NPG / 2) * PG;
				if (mremap(R, LEN, keep, 0) != (void *)R) DIE("mremap shrink");
				hole_begin(keep);
				for (volatile int spin = 0; spin < 2000; spin++) ;
				hole_end();
				if (mremap(R, keep, LEN, 0) != (void *)R) DIE("mremap grow");
				break;
			}
			case 'r':
				if (madvise(R, LEN, MADV_FREE)) DIE("madvise free");
				break;
			}
			__atomic_add_fetch(&epoch, 1, __ATOMIC_RELEASE);	/* published only after the replacing call(s) returned */
			ops[m]++;
			gen++;
			if (c == 'n' || c == 'u' || c == 'd' || c == 'f')
				scan(m, 0, LEN, 1);
			else if (c == 's')
				scan(m, (NPG / 2) * PG, LEN, 1);	/* the regrown tail is zero or writer data */
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 10, nr = argc > 2 ? atoi(argv[2]) : 3, nw = argc > 3 ? atoi(argv[3]) : 2;
	NPG = argc > 4 ? strtoul(argv[4], 0, 0) : 64;
	want = argc > 5 ? argv[5] : "nudfvsr";
	LEN = NPG * PG;
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO | SA_NODEFER };
	sigaction(SIGSEGV, &sa, 0);
	procmem = open("/proc/self/mem", O_RDONLY);
	if (procmem < 0) DIE("/proc/self/mem");
	unsigned char *rsv = mmap(NULL, 3 * LEN + 8 * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (rsv == MAP_FAILED) DIE("reserve");
	munmap(rsv, 3 * LEN + 8 * PG);
	R = rsv + PG;
	if (mmap(R, LEN, PROT_READ | PROT_WRITE, MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != (void *)R) DIE("map R");
	unsigned char *alt = rsv + 2 * LEN + 4 * PG;
	pthread_t th[128]; int n = 0;
	for (int i = 0; i < nr; i++) pthread_create(&th[n++], 0, reader, (void *)(uintptr_t)i);
	for (int i = 0; i < nw; i++) pthread_create(&th[n++], 0, writer, (void *)(uintptr_t)i);
	pthread_t rp; pthread_create(&rp, 0, replacer, alt);
	struct timespec ts = { secs, 0 }; nanosleep(&ts, 0);
	stop = 1;
	pthread_join(rp, 0);
	for (int i = 0; i < n; i++) pthread_join(th[i], 0);
	unsigned long long total = 0;
	for (int m = 0; m < NMODES; m++) {
		if (!strchr(want, MODES[m])) continue;
		printf("mode %c ops %llu reads_ok %llu reads_faulted %llu violations %llu\n", MODES[m], ops[m], reads_ok[m], segv_reads[m], viol[m]);
		total += viol[m];
	}
	printf("stale_replace %s\n", total ? "FAIL" : "ok");
	return total ? 1 : 0;
}
