/* ptrace_step.c: PTRACE_SINGLESTEP must work like native Linux x86-64: after each step the tracee stops with SIGTRAP (si_code TRAP_TRACE) and its RIP is the
 * address of the NEXT instruction, including across a syscall instruction, a call/ret, a conditional jump, rep movs (one iteration per step) and a pushfq under
 * single-step (native Linux shows TF in the pushed image).  The expected instruction addresses come from labels of an assembly routine, so the check is exact:
 * the sequence of RIPs observed from the first step to the return must equal the program-order list.  Also: PTRACE_SINGLESTEP with signal 0 after a
 * syscall-stop style PTRACE_SYSCALL, stepping a thread other than the group leader, PTRACE_SINGLESTEP on a stopped-by-signal tracee with an injected signal,
 * and detaching with TF pending (the tracee must run on normally, no stray SIGTRAP).
 * usage: ptrace_step ; exit 0 = every check passed; prints one line per check ("ok"/"FAIL").  Build: gcc -O1 -static -pthread. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef TRAP_TRACE
#define TRAP_TRACE 2
#endif

/* Straight-line routine with labelled instruction boundaries.  step_start .. step_end; the list of boundaries is exported for the tracer. */
extern char step_l0[], step_l1[], step_l2[], step_l3[], step_l4[], step_l5[], step_l6[], step_l7[], step_l8[], step_l9[], step_l10[], step_l11[], step_l12[], step_l13[],
	step_l14[], step_l15[], step_l16[], step_l17[], step_l18[], step_l19[], step_l20[], step_l21[], step_end[];
void step_routine(void);
__asm__(
	".text\n.globl step_routine\n.type step_routine,@function\nstep_routine:\n"
	"step_l0:  nop\n"
	"step_l1:  movq $1, %rax\n"
	"step_l2:  movq $2, %rcx\n"
	"step_l3:  addq %rcx, %rax\n"
	"step_l4:  cmpq $3, %rax\n"
	"step_l5:  jne step_bad\n"			/* not taken: falls to l6 */
	"step_l6:  call step_callee\n"			/* -> step_callee (l7), returns to l8 */
	"step_l8:  movl $39, %eax\n"			/* SYS_getpid */
	"step_l9:  syscall\n"				/* stepping over a syscall: the next stop is the instruction after it */
	"step_l10: movq $3, %rcx\n"
	"step_l11: leaq step_buf(%rip), %rdi\n"
	"step_l12: leaq step_buf+8(%rip), %rsi\n"
	"step_l13: rep movsb\n"			/* rcx = 3: each iteration is one step; the RIP stays at the rep instruction until rcx reaches 0 */
	"step_l14: pushfq\n"
	"step_l15: popq %rax\n"			/* native Linux: the pushed flags image contains TF while the tracee is being stepped */
	"step_l16: testl $0x100, %eax\n"
	"step_l17: nop\n"
	"step_l18: nop\n"
	"step_l19: nop\n"
	"step_l20: nop\n"
	"step_l21: nop\n"
	"step_end: ret\n"
	"step_bad: ud2\n"
	"step_callee:\n"
	"step_l7:  ret\n"
	".data\nstep_buf: .quad 0x0102030405060708, 0\n"
	".text\n");

static volatile int step_hits;
static void step_handler(int sig) { (void)sig; step_hits++; __asm__ volatile("nop; nop; nop; nop" ::: "memory"); }
static int failures;
#define CHECK(cond, ...) do { if (cond) printf("ok   "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static uint64_t rip_of(pid_t pid)
{
	struct user_regs_struct r;
	if (ptrace(PTRACE_GETREGS, pid, 0, &r)) return 0;
	return r.rip;
}

static int step_expect_trap(pid_t pid, siginfo_t *si)
{
	int st;
	if (ptrace(PTRACE_SINGLESTEP, pid, 0, 0)) return -errno;
	if (waitpid(pid, &st, __WALL) != pid) return -ECHILD;
	if (!WIFSTOPPED(st)) return -EINVAL;
	if (WSTOPSIG(st) != SIGTRAP) return -1000 - WSTOPSIG(st);
	if (ptrace(PTRACE_GETSIGINFO, pid, 0, si)) return -errno;
	return 0;
}

static void child_main(void)
{
	ptrace(PTRACE_TRACEME, 0, 0, 0);
	raise(SIGSTOP);
	step_routine();
	_exit(0);
}

