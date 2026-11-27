/* ptrace_regs_abi.c: what a debugger (gdb) reads from a traced process must be what x86-64 Linux gives it, for a 64-bit tracee and for an i386 tracee.
 * gdb decides "64-bit inferior" from PEEKUSER cs == 0x33 (anything else is i386), recognises its own int3 by siginfo si_code == SI_KERNEL, and takes the register layout from the XCR0
 * word the kernel puts at byte 464 of NT_X86_XSTATE.  This program checks exactly those, on the first exec stop and at a SIGSTOP stop:
 *   cs/ss through PEEKUSER, GETREGS and GETREGSET(NT_PRSTATUS): 0x33/0x2b (64-bit tracee), 0x23/0x2b (i386 tracee); SETREGS/POKEUSER of the values just read are accepted and change nothing;
 *   int3: SIGTRAP, si_code SI_KERNEL (0x80), si_addr 0, rip just after the int3; PTRACE_SINGLESTEP: si_code TRAP_TRACE (2), rip + 1;
 *   NT_X86_XSTATE: >= 512 bytes, the word at byte 464 equals this process's XGETBV(0) (same CPU), x87 and SSE bits set.
 * usage: ptrace_regs_abi TRACEE64 [TRACEE32]   -- TRACEE* are builds of this same file: gcc -O1 -static -o ptrace_regs_abi64 ptrace_regs_abi.c ; gcc -m32 -O1 -static -o ptrace_regs_abi32 ptrace_regs_abi.c
 * (the 32-bit one is run only as the tracee).  exit 0 = every check passed; one line per check ("ok" / "FAIL").  The same program passes on native x86-64 Linux. */
#include <errno.h>
#include <elf.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>

extern char marker_int3[];
void child(void);

void child(void)
{
	uint64_t m = (uintptr_t)marker_int3;

	ptrace(PTRACE_TRACEME, 0, 0, 0);
	if (write(3, &m, sizeof(m)) != sizeof(m))
		_exit(90);
	raise(SIGSTOP);
	__asm__ volatile(".globl marker_int3\nmarker_int3:\n\tint3\n\tnop\n\tnop\n");
	_exit(0);
}

#if defined(__x86_64__)
static int failures;
#define CHECK(cond, ...) do { if (cond) printf("ok   "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static int wait_stop(pid_t p, int *sig)
{
	int st;

	if (waitpid(p, &st, 0) != p || !WIFSTOPPED(st))
		return -1;
	*sig = WSTOPSIG(st);
	return 0;
}

static uint64_t xgetbv0(void)
{
	uint32_t lo, hi;

	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	return ((uint64_t)hi << 32) | lo;
}

static long peek(pid_t p, size_t off)
{
	errno = 0;
	return ptrace(PTRACE_PEEKUSER, p, (void *)off, 0);
}

static void regs_checks(pid_t p, const char *when, unsigned long want_cs)
{
	struct user_regs_struct r, r2;
	unsigned char buf[8192];
	struct iovec iov = { buf, sizeof(buf) };
	long rc;

	CHECK(peek(p, offsetof(struct user_regs_struct, cs)) == (long)want_cs, "%s: PEEKUSER cs = 0x%lx (want 0x%lx)", when, (unsigned long)peek(p, offsetof(struct user_regs_struct, cs)), want_cs);
	CHECK(peek(p, offsetof(struct user_regs_struct, ss)) == 0x2b, "%s: PEEKUSER ss = 0x%lx (want 0x2b)", when, (unsigned long)peek(p, offsetof(struct user_regs_struct, ss)));
	memset(&r, 0, sizeof(r));
	CHECK(ptrace(PTRACE_GETREGS, p, 0, &r) == 0 && r.cs == want_cs && r.ss == 0x2b, "%s: GETREGS cs=0x%llx ss=0x%llx", when, (unsigned long long)r.cs, (unsigned long long)r.ss);
	rc = ptrace(PTRACE_GETREGSET, p, (void *)NT_PRSTATUS, &iov);
	if (want_cs == 0x23) {		/* the regset view follows the tracee's ABI: the 68-byte i386 user_regs_struct (cs at 52, ss at 64) */
		uint32_t cs32, ss32;

		memcpy(&cs32, buf + 52, 4);
		memcpy(&ss32, buf + 64, 4);
		CHECK(rc == 0 && iov.iov_len == 68 && cs32 == want_cs && ss32 == 0x2b, "%s: GETREGSET NT_PRSTATUS (i386 view) len=%zu cs=0x%x ss=0x%x", when, iov.iov_len, cs32, ss32);
	} else {
		CHECK(rc == 0 && iov.iov_len == sizeof(r) && ((struct user_regs_struct *)buf)->cs == want_cs && ((struct user_regs_struct *)buf)->ss == 0x2b, "%s: GETREGSET NT_PRSTATUS len=%zu cs=0x%llx", when,
		      iov.iov_len, (unsigned long long)((struct user_regs_struct *)buf)->cs);
	}
	CHECK(ptrace(PTRACE_SETREGS, p, 0, &r) == 0, "%s: SETREGS of the registers just read is accepted (errno %d)", when, errno);
	CHECK(ptrace(PTRACE_POKEUSER, p, (void *)offsetof(struct user_regs_struct, cs), (void *)want_cs) == 0, "%s: POKEUSER cs=0x%lx accepted (errno %d)", when, want_cs, errno);
	CHECK(ptrace(PTRACE_POKEUSER, p, (void *)offsetof(struct user_regs_struct, ss), (void *)0x2b) == 0, "%s: POKEUSER ss=0x2b accepted (errno %d)", when, errno);
	memset(&r2, 0, sizeof(r2));
	ptrace(PTRACE_GETREGS, p, 0, &r2);
	CHECK(r2.cs == r.cs && r2.ss == r.ss && r2.rip == r.rip && r2.rsp == r.rsp && r2.eflags == r.eflags, "%s: registers unchanged by the write-back", when);
	iov.iov_len = sizeof(buf);
	rc = ptrace(PTRACE_GETREGSET, p, (void *)NT_X86_XSTATE, &iov);
	CHECK(rc == 0 && iov.iov_len >= 512, "%s: GETREGSET NT_X86_XSTATE len=%zu", when, iov.iov_len);
	if (rc == 0 && iov.iov_len >= 512) {
		uint64_t xcr0;

		memcpy(&xcr0, buf + 464, 8);
		CHECK(xcr0 == xgetbv0() && (xcr0 & 3) == 3, "%s: XSTATE xcr0 word = 0x%llx (this CPU's XGETBV 0x%llx)", when, (unsigned long long)xcr0, (unsigned long long)xgetbv0());
	}
}

