/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <asm/ldt.h>
#include <sys/syscall.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(__i386__)
#error Build this fixture with an i386 Linux compiler
#endif

static volatile sig_atomic_t delivered;
static volatile sig_atomic_t bad_signal;
static volatile sig_atomic_t native_gs_sigreturn;
static _Thread_local unsigned tls_value;
static pthread_barrier_t barrier;
static uintptr_t thread_pointer[4];
static unsigned short gs_selector[4];

static void fail(const char *what)
{
	perror(what);
	exit(1);
}

static void require(int condition, const char *what)
{
	if (!condition) {
		fprintf(stderr, "FAIL: %s\n", what);
		exit(1);
	}
}

static void handler(int signo, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;
	if (signo != SIGUSR1 || info->si_signo != SIGUSR1 ||
	    (uc->uc_mcontext.gregs[REG_CS] & 3) != 3)
		bad_signal = 1;
	delivered++;
	if (native_gs_sigreturn)
		uc->uc_mcontext.gregs[REG_GS] = 0x1b; /* native flat GS: Wine's get_gs() */
}

static void signals(void)
{
	struct sigaction sa = { .sa_sigaction = handler,
		.sa_flags = SA_SIGINFO | SA_ONSTACK };
	stack_t stack = { .ss_size = 64 * 1024 };
	stack.ss_sp = malloc(stack.ss_size);
	if (!stack.ss_sp || sigaltstack(&stack, NULL) ||
	    sigaction(SIGUSR1, &sa, NULL))
		fail("signal setup");
	for (int i = 0; i < 100; i++)
		if (raise(SIGUSR1))
			fail("raise");
	require(delivered == 100 && !bad_signal, "ia32 signal frames/rt_sigreturn");
	stack.ss_flags = SS_DISABLE;
	if (sigaltstack(&stack, NULL))
		fail("disable altstack");
	free(stack.ss_sp);
	puts("ia32 signals PASS");
}

static void native_gs_signal(void)
{
	uintptr_t tls = (uintptr_t)__builtin_thread_pointer();
	unsigned short gs;

	native_gs_sigreturn = 1;
	signals();
	__asm__ volatile("movw %%gs,%0" : "=rm"(gs));
	require(gs == 0x1b && (uintptr_t)__builtin_thread_pointer() == tls,
		"i386 sigreturn restores native flat GS without losing TLS base");
	puts("ia32 native GS sigreturn PASS");
}

static void wine_fs(unsigned id)
{
	unsigned marker = 0xc0010000 + id, observed;
	unsigned short saved, selector = ((16 + id) << 3) | 7;
	struct user_desc desc = {
		.entry_number = 16 + id,
		.base_addr = (uintptr_t)&marker,
		.limit = 0xfffff, .seg_32bit = 1, .limit_in_pages = 1,
		.useable = 1,
	};
	__asm__ volatile("movw %%fs,%0" : "=rm"(saved));
	require(syscall(SYS_modify_ldt, 0x11, &desc, sizeof(desc)) == 0,
		"Wine i386 modify_ldt TEB setup");
	__asm__ volatile("movw %0,%%fs" :: "rm"(selector) : "memory");
	for (int i = 0; i < 100; i++) {
		(void)getpid();
		__asm__ volatile("movl %%fs:0,%0" : "=r"(observed));
		require(observed == marker, "Wine i386 fs TEB survives syscalls");
	}
	__asm__ volatile("movw %0,%%fs" :: "rm"(saved) : "memory");
}
static void *thread(void *arg)
{
	unsigned id = (uintptr_t)arg;
	tls_value = 0x1000 + id;
	errno = 100 + id;

	thread_pointer[id] = (uintptr_t)__builtin_thread_pointer();
	__asm__ volatile("movw %%gs,%0" : "=rm"(gs_selector[id]));
	pthread_barrier_wait(&barrier);
	for (int i = 0; i < 1000; i++) {
		if (tls_value != 0x1000 + id || errno != (int)(100 + id))
			return (void *)1;
		(void)getpid();
	}
	wine_fs(id);
	return NULL;
}

