/*
 * Native FreeBSD 11 user-memory fragmentation experiment (no wiring).
 * Usage: memory_movable --mib N --stride N --keep N --status-file PATH
 *                       --pid-file PATH
 * MiB is binary; stride/keep count pages, including a final partial stride.
 * Require absent, distinct output paths. PID is published before preparation;
 * JSON is published only when ready. Both are removed on orderly shutdown.
 *
 * One private anonymous mmap, no fork, no mlock, no kernel fixture. Write every
 * page, then MADV_FREE each stride's suffix and write its retained prefix again.
 * Keep all virtual addresses mapped: per-stride munmap would create O(strides)
 * map entries. FreeBSD 11 vm_map_madvise(MADV_FREE) does not clip map entries.
 * vm_object_madvise cleans/deactivates single-mapping anonymous pages and drops
 * their swap backing, permitting reclamation without I/O; it does NOT guarantee
 * immediate physical release. Never access discarded pages after advice.
 *
 * Official source (both initial and final FreeBSD 11 release branches):
 * https://github.com/freebsd/freebsd-src/blob/releng/11.0/sys/vm/vm_object.c
 * https://github.com/freebsd/freebsd-src/blob/releng/11.4/sys/vm/vm_object.c
 * https://github.com/freebsd/freebsd-src/blob/releng/11.4/sys/vm/vm_map.c
 * https://github.com/freebsd/freebsd-src/blob/releng/11.4/lib/libc/sys/madvise.2
 * https://github.com/freebsd/freebsd-src/blob/releng/11.4/lib/libc/sys/mincore.2
 *
 * This creates a VIRTUAL pattern, not proven physical fragmentation: allocation
 * order, physical placement, superpage reservations and reclamation are kernel
 * policy. Retained pages are touched and unwired, potentially movable/pageable;
 * they may be swapped or reclaimed while sleeping. There is no keepalive loop.
 * mincore counts are non-atomic snapshots, not physical addresses or a promise
 * of continuing residency. Later FreeBSD 11 defaults vm.mincore_mapped to 1:
 * INCORE then observes process mappings, not all object-resident pages. Report
 * that sysctl, or null plus its errno if unavailable; never relabel as free RAM.
 * MADV_FREE/mincore failures are fatal: there is no alternative mechanism.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;

static void
stop(int signo)
{
	(void)signo;
	stopping = 1;
}

static int
number(const char *text, size_t *value)
{
	const char *p;
	uintmax_t n;
	char *end;

	if (*text == '\0')
		return (-1);
	for (p = text; *p != '\0'; p++)
		if (*p < '0' || *p > '9')
			return (-1);
	errno = 0;
	n = strtoumax(text, &end, 10);
	if (errno != 0 || *end != '\0' || n > SIZE_MAX)
		return (-1);
	*value = (size_t)n;
	return (0);
}

static int
absent(const char *path)
{
	struct stat sb;

	if (lstat(path, &sb) == 0) {
		errno = EEXIST;
		return (-1);
	}
	return (errno == ENOENT ? 0 : -1);
}

/* Same-directory rename exposes only a complete, closed file. */
static int
publish(const char *path, const char *data, size_t length)
{
	char temporary[PATH_MAX];
	size_t done;
	ssize_t n;
	int fd, error, count;

	count = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
	if (count < 0 || (size_t)count >= sizeof(temporary)) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	fd = mkstemp(temporary);
	if (fd == -1)
		return (-1);
	for (done = 0; done < length;) {
		n = write(fd, data + done, length - done);
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (n == 0)
				errno = EIO;
			goto fail;
		}
		done += (size_t)n;
	}
	if (close(fd) == -1) {
		fd = -1;
		goto fail;
	}
	fd = -1;
	if (rename(temporary, path) == -1)
		goto fail;
	return (0);
fail:
	error = errno;
	if (fd != -1)
		(void)close(fd);
	(void)unlink(temporary);
	errno = error;
	return (-1);
}