static int run(const char *path, unsigned long want_cs, const char *name)
{
	int pfd[2], sig;
	pid_t p;
	uint64_t marker = 0;
	siginfo_t si;
	struct user_regs_struct r;

	if (pipe(pfd))
		return 1;
	p = fork();
	if (!p) {
		close(pfd[0]);
		if (pfd[1] != 3) {
			dup2(pfd[1], 3);
			close(pfd[1]);
		}
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		execl(path, path, "--child", (char *)0);
		_exit(127);
	}
	close(pfd[1]);
	CHECK(wait_stop(p, &sig) == 0 && sig == SIGTRAP, "%s: exec stop (SIGTRAP)", name);
	regs_checks(p, "exec stop", want_cs);
	ptrace(PTRACE_CONT, p, 0, 0);
	CHECK(wait_stop(p, &sig) == 0 && sig == SIGSTOP, "%s: SIGSTOP stop", name);
	CHECK(read(pfd[0], &marker, sizeof(marker)) == (ssize_t)sizeof(marker), "%s: marker address 0x%llx", name, (unsigned long long)marker);
	regs_checks(p, "SIGSTOP stop", want_cs);
	ptrace(PTRACE_CONT, p, 0, 0);
	CHECK(wait_stop(p, &sig) == 0 && sig == SIGTRAP, "%s: int3 stops with SIGTRAP", name);
	memset(&si, 0, sizeof(si));
	ptrace(PTRACE_GETSIGINFO, p, 0, &si);
	ptrace(PTRACE_GETREGS, p, 0, &r);
	CHECK(si.si_signo == SIGTRAP && si.si_code == 0x80 && si.si_addr == 0, "%s: int3 siginfo si_code=0x%x (want SI_KERNEL 0x80) si_addr=%p (want 0)", name, si.si_code, si.si_addr);
	CHECK(r.rip == (marker) + 1, "%s: rip after int3 = marker+1 (rip 0x%llx marker 0x%llx)", name, (unsigned long long)r.rip, (unsigned long long)marker);
	ptrace(PTRACE_SINGLESTEP, p, 0, 0);
	CHECK(wait_stop(p, &sig) == 0 && sig == SIGTRAP, "%s: single-step stop", name);
	memset(&si, 0, sizeof(si));
	ptrace(PTRACE_GETSIGINFO, p, 0, &si);
	ptrace(PTRACE_GETREGS, p, 0, &r);
	CHECK(si.si_code == 2 && r.rip == (marker) + 2, "%s: step si_code=0x%x (want TRAP_TRACE 2) rip-marker=%lld (want 2)", name, si.si_code,
	      (long long)(r.rip - (marker)));
	ptrace(PTRACE_CONT, p, 0, 0);
	{
		int st;

		CHECK(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0, "%s: tracee exits 0", name);
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--child"))
		child();
	if (argc < 2) {
		fprintf(stderr, "usage: %s TRACEE64 [TRACEE32]\n", argv[0]);
		return 2;
	}
	run(argv[1], 0x33, "x86-64 tracee");
	if (argc > 2)
		run(argv[2], 0x23, "i386 tracee");
	printf("ptrace_regs_abi %s\n", failures ? "FAIL" : "ok");
	return failures != 0;
}
#else
int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--child"))
		child();
	return 2;
}
#endif
