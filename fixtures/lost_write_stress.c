/* lost_write_stress.c: a store must never be lost (the page the thread reads back must be the page it wrote) while OTHER threads change the address space around it.
 *
 * Worker threads each own some pages of one anonymous region and loop: store a counter, read it back (and every so often read it through pread(/proc/self/mem), the
 * Linux view), count any mismatch ("lost write": a stale page replaced the written one, or the native view and the Linux view disagree).  Disturber threads, concurrently:
 *   m  mprotect a neighbouring PROT_NONE window RW/NONE so the VMA of the workers' pages is split/merged (Wine's stack-growth / heap commit pattern: the exact shape of
 *      mprotect(base, 248 KiB, RW) next to live pages),
 *   d  madvise(MADV_DONTNEED) on pages nobody owns (same VMA),
 *   a  mmap/munmap of unrelated ranges around the region (mm-wide changes, mmap_lock writers),
 *   f  fork() + immediate _exit (COW write-protect of every page of the parent while workers keep writing),
 *   p  mprotect(PROT_READ) + mprotect(PROT_READ|PROT_WRITE) on pages nobody owns inside the workers' VMA,
 *   r  mremap of an adjacent mapping.
 * usage: lost_write_stress [seconds=10] [workers=3] [modes=mdafpr]   exit 0 = no lost write.  Build: gcc -O1 -static -pthread. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096UL
#define NWORK_PAGES 4		/* pages per worker */
static volatile int stop;
static unsigned char *R;			/* [ owned pages | free pages | window ] */
static size_t owned_pages, free_pages, win_pages;
static int procmem;
static unsigned long long lost, lost_kernel, ops[8], stores;
static const char *modes;

static uint64_t rng(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

static void *worker(void *arg)
{
	int id = (int)(intptr_t)arg;
	volatile uint64_t *base = (volatile uint64_t *)(R + (size_t)id * NWORK_PAGES * PG);
	uint64_t c = 0x1000000ULL * (id + 1), s = 0x9e3779b97f4a7c15ULL ^ id;
	while (!stop) {
		for (int k = 0; k < 64; k++) {
			volatile uint64_t *p = base + (rng(&s) % (NWORK_PAGES * PG / 8));
			uint64_t v = ++c;
			*p = v;
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			if (*p != v) {
				if (__atomic_add_fetch(&lost, 1, __ATOMIC_RELAXED) < 6)
					fprintf(stderr, "LOST WRITE (user view): worker %d wrote %llx read back %llx\n", id, (unsigned long long)v, (unsigned long long)*p);
			}
			stores++;
		}
		if ((rng(&s) & 7) == 0) {			/* the Linux view of the page must agree */
			volatile uint64_t *p = base + (rng(&s) % (NWORK_PAGES * PG / 8));
			uint64_t v = ++c, k = 0;
			*p = v;
			if (pread(procmem, &k, 8, (off_t)(uintptr_t)p) == 8 && k != v) {
				if (__atomic_add_fetch(&lost_kernel, 1, __ATOMIC_RELAXED) < 6)
					fprintf(stderr, "LOST WRITE (Linux view): worker %d wrote %llx, /proc/self/mem has %llx\n", id, (unsigned long long)v, (unsigned long long)k);
			}
		}
	}
	return NULL;
}

static void *disturber(void *arg)
{
	char mode = (char)(intptr_t)arg;
	uint64_t s = 0xd1342543de82ef95ULL ^ (uint64_t)mode;
	unsigned char *fr = R + owned_pages * PG, *win = fr + free_pages * PG;
	while (!stop) {
		switch (mode) {
		case 'm':		/* commit/decommit a window adjacent to live pages */
			mprotect(win, win_pages * PG, PROT_READ | PROT_WRITE);
			mprotect(win, win_pages * PG, PROT_NONE);
			break;
		case 'd':
			madvise(fr + (rng(&s) % free_pages) * PG, PG, MADV_DONTNEED);
			break;
		case 'a': {
			size_t n = (1 + rng(&s) % 16) * PG;
			void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (p != MAP_FAILED) { *(volatile char *)p = 1; munmap(p, n); }
			break;
		}
		case 'f': {
			pid_t pid = fork();
			if (pid == 0) _exit(0);
			if (pid > 0) waitpid(pid, 0, 0);
			break;
		}
		case 'p':
			mprotect(fr, free_pages * PG, PROT_READ);
			mprotect(fr, free_pages * PG, PROT_READ | PROT_WRITE);
			break;
		case 'r': {
			void *a = mmap(NULL, 4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (a != MAP_FAILED) { void *b = mremap(a, 4 * PG, 8 * PG, MREMAP_MAYMOVE); munmap(b != MAP_FAILED ? b : a, b != MAP_FAILED ? 8 * PG : 4 * PG); }
			break;
		}
		}
		__atomic_add_fetch(&ops[mode & 7], 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 10, nw = argc > 2 ? atoi(argv[2]) : 3;
	modes = argc > 3 ? argv[3] : "mdafpr";
	procmem = open("/proc/self/mem", O_RDONLY);
	if (procmem < 0) { perror("/proc/self/mem"); return 2; }
	owned_pages = (size_t)nw * NWORK_PAGES; free_pages = 8; win_pages = 62;
	size_t total = (owned_pages + free_pages + win_pages) * PG;
	R = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (R == MAP_FAILED) { perror("mmap"); return 2; }
	mprotect(R + (owned_pages + free_pages) * PG, win_pages * PG, PROT_NONE);
	pthread_t th[64]; int n = 0;
	for (int i = 0; i < nw; i++) pthread_create(&th[n++], 0, worker, (void *)(intptr_t)i);
	for (const char *m = modes; *m; m++) pthread_create(&th[n++], 0, disturber, (void *)(intptr_t)*m);
	sleep(secs);
	stop = 1;
	for (int i = 0; i < n; i++) pthread_join(th[i], 0);
	printf("stores %llu; disturber ops:", stores);
	for (const char *m = modes; *m; m++) printf(" %c=%llu", *m, ops[*m & 7]);
	printf("\nlost writes: user view %llu, Linux view %llu\n%s\n", lost, lost_kernel, (lost || lost_kernel) ? "lost_write_stress FAIL" : "lost_write_stress ok");
	return (lost || lost_kernel) ? 1 : 0;
}