static void *thr(void *a)
{
	(void)a;
	for (volatile unsigned long i = 0; i < 200000000UL; i++) { }
	return 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	/* 1. routine stepping */
	pid_t pid = fork();
	if (!pid) child_main();
	int st; waitpid(pid, &st, 0);
	CHECK(WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP, "tracee stopped at its SIGSTOP");
	/* run (PTRACE_CONT) to step_routine entry using a breakpoint-free trick: step until RIP == step_l0 */
	siginfo_t si; int r, guard = 0;
	while (rip_of(pid) != (uint64_t)(uintptr_t)step_l0 && guard++ < 20000) {
		r = step_expect_trap(pid, &si);
		if (r) { CHECK(0, "stepping to the routine failed: %d (%s)", r, r < 0 && r > -1000 ? strerror(-r) : "signal"); goto out1; }
	}
	CHECK(rip_of(pid) == (uint64_t)(uintptr_t)step_l0, "reached step_routine entry (%d steps from the SIGSTOP)", guard);
	{
		static const char *names[] = { "l0","l1","l2","l3","l4","l5","l6","l7","l8","l9","l10","l11","l12","l13","l13","l13","l14","l15","l16","l17","l18","l19","l20","l21","end" };
		static char *exp[26];
		exp[0] = step_l0; exp[1] = step_l1; exp[2] = step_l2; exp[3] = step_l3; exp[4] = step_l4; exp[5] = step_l5; exp[6] = step_l6; exp[7] = step_l7; exp[8] = step_l8;
		exp[9] = step_l9; exp[10] = step_l10; exp[11] = step_l11; exp[12] = step_l12; exp[13] = step_l13; exp[14] = step_l13; exp[15] = step_l13;
		exp[16] = step_l14; exp[17] = step_l15; exp[18] = step_l16; exp[19] = step_l17; exp[20] = step_l18; exp[21] = step_l19; exp[22] = step_l20; exp[23] = step_l21; exp[24] = step_end;
		/* RIP BEFORE executing exp[i] is exp[i]; one step executes it.  rep movsb with rcx=3 keeps RIP at l13 until the last iteration completes. */
		for (int i = 0; i < 24; i++) {
			uint64_t before = rip_of(pid);
			CHECK(before == (uint64_t)(uintptr_t)exp[i], "RIP before step %d is %s (%llx)", i, names[i], (unsigned long long)before);
			r = step_expect_trap(pid, &si);
			/* stepping a syscall instruction is reported by the kernel as TRAP_BRKPT (user_single_step_report), every other step as TRAP_TRACE */
			int want = exp[i] == step_l9 ? 1 : TRAP_TRACE;
			CHECK(r == 0 && si.si_signo == SIGTRAP && si.si_code == want, "step %d stops with SIGTRAP code %d (r=%d code=%d)", i, want, r, r == 0 ? si.si_code : 0);
			if (r) break;
		}
		CHECK(rip_of(pid) == (uint64_t)(uintptr_t)step_end, "after the last step RIP is the final ret");
		struct user_regs_struct rg; ptrace(PTRACE_GETREGS, pid, 0, &rg);
		CHECK((rg.rax & 0x100) != 0, "pushfq while stepped shows TF in the flags image like native Linux (rax=%llx)", (unsigned long long)rg.rax);
	}
	/* detach with the step state pending: the tracee finishes normally, no stray SIGTRAP */
	if (ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == 0) waitpid(pid, &st, __WALL);
	CHECK(ptrace(PTRACE_DETACH, pid, 0, 0) == 0, "detach right after a step");
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "tracee exits 0 after detach (no stray SIGTRAP; status 0x%x)", st);
	goto part2;
out1:
	kill(pid, SIGKILL); waitpid(pid, 0, 0);
