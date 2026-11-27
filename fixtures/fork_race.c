/* fork_race.c: parent threads write/read private+shared memory while the main thread forks.
 * After fork the parent's pages are write-protected (COW); every later parent write must land in a
 * page every parent thread then reads back. Detects stale projections: lost writes (read-your-write),
 * values going backwards, or values from a previous generation.
 * usage: fork_race [forks] [writers]; exit 0 ok, 1 corruption. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define SLOTS 8
static volatile uint64_t *shared;   /* one slot per writer, each on its own cache line */
static volatile int stop, bad;
static long forks = 2000;
static int nwriters = 3;

struct priv { uint64_t seq; char pad[56]; };

static void *writer(void *a)
{
	long id = (long)a;
	volatile uint64_t *mine = &shared[id * 8];
	/* private heap page region too: written via malloc'd buffer */
	volatile uint64_t *heap = calloc(512, 8);
	uint64_t n = 0;
	while (!stop && !bad) {
		n++;
		*mine = n;
		heap[n % 512] = n;
		if (*mine != n) { fprintf(stderr, "LOST shared write writer %ld n %llu saw %llu\n", id, (unsigned long long)n, (unsigned long long)*mine); bad = 1; }
		if (heap[n % 512] != n) { fprintf(stderr, "LOST heap write writer %ld n %llu saw %llu\n", id, (unsigned long long)n, (unsigned long long)heap[n % 512]); bad = 1; }
	}
	return NULL;
}

static void *reader(void *a)
{
	(void)a;
	uint64_t last[SLOTS] = {0};
	while (!stop && !bad) {
		for (int i = 0; i < nwriters; i++) {
			uint64_t v = shared[i * 8];
			if (v < last[i]) { fprintf(stderr, "BACKWARDS slot %d %llu -> %llu\n", i, (unsigned long long)last[i], (unsigned long long)v); bad = 1; }
			last[i] = v;
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc > 1) forks = atol(argv[1]);
	if (argc > 2) nwriters = atoi(argv[2]);
	if (nwriters > SLOTS - 1) nwriters = SLOTS - 1;
	shared = mmap(NULL, 4096 * 4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	memset((void *)shared, 0, 4096 * 4);
	pthread_t th[SLOTS + 1];
	for (long i = 0; i < nwriters; i++) pthread_create(&th[i], NULL, writer, (void *)i);
	pthread_create(&th[nwriters], NULL, reader, NULL);
	for (long f = 0; f < forks && !bad; f++) {
		pid_t p = fork();
		if (p == 0) {
			/* child: touch (COW) a few pages then exit, as a Wine helper would */
			shared[(f % 4) * 512 + 200] = f;
			_exit(0);
		}
		if (p < 0) { perror("fork"); break; }
		int st;
		waitpid(p, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) { fprintf(stderr, "child bad status %x\n", st); bad = 1; }
	}
	stop = 1;
	for (int i = 0; i <= nwriters; i++) pthread_join(th[i], NULL);
	printf("fork_race %s\n", bad ? "FAIL" : "ok");
	return bad;
}