int
main(int argc, char **argv)
{
	static const struct option options[] = {
		{ "mib", required_argument, NULL, 'm' },
		{ "stride", required_argument, NULL, 's' },
		{ "keep", required_argument, NULL, 'k' },
		{ "status-file", required_argument, NULL, 'o' },
		{ "pid-file", required_argument, NULL, 'p' },
		{ NULL, 0, NULL, 0 }
	};
	struct sigaction action;
	sigset_t signals, previous, waiting;
	char buffer[2048], vector[4096], mapped_text[32];
	const char *status_path = NULL, *pid_path = NULL, *operation;
	unsigned char *memory = MAP_FAILED;
	volatile unsigned char *touch;
	size_t mib = 0, stride = 0, keep = 0, bytes = 0, pages, page_size;
	size_t base, run, retained = 0, i, chunk, incore = 0;
	size_t retained_incore = 0, discarded_incore = 0, super = 0, size;
	long native_page_size;
	unsigned seen = 0, bit;
	int option, length, mapped = 0, mapped_errno = 0, result = 1;
	int pid_written = 0, status_written = 0;

	opterr = 0;
	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case 'm': bit = 1; break;
		case 's': bit = 2; break;
		case 'k': bit = 4; break;
		case 'o': bit = 8; break;
		case 'p': bit = 16; break;
		default: goto usage;
		}
		if ((seen & bit) != 0)
			goto usage;
		seen |= bit;
		switch (option) {
		case 'm': if (number(optarg, &mib) != 0) goto usage; break;
		case 's': if (number(optarg, &stride) != 0) goto usage; break;
		case 'k': if (number(optarg, &keep) != 0) goto usage; break;
		case 'o': status_path = optarg; break;
		case 'p': pid_path = optarg; break;
		}
	}
	if (seen != 31 || optind != argc || mib == 0 || stride == 0 ||
	    keep > stride || *status_path == '\0' || *pid_path == '\0' ||
	    strcmp(status_path, pid_path) == 0 ||
	    mib > (size_t)PTRDIFF_MAX / (1024 * 1024))
		goto usage;
	bytes = mib * (1024 * 1024);
	operation = "page size";
	native_page_size = sysconf(_SC_PAGESIZE);
	if (native_page_size <= 0) {
		errno = EINVAL;
		goto fail;
	}
	page_size = (size_t)native_page_size;
	if (bytes % page_size != 0)
		goto usage;
	pages = bytes / page_size;
	operation = "output paths must be absent";
	if (absent(status_path) == -1 || absent(pid_path) == -1)
		goto fail;

	memset(&action, 0, sizeof(action));
	action.sa_handler = stop;
	sigemptyset(&action.sa_mask);
	operation = "sigaction";
	if (sigaction(SIGTERM, &action, NULL) == -1 ||
	    sigaction(SIGINT, &action, NULL) == -1)
		goto fail;
	length = snprintf(buffer, sizeof(buffer), "%jd\n", (intmax_t)getpid());
	operation = "publish PID";
	if (length < 0 || (size_t)length >= sizeof(buffer)) {
		errno = EOVERFLOW;
		goto fail;
	}
	if (publish(pid_path, buffer, (size_t)length) == -1)
		goto fail;
	pid_written = 1;
	if (stopping)
		goto cancelled;

	operation = "mmap";
	memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	if (memory == MAP_FAILED)
		goto fail;
	touch = memory;
	for (i = 0; i < pages; i++) {
		if (stopping)
			goto cancelled;
		touch[i * page_size] = 0xa5;
	}
	for (base = 0; base < pages; base += run) {
		if (stopping)
			goto cancelled;
		run = pages - base < stride ? pages - base : stride;
		operation = "madvise(MADV_FREE)";
		if (run > keep && madvise(memory + (base + keep) * page_size,
		    (run - keep) * page_size, MADV_FREE) == -1)
			goto fail;
	}
	/* Re-touch survivors after all advice; never fault discarded pages back. */
	for (base = 0; base < pages; base += run) {
		run = pages - base < stride ? pages - base : stride;
		for (i = 0; i < run && i < keep; i++) {
			if (stopping)
				goto cancelled;
			touch[(base + i) * page_size] = 0x5a;
			retained++;
		}
	}

	size = sizeof(mapped);
	if (sysctlbyname("vm.mincore_mapped", &mapped, &size, NULL, 0) == -1) {
		mapped_errno = errno;
		(void)snprintf(mapped_text, sizeof(mapped_text), "null");
	} else {
		(void)snprintf(mapped_text, sizeof(mapped_text), "%d", mapped);
	}
	operation = "mincore";
	for (base = 0; base < pages; base += chunk) {
		if (stopping)
			goto cancelled;
		chunk = pages - base < sizeof(vector) ? pages - base : sizeof(vector);
		if (mincore(memory + base * page_size, chunk * page_size, vector) == -1)
			goto fail;
		for (i = 0; i < chunk; i++) {
			if ((vector[i] & MINCORE_INCORE) != 0) {
				incore++;
				if ((base + i) % stride < keep)
					retained_incore++;
				else
					discarded_incore++;
			}
			if ((vector[i] & MINCORE_SUPER) != 0)
				super++;
		}
	}

	/* Block/check/sigsuspend avoids losing a stop between the check and sleep. */
	sigemptyset(&signals);
	sigaddset(&signals, SIGTERM);
	sigaddset(&signals, SIGINT);
	operation = "sigprocmask";
	if (sigprocmask(SIG_BLOCK, &signals, &previous) == -1)
		goto fail;
	waiting = previous;
	sigdelset(&waiting, SIGTERM);
	sigdelset(&waiting, SIGINT);
	if (stopping)
		goto cancelled;
	length = snprintf(buffer, sizeof(buffer),
	    "{\"pid\":%jd,\"mib\":%zu,\"page_size\":%zu,\"stride\":%zu,"
	    "\"keep\":%zu,\"touched_pages\":%zu,\"retained_pages\":%zu,"
	    "\"mechanism\":\"MADV_FREE\",\"advised_pages\":%zu,"
	    "\"mincore_incore_pages\":%zu,\"mincore_retained_incore_pages\":%zu,"
	    "\"mincore_discarded_incore_pages\":%zu,\"mincore_super_pages\":%zu,"
	    "\"mincore_mapped\":%s,\"mincore_mapped_errno\":%d}\n",
	    (intmax_t)getpid(), mib, page_size, stride, keep, pages, retained,
	    pages - retained, incore, retained_incore, discarded_incore, super,
	    mapped_text, mapped_errno);
	operation = "publish status";
	if (length < 0 || (size_t)length >= sizeof(buffer)) {
		errno = EOVERFLOW;
		goto fail;
	}
	if (publish(status_path, buffer, (size_t)length) == -1)
		goto fail;
	status_written = 1;
	while (!stopping)
		(void)sigsuspend(&waiting);
cancelled:
	result = 0;
	goto cleanup;
fail:
	fprintf(stderr, "memory_movable: %s: %s\n", operation, strerror(errno));
cleanup:
	if (status_written && unlink(status_path) == -1) {
		perror("memory_movable: remove status");
		result = 1;
	}
	if (memory != MAP_FAILED && munmap(memory, bytes) == -1) {
		perror("memory_movable: munmap");
		result = 1;
	}
	if (pid_written && unlink(pid_path) == -1) {
		perror("memory_movable: remove PID");
		result = 1;
	}
	return (result);
usage:
	fprintf(stderr, "usage: memory_movable --mib N --stride N --keep N "
	    "--status-file PATH --pid-file PATH\n"
	    "N is decimal; mib/stride > 0, 0 <= keep <= stride; "
	    "output paths must be absent\n");
	return (2);
}