static void threads(void)
{
	pthread_t tids[4];
	int error = pthread_barrier_init(&barrier, NULL, 4);
	require(error == 0, "barrier init");
	for (uintptr_t i = 0; i < 4; i++)
		require(pthread_create(&tids[i], NULL, thread, (void *)i) == 0,
			"pthread_create/compat CLONE_SETTLS");
	for (unsigned i = 0; i < 4; i++) {
		void *result;
		require(pthread_join(tids[i], &result) == 0 && !result,
			"per-thread gs TLS isolation");
		for (unsigned j = 0; j < i; j++)
			require(thread_pointer[i] != thread_pointer[j], "distinct TLS bases");
		printf("ia32 thread %u gs=%#x base=%#lx\n", i,
			gs_selector[i], (unsigned long)thread_pointer[i]);
	}
	pthread_barrier_destroy(&barrier);
	puts("ia32 threads PASS");
}

static void fork_exec(const char *self)
{
	pid_t child;
	int status = 0;
	tls_value = 0x1234abcd;
	child = fork();
	if (child < 0)
		fail("fork");
	if (!child) {
		if (tls_value != 0x1234abcd)
			_exit(41);
		execl(self, self, "exec-child", NULL);
		perror("compat child execve");
		_exit(42);
	}
	{
		pid_t waited = waitpid(child, &status, 0);
		if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status))
			fprintf(stderr, "compat fork waited=%ld child=%ld status=%#x errno=%d\n",
				(long)waited, (long)child, status, errno);
		require(waited == child && WIFEXITED(status) &&
			WEXITSTATUS(status) == 0, "fork TLS inheritance and execve");
	}
	require(tls_value == 0x1234abcd, "parent TLS survives child exec");
	puts("ia32 fork+exec PASS");
}

static void tracing(void)
{
	pid_t child = fork();
	int status, saw_getpid = 0;
	struct user_regs_struct regs;
	if (child < 0)
		fail("ptrace fork");
	if (!child) {
		if (ptrace(PTRACE_TRACEME, 0, NULL, NULL))
			_exit(51);
		raise(SIGSTOP);
		__asm__ volatile("int $0x80" : "=a"(status) : "0"(20) : "memory");
		_exit(status > 0 ? 0 : 52);
	}
	require(waitpid(child, &status, 0) == child && WIFSTOPPED(status),
		"compat trace initial stop");
	if (ptrace(PTRACE_SETOPTIONS, child, NULL, (void *)PTRACE_O_TRACESYSGOOD))
		fail("ptrace options");
	for (;;) {
		if (ptrace(PTRACE_SYSCALL, child, NULL, NULL))
			fail("ptrace syscall");
		require(waitpid(child, &status, 0) == child, "trace wait");
		if (WIFEXITED(status)) {
			require(WEXITSTATUS(status) == 0, "trace child exit");
			break;
		}
		require(WIFSTOPPED(status) && WSTOPSIG(status) == (SIGTRAP | 0x80),
			"compat syscall stop");
		if (ptrace(PTRACE_GETREGS, child, NULL, &regs))
			fail("compat GETREGS");
		if (ptrace(PTRACE_SETREGS, child, NULL, &regs))
			fail("compat SETREGS round trip");
		if (regs.orig_eax == 20) {
			require((regs.xcs & 3) == 3, "compat trace selector");
			struct user_desc tls, check;
			void *slot = (void *)(uintptr_t)((unsigned)regs.xgs >> 3);
			if (ptrace(PTRACE_GET_THREAD_AREA, child, slot, &tls))
				fail("compat GET_THREAD_AREA");
			require(tls.base_addr != 0 && tls.limit == 0xfffff,
				"compat ptrace TLS descriptor");
			if (ptrace(PTRACE_SET_THREAD_AREA, child, slot, &tls) ||
			    ptrace(PTRACE_GET_THREAD_AREA, child, slot, &check))
				fail("compat SET_THREAD_AREA");
			require(!memcmp(&tls, &check, sizeof(tls)),
				"compat ptrace TLS round trip");
			saw_getpid = 1;
		}
	}
	require(saw_getpid, "ptrace observes ia32 syscall number 20");
	puts("ia32 ptrace PASS");
}

