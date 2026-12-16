// SPDX-License-Identifier: GPL-2.0-only
/* Build in the guest: cc -O2 -pthread -o lkl_shared_cache lkl_shared_cache.c
 * Run on native Linux and the FreeBSD tiers: ./lkl_shared_cache [rounds].
 * Punch a mapped shmem page while another process holds its shared alias,
 * then check that the replacement and a second process's writes are visible.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/falloc.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096UL
#define SPAN (PAGE * 4)

struct control {
	atomic_int request;
	atomic_int ready;
	atomic_int phase;
	atomic_int done;
};

static void wake(atomic_int *word)
{
	if (syscall(SYS_futex, word, FUTEX_WAKE, INT_MAX, NULL, NULL, 0) < 0) {
		perror("futex wake");
		exit(1);
	}
}

static void wait_for(atomic_int *word, int value)
{
	int current;

	while ((current = atomic_load_explicit(word, memory_order_acquire)) < value) {
		if (syscall(SYS_futex, word, FUTEX_WAIT, current, NULL, NULL, 0) < 0 &&
		    errno != EAGAIN && errno != EINTR) {
			perror("futex wait");
			exit(1);
		}
	}
}

static int fail(const char *step)
{
	perror(step);
	return 1;
}

static int child_run(int fd, struct control *ctl, int rounds)
{
	int round;

	alarm(20);
	for (round = 1; round <= rounds; round++) {
		unsigned char *view;
		off_t base = (off_t)round * SPAN;
		int page;

		wait_for(&ctl->request, round);
		view = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
		if (view == MAP_FAILED)
			return fail("child mmap");
		for (page = 0; page < 4; page++)
			if (view[page * PAGE + 128] != 0x50 + page)
				return fail("initial shared bytes");
		atomic_store_explicit(&ctl->ready, round, memory_order_release);
		wake(&ctl->ready);

		wait_for(&ctl->phase, round);
		if (view[PAGE + 128] != 0x71)
			return fail("punched shared byte");
		view[2 * PAGE + 128] = 0x72;
		atomic_store_explicit(&ctl->done, round, memory_order_release);
		wake(&ctl->done);
		if (munmap(view, SPAN))
			return fail("child munmap");
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct control *ctl;
	int fd, status, round, rounds = 128;
	pid_t child;

	if (argc > 2 || (argc == 2 &&
	    (sscanf(argv[1], "%d", &rounds) != 1 || rounds < 1 || rounds > 512))) {
		fprintf(stderr, "usage: %s [rounds: 1..512]\n", argv[0]);
		return 2;
	}
	fd = memfd_create("wine-fsync-cache", 0);
	if (fd < 0 || ftruncate(fd, SPAN))
		return fail("memfd setup");
	ctl = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ctl == MAP_FAILED)
		return fail("control mmap");
	child = fork();
	if (child < 0)
		return fail("fork");
	if (!child)
		_exit(child_run(fd, ctl, rounds));
	alarm(20);
	for (round = 1; round <= rounds; round++) {
		off_t base = (off_t)round * SPAN;
		unsigned char value;
		int page;

		if (ftruncate(fd, base + SPAN))
			return fail("ftruncate");
		for (page = 0; page < 4; page++) {
			value = 0x50 + page;
			if (pwrite(fd, &value, 1, base + page * PAGE + 128) != 1)
				return fail("initial pwrite");
		}
		atomic_store_explicit(&ctl->request, round, memory_order_release);
		wake(&ctl->request);
		wait_for(&ctl->ready, round);
		if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
			      base + PAGE, PAGE))
			return fail("punch hole");
		value = 0x71;
		if (pwrite(fd, &value, 1, base + PAGE + 128) != 1)
			return fail("refill pwrite");
		atomic_store_explicit(&ctl->phase, round, memory_order_release);
		wake(&ctl->phase);
		wait_for(&ctl->done, round);
		if (pread(fd, &value, 1, base + 2 * PAGE + 128) != 1 || value != 0x72)
			return fail("child shared write");
	}
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
	    WEXITSTATUS(status))
		return fail("child status");
	alarm(0);
	printf("shared cache: pass (%d rounds)\n", rounds);
	return 0;
}