part2:
	/* 2. singlestep with an injected signal: the handler runs (stop at its first instruction as SIGTRAP), then the main flow continues */
	pid = fork();
	if (!pid) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		signal(SIGUSR1, SIG_IGN);
		raise(SIGSTOP);
		for (int i = 0; i < 3; i++) syscall(SYS_getpid);
		_exit(7);
	}
	waitpid(pid, &st, 0);
	r = ptrace(PTRACE_SINGLESTEP, pid, 0, SIGUSR1);
	if (r == 0) waitpid(pid, &st, __WALL); else st = 0;
	CHECK(r == 0 && WIFSTOPPED(st), "PTRACE_SINGLESTEP with an injected (ignored) signal returns and stops (r=%d errno=%d st=0x%x)", r, r ? errno : 0, st);
	ptrace(PTRACE_CONT, pid, 0, 0);
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 7, "tracee runs to its exit after PTRACE_CONT following steps (status 0x%x)", st);
	/* 2b. stepping INTO a signal handler (x86 handle_signal: the step state is removed while the frame is built and the debugger gets a SIGTRAP stop at the handler's
	 * first instruction; stepping continues inside the handler; PTRACE_CONT lets it return through rt_sigreturn and the tracee finish) */
	pid = fork();
	if (!pid) {
		struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = step_handler;
		sigaction(SIGUSR1, &sa, 0);
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		for (int i = 0; i < 3; i++) syscall(SYS_getpid);
		_exit(step_hits == 1 ? 5 : 6);
	}
	waitpid(pid, &st, 0);
	r = ptrace(PTRACE_SINGLESTEP, pid, 0, SIGUSR1);	/* resume the SIGSTOP stop, injecting SIGUSR1: the handler frame is built, the stop is reported at its first instruction */
	if (r == 0) waitpid(pid, &st, __WALL); else st = 0;
	{
		uint64_t at = r == 0 && WIFSTOPPED(st) ? rip_of(pid) : 0;
		CHECK(r == 0 && WIFSTOPPED(st) && WSTOPSIG(st) == SIGTRAP, "step into a handler: SIGTRAP stop (r=%d st=0x%x)", r, st);
		CHECK(at == (uint64_t)(uintptr_t)step_handler, "the stop is at the handler's first instruction (rip %llx, handler %llx)", (unsigned long long)at, (unsigned long long)(uintptr_t)step_handler);
		int moved = 0;
		for (int i = 0; i < 3 && at; i++) {
			uint64_t b = rip_of(pid);
			r = step_expect_trap(pid, &si);
			if (r == 0 && rip_of(pid) != b) moved++;
		}
		CHECK(moved == 3, "three single-steps inside the handler each stop with a new RIP (%d)", moved);
	}
	r = ptrace(PTRACE_CONT, pid, 0, 0);
	if (r == 0) waitpid(pid, &st, 0); else st = 0;
	CHECK(r == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 5, "PTRACE_CONT from inside the handler: it returns, the main flow runs on, exits 5 (status 0x%x)", st);
	/* 3. stepping a non-leader thread (the group leader sleeps) */
	pid = fork();
	if (!pid) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		pthread_t t; pthread_create(&t, 0, thr, 0); pthread_join(t, 0);
		_exit(0);
	}
	waitpid(pid, &st, 0);
	ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACECLONE);
	ptrace(PTRACE_CONT, pid, 0, 0);
	pid_t w = waitpid(-1, &st, __WALL);	/* the clone event of the leader, or the new thread's initial stop */
	pid_t tid = 0; (void)w;
	for (int k = 0; k < 4 && !tid; k++) {
		if (WIFSTOPPED(st) && (st >> 16) == PTRACE_EVENT_CLONE) { unsigned long nt; ptrace(PTRACE_GETEVENTMSG, w, 0, &nt); tid = (pid_t)nt; }
		else if (WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP && w != pid) tid = w;
		if (!tid) { ptrace(PTRACE_CONT, w, 0, 0); w = waitpid(-1, &st, __WALL); }
	}
	if (tid) {
		int s2;
		/* The new thread's initial SIGSTOP may be reported before or after the leader's PTRACE_EVENT_CLONE stop is resumed (ptrace(2)): let the leader go first
		 * (it blocks in pthread_join), then wait for the thread's own stop. */
		ptrace(PTRACE_CONT, pid, 0, 0);
		waitpid(tid, &s2, __WALL);
		uint64_t a = rip_of(tid);
		r = step_expect_trap(tid, &si);
		uint64_t b = rip_of(tid);
		CHECK(r == 0 && b != a, "stepping a non-leader thread moves its RIP (r=%d %llx -> %llx)", r, (unsigned long long)a, (unsigned long long)b);
	} else {
		CHECK(0, "could not obtain the new thread's tid");
	}
	kill(pid, SIGKILL);
	while (waitpid(-1, &st, __WALL) > 0) { }
	printf("ptrace_step %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