/* Enter exec with a live Wine-style LDT FS; the raw ELF32 entry must see FS0. */
static void exec_entry(const char *path)
{
	unsigned marker = 0x32eecafe;
	unsigned short selector = (16 << 3) | 7;
	struct user_desc desc = {
		.entry_number = 16, .base_addr = (uintptr_t)&marker,
		.limit = 0xfff, .seg_32bit = 1,
	};
	require(syscall(SYS_modify_ldt, 0x11, &desc, sizeof(desc)) == 0,
		"exec parent LDT FS setup");
	__asm__ volatile("movw %0,%%fs" :: "rm"(selector) : "memory");
	execl(path, path, (char *)NULL);
	fail("exec raw ELF32 entry");
}

/* Run on the dynamically linked fixture so glibc exposes the ELF32 vDSO
 * in its loader namespace. Test both clock widths and the syscall fallback. */
static void vdso_clock(void)
{
	struct { int64_t sec, nsec; } ts64;
	struct timeval tv;
	struct timespec before, now, after;
	time_t t;
	void *vdso = dlopen("linux-gate.so.1", RTLD_LAZY | RTLD_NOLOAD);
	require(vdso != NULL, "i386 vDSO loader handle");
	int (*clock32)(clockid_t, struct timespec *) =
		dlvsym(vdso, "__vdso_clock_gettime", "LINUX_2.6");
	int (*clock64)(clockid_t, void *) =
		dlvsym(vdso, "__vdso_clock_gettime64", "LINUX_2.6");
	int (*gtod)(struct timeval *, void *) =
		dlvsym(vdso, "__vdso_gettimeofday", "LINUX_2.6");
	time_t (*vdso_time)(time_t *) =
		dlvsym(vdso, "__vdso_time", "LINUX_2.6");
	require(clock32 && clock64 && gtod && vdso_time, "versioned i386 vDSO clocks");
	require(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &before) == 0 &&
		clock32(CLOCK_MONOTONIC, &now) == 0 &&
		clock64(CLOCK_MONOTONIC, &ts64) == 0 &&
		syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &after) == 0,
		"i386 vDSO monotonic clocks");
	int64_t b = (int64_t)before.tv_sec * 1000000000 + before.tv_nsec;
	int64_t n = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
	int64_t w = ts64.sec * 1000000000 + ts64.nsec;
	int64_t a = (int64_t)after.tv_sec * 1000000000 + after.tv_nsec;
	require(b <= n && n <= w && w <= a, "both vDSO time widths agree with Linux");
	require(gtod(&tv, NULL) == 0 && tv.tv_usec >= 0 && tv.tv_usec < 1000000,
		"i386 vDSO gettimeofday");
	time_t ret = vdso_time(&t);
	require(ret == t && t >= tv.tv_sec, "i386 vDSO time");
	require(clock32(CLOCK_THREAD_CPUTIME_ID, &now) == 0 &&
		clock64(CLOCK_THREAD_CPUTIME_ID, &ts64) == 0 &&
		clock32(-1, &now) == -EINVAL, "i386 vDSO syscall fallback");
	dlclose(vdso);
	puts("ia32 vDSO clocks PASS");
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "exec-entry")) {
		exec_entry(argv[2]);
		return 1;
	}
	if (argc == 2 && !strcmp(argv[1], "exec-child")) {
		require(tls_value == 0, "exec resets TLS");
		puts("ia32 exec child hello");
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "hello")) {
		puts("ia32 dynamic hello");
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "vdso-clock")) {
		vdso_clock();
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "native-gs-sigreturn")) {
		native_gs_signal();
		return 0;
	}
	require(sizeof(void *) == 4, "ELF32 process");
	require(getauxval(AT_SYSINFO) != 0 && getauxval(AT_SYSINFO_EHDR) != 0,
		"compat AT_SYSINFO and AT_SYSINFO_EHDR");
	signals();
	threads();
	if (argc == 2 && !strcmp(argv[1], "fork-stress")) {
		for (unsigned i = 0; i < 256; i++)
			fork_exec(argv[0]);
		puts("ia32 fork stress PASS (256 children)");
		return 0;
	}
	fork_exec(argv[0]);
	tracing();
	errno = 0;
	void *p = mmap((void *)0xfffff000u, 8192, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	require(p == MAP_FAILED && (errno == ENOMEM || errno == EINVAL),
		"mapping cannot wrap the compat address ceiling");
	puts("ia32 process PASS");
	return 0;
}
