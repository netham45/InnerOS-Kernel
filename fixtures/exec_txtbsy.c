/*
 * A running executable cannot be opened for write (ETXTBSY), and a file open for write cannot be executed.  Regression: the stock exec path of this kernel
 * (upstream 6.12) denies nothing, so open/creat/truncate of a running binary succeeded and so did execve of a file somebody was writing.  Build -m32/-m64.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static int copy_self(const char *dst)
{
	char buf[65536];
	ssize_t n;
	int in = open("/proc/self/exe", O_RDONLY), out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);

	if (in < 0 || out < 0)
		return -1;
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n)
			return -1;
	close(in);
	return close(out);
}

int main(int argc, char **argv)
{
	char path[] = "/tmp/exec-txtbsy-XXXXXX";
	int fd, status, p[2];
	pid_t child;

	if (argc > 1 && !strcmp(argv[1], "sleep")) {	/* the running image: tell the parent on stdout, then wait to be killed */
		(void)!write(1, "r", 1);
		alarm(30);	/* never outlive a failed run */
		pause();
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "exited"))	/* only reached when execve of a file open for write wrongly succeeded */
		return 77;
	fd = mkstemp(path);
	if (fd < 0)
		return 1;
	close(fd);
	chmod(path, 0755);	/* mkstemp creates 0600; O_CREAT in copy_self() does not change an existing file's mode */
	if (copy_self(path)) {
		printf("FAIL: copy\n");
		return 1;
	}
	/* 1. a file open for write cannot be executed */
	fd = open(path, O_WRONLY);
	CHECK(fd >= 0, "open for write errno %d", errno);
	if (fd >= 0) {
		char *args[] = { path, "exited", NULL };

		child = fork();
		if (child == 0) {
			execv(path, args);
			_exit(errno == ETXTBSY ? 0 : 100 + errno);
		}
		waitpid(child, &status, 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "execve of a file open for write: child status 0x%x (exit 77 = the exec succeeded, 0 = ETXTBSY, 100+n = errno n)", status);
		close(fd);
	}
	/* 2. a running image cannot be opened/created/truncated for write */
	if (pipe(p))
		return 1;
	child = fork();
	if (child == 0) {
		char *args[] = { path, "sleep", NULL };

		dup2(p[1], 1);
		close(p[0]);
		execv(path, args);
		_exit(127);
	}
	{	/* wait until the child's image is running */
		char ready = 0;
		int tries = 0;

		close(p[1]);
		while (read(p[0], &ready, 1) != 1 && tries++ < 100)
			usleep(100000);
		CHECK(ready == 'r', "child never started");
	}
	fd = open(path, O_WRONLY);
	CHECK(fd < 0 && errno == ETXTBSY, "open(O_WRONLY) of a running executable: fd %d errno %d (want ETXTBSY %d)", fd, errno, ETXTBSY);
	if (fd >= 0)
		close(fd);
	fd = creat(path, 0755);
	CHECK(fd < 0 && errno == ETXTBSY, "creat() of a running executable: fd %d errno %d (want ETXTBSY)", fd, errno);
	if (fd >= 0)
		close(fd);
	CHECK(truncate(path, 0) == -1 && errno == ETXTBSY, "truncate() of a running executable: errno %d (want ETXTBSY)", errno);
	/* the denial is held by the child's mm: a fork keeps it, so does the parent's view */
	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	close(p[0]);
	/* 3. after the image is gone the file is writable again (no leaked denial) */
	fd = open(path, O_WRONLY);
	CHECK(fd >= 0, "open(O_WRONLY) after the process exited: errno %d (leaked denial)", errno);
	if (fd >= 0)
		close(fd);
	/* 4. a failed exec leaves no denial behind either: a text file is not executable, ENOEXEC, and stays writable */
	{
		char text[] = "/tmp/exec-txtbsy-text-XXXXXX";
		int tfd = mkstemp(text);
		pid_t pid;

		(void)!write(tfd, "plain text\n", 11);
		close(tfd);
		chmod(text, 0755);
		pid = fork();
		if (pid == 0) {
			char *args[] = { text, NULL };

			execv(text, args);
			_exit(errno);
		}
		waitpid(pid, &status, 0);
		fd = open(text, O_WRONLY);
		CHECK(fd >= 0, "open(O_WRONLY) after a failed exec: errno %d (leaked denial)", errno);
		if (fd >= 0)
			close(fd);
		unlink(text);
	}
	unlink(path);
	puts(failures ? "exec_txtbsy FAILED" : "exec_txtbsy ok");
	return failures != 0;
}
