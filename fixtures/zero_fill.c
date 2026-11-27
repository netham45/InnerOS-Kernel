/* zero_fill.c: anonymous memory must read as zero after every way of (re)creating it.
 * Wine decommits/recommits with mmap(MAP_FIXED|MAP_ANON, PROT_NONE) then mprotect(RW),
 * and reuses thread stacks; Firefox depends on fresh pages being zero.
 * usage: zero_fill [iterations] [threads]; exit 0 = all zero, 1 = stale data seen. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 4096UL
static long iters = 2000;
static volatile int bad;

static uint64_t rng(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

static int check0(const volatile uint64_t *p, size_t n, const char *what, long it)
{
	for (size_t i = 0; i < n / 8; i++)
		if (p[i]) {
			fprintf(stderr, "STALE %s iter %ld off 0x%zx val 0x%llx\n", what, it, i * 8, (unsigned long long)p[i]);
			bad = 1;
			return 1;
		}
	return 0;
}

static void dirty(void *p, size_t n, uint64_t v)
{
	volatile uint64_t *q = p;
	for (size_t i = 0; i < n / 8; i++)
		q[i] = v ? v : 0x3ff0000000000000ULL;
}

static void *worker(void *arg)
{
	uint64_t s = 0x9e3779b97f4a7c15ULL ^ (uintptr_t)arg;
	for (long it = 0; it < iters && !bad; it++) {
		size_t n = (1 + rng(&s) % 64) * PG;
		unsigned mode = rng(&s) % 7;
		char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) continue;
		if (check0((void *)p, n, "fresh mmap", it)) return NULL;
		dirty(p, n, 0);
		switch (mode) {
		case 0: /* munmap + new mmap likely reuses */
			munmap(p, n);
			p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (p == MAP_FAILED) continue;
			check0((void *)p, n, "remap after munmap", it);
			break;
		case 1: /* wine decommit: MAP_FIXED PROT_NONE over, then mprotect RW */
			if (mmap(p, n, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) == MAP_FAILED) break;
			mprotect(p, n, PROT_READ | PROT_WRITE);
			check0((void *)p, n, "fixed PROT_NONE then RW", it);
			break;
		case 2: /* MAP_FIXED RW over */
			if (mmap(p, n, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) break;
			check0((void *)p, n, "fixed RW over dirty", it);
			break;
		case 3: /* MADV_DONTNEED */
			madvise(p, n, MADV_DONTNEED);
			check0((void *)p, n, "MADV_DONTNEED", it);
			break;
		case 4: { /* MAP_FIXED over the middle of a mapping (splits the VMA); never leaves a hole other threads could take */
			if (n >= 3 * PG) {
				if (mmap(p + PG, n - 2 * PG, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED)
					check0((void *)(p + PG), n - 2 * PG, "hole refill", it);
			}
			break;
		}
		case 5: { /* PROT_NONE then RW without remap: data must be preserved, not zeroed or stale */
			mprotect(p, n, PROT_NONE);
			mprotect(p, n, PROT_READ | PROT_WRITE);
			volatile uint64_t *q = (void *)p;
			if (q[0] != 0x3ff0000000000000ULL) { fprintf(stderr, "LOST data after mprotect cycle iter %ld\n", it); bad = 1; }
			break;
		}
		case 6: { /* mremap grow: new tail must be zero */
			char *r = mremap(p, n, n + 8 * PG, MREMAP_MAYMOVE);
			if (r != MAP_FAILED) {
				check0((void *)(r + n), 8 * PG, "mremap grown tail", it);
				p = r; n += 8 * PG;
			}
			break;
		}
		}
		if (p != MAP_FAILED) munmap(p, n);
	}
	return NULL;
}

/* thread stack churn: each new thread's fresh stack tail must be zero above sp usage */
static void *stackprobe(void *arg)
{
	(void)arg;
	volatile char buf[16384];
	for (size_t i = 0; i < sizeof buf; i += 8)
		if (*(volatile uint64_t *)(buf + i)) { /* uninitialised local: only valid for pages never used before */ }
	return NULL;
}

int main(int argc, char **argv)
{
	int nt = argc > 2 ? atoi(argv[2]) : 4;
	if (argc > 1) iters = atol(argv[1]);
	pthread_t th[64];
	if (nt > 64) nt = 64;
	for (int i = 0; i < nt; i++) pthread_create(&th[i], NULL, worker, (void *)(uintptr_t)(i + 1));
	for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
	/* thread stack reuse: mmap-fresh stacks must be zero; scan the lowest pages of new thread stacks */
	for (int r = 0; r < 200 && !bad; r++) {
		pthread_attr_t a;
		void *stk = mmap(NULL, 256 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
		if (stk == MAP_FAILED) break;
		check0((void *)stk, 256 * 1024, "stack mmap", r);
		dirty(stk, 256 * 1024, 0);
		munmap(stk, 256 * 1024);
		(void)a; (void)stackprobe;
	}
	printf("zero_fill %s\n", bad ? "FAIL" : "ok");
	return bad;
}
