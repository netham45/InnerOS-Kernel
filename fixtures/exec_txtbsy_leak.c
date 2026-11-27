/*
 * No i_writecount leak across exec: after a binary/script has run to completion (and its process is reaped), the file must be writable again, every
 * time.  A leaked write denial (e.g. a second deny_write_access() on top of open_exec()'s, kernel/arch/lkl/kernel/external_files.inc) shows up as a
 * permanent ETXTBSY on every executable that was ever run, which a single creat07/execve04 style check cannot see.  Kinds: this binary (static or
 * dynamic, the build decides; i386 when built -m32), a dynamic /bin/true copy (interpreter path), a #! script.  Build -m32/-m64, static and dynamic.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROUNDS 50
static int failures;

static int copy(const char *src, const char *dst)
{
	char buf[65536];
	ssize_t n;
	int in = open(src, O_RDONLY), out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);

	if (in < 0 || out < 0)
		return -1;
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n)
			return -1;
	close(in);
	if (close(out))
		return -1;
	return chmod(dst, 0755);
}

static void run_and_check(const char *what, const char *src, const char *content)
{
	char path[] = "/tmp/exec-leak-XXXXXX";
	int fd = mkstemp(path), i, status;

	if (fd < 0)
		return;
	close(fd);
	if (content) {
		fd = open(path, O_WRONLY | O_TRUNC);
		if (fd < 0 || write(fd, content, strlen(content)) < 0)
			return;
		close(fd);
		chmod(path, 0755);
	} else if (copy(src, path)) {
		printf("FAIL %s: cannot copy %s\n", what, src);
		failures++;
		return;
	}
	for (i = 0; i < 20; i++) {	/* accumulate: a leak of one per exec adds up */
		pid_t pid = fork();

		if (pid == 0) {
			execl(path, path, "noop", (char *)NULL);
			_exit(100 + errno);
		}
		waitpid(pid, &status, 0);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			printf("FAIL %s: run %d status 0x%x\n", what, i, status);
			failures++;
			break;
		}
	}
	for (i = 0; i < ROUNDS; i++) {
		fd = open(path, O_WRONLY | O_TRUNC);
		if (fd < 0) {
			printf("FAIL %s: open(O_WRONLY|O_TRUNC) round %d after the runs: errno %d (%s): leaked write denial\n", what, i, errno, strerror(errno));
			failures++;
			break;
		}
		close(fd);
	}
	/* and a final exec after the truncation still works only if the file is a valid program; skip: the content was truncated */
	unlink(path);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "noop"))
		return 0;
	run_and_check("this binary", "/proc/self/exe", NULL);
	run_and_check("dynamic /bin/true (interpreter)", "/bin/true", NULL);
	run_and_check("#! script", NULL, "#!/bin/sh\nexit 0\n");
	puts(failures ? "exec_txtbsy_leak FAILED" : "exec_txtbsy_leak ok");
	return failures != 0;
}
