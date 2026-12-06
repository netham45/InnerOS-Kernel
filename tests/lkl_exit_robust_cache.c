// SPDX-License-Identifier: GPL-2.0-only
/* Run on native Linux and the LKL external-user guest. Each child leaves a
 * robust list for futex_exit_release() to read after do_exit() begins. The
 * last cached user page must be unpinned before the child's mm is torn down.
 */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static long anon_lru_kb(void)
{
	FILE *file = fopen("/proc/meminfo", "r");
	char line[128];
	long active = -1, inactive = -1;

	if (!file)
		return -1;
	while (fgets(line, sizeof(line), file)) {
		if (!strncmp(line, "Active(anon):", sizeof("Active(anon):") - 1))
			sscanf(line, "Active(anon): %ld kB", &active);
		if (!strncmp(line, "Inactive(anon):", sizeof("Inactive(anon):") - 1))
			sscanf(line, "Inactive(anon): %ld kB", &inactive);
	}
	fclose(file);
	return active < 0 || inactive < 0 ? -1 : active + inactive;
}

int main(int argc, char **argv)
{
	unsigned int rounds = 1024;
	long before, after;
	char *end;

	if (argc > 2)
		return 2;
	if (argc == 2) {
		rounds = strtoul(argv[1], &end, 10);
		if (!rounds || *end || rounds > 4096)
			return 2;
	}
	before = anon_lru_kb();
	if (before < 0)
		return 1;
	for (unsigned int i = 0; i < rounds; i++) {
		pid_t child = fork();
		int status;

		if (child < 0) {
			perror("fork");
			return 1;
		}
		if (!child) {
			struct robust_list_head head = { 0 };

			head.list.next = &head.list;
			if (syscall(SYS_set_robust_list, &head, sizeof(head)))
				_exit(1);
			_exit(0);
		}
		if (waitpid(child, &status, 0) != child ||
		    !WIFEXITED(status) || WEXITSTATUS(status)) {
			fprintf(stderr, "robust-list child %u failed\n", i);
			return 1;
		}
	}
	after = anon_lru_kb();
	printf("robust exit cache: %u children, anon LRU %ld -> %ld kB (%ld kB retained)\n",
	       rounds, before, after, after - before);
	/* Allow small background fluctuations but not one orphaned page per child. */
	return after < 0 || after - before > (long)rounds * 2;
}
