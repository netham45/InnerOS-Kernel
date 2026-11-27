/* SPDX-License-Identifier: GPL-2.0 */
/* ELF64 tracer: inspect ELF32 entry/reset, or an ELF32-to-ELF64 regset transition. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(const char *what)
{
	perror(what);
	exit(1);
}

int main(int argc, char **argv)
{
	pid_t child;
	int status, execs = 0, failed = 0;
	int entry_only = argc == 3 && !strcmp(argv[1], "--entry");

	if (argc != 2 && !entry_only) {
		fprintf(stderr, "usage: ia32-trace [--entry] /path/to/entry-or-exec64\n");
		return 2;
	}
	setbuf(stdout, NULL);
	child = fork();
	if (child < 0)
		fail("fork");
	if (!child) {
		if (ptrace(PTRACE_TRACEME, 0, NULL, NULL))
			_exit(101);
		raise(SIGSTOP);
		execl(argv[1 + entry_only], argv[1 + entry_only], (char *)NULL);
		_exit(102);
	}
	if (waitpid(child, &status, 0) != child || !WIFSTOPPED(status))
		fail("initial trace stop");
	if (ptrace(PTRACE_SETOPTIONS, child, NULL,
		(void *)(PTRACE_O_TRACEEXEC | PTRACE_O_EXITKILL)))
		fail("trace options");
	for (int deliver = 0;;) {
		struct user_regs_struct regs;
		unsigned char raw[sizeof(regs)];
		struct iovec io = { .iov_base = raw, .iov_len = sizeof(raw) };

		if (ptrace(PTRACE_CONT, child, NULL, (void *)(long)deliver))
			fail("continue");
		if (waitpid(child, &status, 0) != child)
			fail("wait tracee");
		if (WIFEXITED(status)) {
			printf("ia32 trace exit=%d execs=%d\n", WEXITSTATUS(status), execs);
			return failed || WEXITSTATUS(status) || execs != (entry_only ? 1 : 2);
		}
		if (WIFSIGNALED(status)) {
			printf("ia32 trace killed=%d execs=%d\n", WTERMSIG(status), execs);
			return 1;
		}
		if (!WIFSTOPPED(status))
			fail("unexpected trace status");
		if (ptrace(PTRACE_GETREGS, child, NULL, &regs) ||
		    ptrace(PTRACE_GETREGSET, child, (void *)NT_PRSTATUS, &io))
			fail("read trace registers");
		printf("ia32 trace stop=%d event=%u regbytes=%zu cs=%llx ip=%llx sp=%llx fs=%llx gs=%llx\n",
			WSTOPSIG(status), (unsigned)status >> 16, io.iov_len,
			regs.cs, regs.rip, regs.rsp, regs.fs_base, regs.gs_base);
		deliver = 0;
		if ((unsigned)status >> 16 == PTRACE_EVENT_EXEC) {
			execs++;
			if (io.iov_len != (execs == 1 ? 68 : sizeof(regs))) {
				fprintf(stderr, "FAIL exec regset ABI transition\n");
				failed = 1;
			}
		} else {
			siginfo_t si;
			unsigned long instruction;

			if (ptrace(PTRACE_GETSIGINFO, child, NULL, &si))
				fail("read signal info");
			errno = 0;
			instruction = ptrace(PTRACE_PEEKTEXT, child, (void *)regs.rip, NULL);
			printf("ia32 trace signal code=%d address=%p instruction=%lx peek_errno=%d\n",
				si.si_code, si.si_addr, instruction, errno);
			deliver = WSTOPSIG(status);
		}
	}
}
