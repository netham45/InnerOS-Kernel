/*
 * execve of a file that is executable but not in any binary format must fail with ENOEXEC (so that shells retry it as a script), not EINVAL.  Regression for
 * the LKL init binfmt handler (arch/lkl/kernel/setup.c lkl_run_init), registered last, answering -EINVAL to every file that is not "/init": the handler search
 * stops at the first answer other than ENOEXEC.  Build -m32/-m64.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void expect_enoexec(const char *what, const unsigned char *data, size_t n)
{
	char path[] = "/tmp/exec-noexec-XXXXXX";
	int fd = mkstemp(path), status;
	pid_t pid;

	if (fd < 0 || (n && write(fd, data, n) != (ssize_t)n)) {
		printf("FAIL %s: cannot create the file\n", what);
		failures++;
		return;
	}
	close(fd);
	chmod(path, 0755);
	pid = fork();
	if (pid == 0) {
		char *args[] = { path, NULL };

		execv(path, args);
		_exit(errno);
	}
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != ENOEXEC) {
		printf("FAIL %s: execve errno %d (status 0x%x), expected ENOEXEC %d\n", what, WEXITSTATUS(status), status, ENOEXEC);
		failures++;
	}
	unlink(path);
}

int main(void)
{
	static const unsigned char text[] = "this is not a program\n";
	static unsigned char elf_stub[64] = { 0x7f, 'E', 'L', 'F' };
	static const unsigned char junk[] = { 0xde, 0xad, 0xbe, 0xef };
	pid_t pid;
	int status;

	expect_enoexec("empty file", NULL, 0);
	expect_enoexec("text file", text, sizeof(text) - 1);
	expect_enoexec("4 junk bytes", junk, sizeof(junk));
	expect_enoexec("ELF magic then zeroes (not a valid header)", elf_stub, sizeof(elf_stub));
	/* the consequence people see: a shell runs a file without #! as a script */
	{
		char path[] = "/tmp/exec-noexec-sh-XXXXXX";
		int fd = mkstemp(path);

		(void)!write(fd, "exit 42\n", 8);
		close(fd);
		chmod(path, 0755);
		pid = fork();
		if (pid == 0) {
			execl("/bin/sh", "sh", "-c", path, (char *)NULL);
			_exit(127);
		}
		waitpid(pid, &status, 0);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 42) {
			printf("FAIL sh -c <script without #!>: status 0x%x, expected exit 42\n", status);
			failures++;
		}
		unlink(path);
	}
	puts(failures ? "exec_noexec FAILED" : "exec_noexec ok");
	return failures != 0;
}
