// SPDX-License-Identifier: GPL-2.0-only
/* One process repeatedly creates, maps, writes, unmaps and closes a memfd.
 * Compare with the same binary on native Linux to isolate inode teardown
 * from external-user process exit during shared-futex stress.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static long mem_free_kb(void)
{
	FILE *file = fopen("/proc/meminfo", "r");
	long free_kb = -1;
	char line[128];

	if (!file)
		return -1;
	if (!fgets(line, sizeof(line), file) ||
	    !fgets(line, sizeof(line), file) ||
	    sscanf(line, "MemFree: %ld kB", &free_kb) != 1)
		free_kb = -1;
	fclose(file);
	return free_kb;
}

int main(int argc, char **argv)
{
	long before, after;
	unsigned int rounds = 1024;
	char *end;

	if (argc > 2)
		return 2;
	if (argc == 2) {
		rounds = strtoul(argv[1], &end, 10);
		if (!rounds || *end || rounds > 65536)
			return 2;
	}
	before = mem_free_kb();
	if (before < 0)
		return 1;
	for (unsigned int i = 0; i < rounds; i++) {
		int fd = (int)syscall(SYS_memfd_create, "lkl-memfd-lifetime", 0);
		unsigned char *view;

		if (fd < 0 || ftruncate(fd, 4096)) {
			perror("memfd");
			return 1;
		}
		view = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (view == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		view[128] = (unsigned char)i;
		if (munmap(view, 4096) || close(fd)) {
			perror("memfd cleanup");
			return 1;
		}
	}
	after = mem_free_kb();
	printf("memfd lifetime: %u cycles, MemFree %ld -> %ld kB (%ld kB retained)\n",
	       rounds, before, after, before - after);
	/* Native file-cache warming can retain about 1 MiB; a page leaked
	 * for each cycle must still fail with the default 1024 rounds. */
	return after < 0 || before - after > (long)(1024 + rounds * 2);
}
