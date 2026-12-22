/*
 * Per-task FPU/AVX image and fork under fragmented memory (kernel/arch/lkl/kernel/ext_user/xstate.c).
 *
 *   xstate_fork state        ymm0-15, MXCSR, FCW and an x87 register across fork, clone, signal frames (read and modified),
 *                            a context-switch storm, exec reset, ptrace get/set and the NT_X86_XSTATE core note.
 *   xstate_fork frag [N F]   fill RAM with alternating pipe pages, free every other one (no free 32 KiB block stays apart
 *                            from a small rest, and pipe pages cannot be compacted), then hold N threads and run F forks.
 *                            Root only; meant for a throwaway guest whose thread caps allow N (LKL: lkl_thread_cap=).
 *                            "state" takes one case name to run only that one.
 *   xstate_fork failfork     force the image allocation (and one later in the same fork) to fail: fork returns ENOMEM and
 *                            nothing stays allocated.  Needs a test kernel with CONFIG_DEBUG_FS, CONFIG_SLUB_DEBUG
 *                            (/proc/slabinfo), CONFIG_FAILSLAB, CONFIG_FAULT_INJECTION_DEBUG_FS and
 *                            CONFIG_FAULT_INJECTION_STACKTRACE_FILTER; root only.
 *
 * Runs on any x86-64 Linux with AVX ("state" is also the native control).  One JSON line per case; exit 0 = all passed.
 */
#define _GNU_SOURCE
#include <cpuid.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define XSAVE_YMMH 576		/* standard-format offset of the AVX component */

struct fpimg {
	uint8_t ymm[16][32];
	uint32_t mxcsr;
	uint16_t fcw, pad;
	double st0;
};

static int failures;

static void report(const char *name, int ok, long detail)
{
	printf("{\"fixture\":\"xstate_fork\",\"case\":\"%s\",\"ok\":%s,\"detail\":%ld}\n", name, ok ? "true" : "false", detail);
	fflush(stdout);
	failures += !ok;
}

static void make_image(struct fpimg *img, uint64_t seed)
{
	uint64_t x = seed * 0x9e3779b97f4a7c15ULL + 1;
	uint8_t *p = &img->ymm[0][0];

	memset(img, 0, sizeof(*img));
	for (unsigned int i = 0; i < sizeof(img->ymm); i++) {
		x ^= x << 13, x ^= x >> 7, x ^= x << 17;
		p[i] = x >> 32;
	}
	img->mxcsr = 0x1f80 | (uint32_t)(seed & 3) << 13;	/* rounding control */
	img->fcw = 0x037f | (uint16_t)((seed >> 2 & 3) << 10);
	img->st0 = (double)seed + 0.25;
}

static int same_image(const struct fpimg *a, const struct fpimg *b)
{
	return !memcmp(a->ymm, b->ymm, sizeof(a->ymm)) && a->mxcsr == b->mxcsr && a->fcw == b->fcw && a->st0 == b->st0;
}

#define YMM16 "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15"
#define LOAD_FP \
	"fninit\n\t" \
	"fldl %c[st](%[in])\n\t" \
	"fldcw %c[cw](%[in])\n\t" \
	"ldmxcsr %c[mx](%[in])\n\t" \
	".irp n," YMM16 "\n\tvmovdqu \\n*32(%[in]), %%ymm\\n\n\t.endr\n\t"
#define STORE_FP(o) \
	".irp n," YMM16 "\n\tvmovdqu %%ymm\\n, \\n*32(%[" o "])\n\t.endr\n\t" \
	"stmxcsr %c[mx](%[" o "])\n\t" \
	"fnstcw %c[cw](%[" o "])\n\t" \
	"fstpl %c[st](%[" o "])\n\t" \
	"fninit\n\t"
#define FP_OFFSETS [st] "i" (offsetof(struct fpimg, st0)), [cw] "i" (offsetof(struct fpimg, fcw)), [mx] "i" (offsetof(struct fpimg, mxcsr))
#define FP_CLOBBERS "rcx", "r11", "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", \
	"xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)"

/* Load @in into the registers, make one raw system call, store the registers into @out.  No C code in between. */
static long fp_syscall(const struct fpimg *in, struct fpimg *out, long nr, long a, long b, long c)
{
	static const uint32_t mxcsr_default = 0x1f80;
	long ret;

	__asm__ volatile(LOAD_FP "syscall\n\t" STORE_FP("out") "ldmxcsr %[def]\n\t"
			 : "=a" (ret)
			 : "a" (nr), "D" (a), "S" (b), "d" (c), [in] "r" (in), [out] "r" (out), [def] "m" (mxcsr_default), FP_OFFSETS
			 : FP_CLOBBERS);
	return ret;
}

/* The same with a user-space spin in place of the call: only preemption and host context switches happen meanwhile. */
static void fp_spin(const struct fpimg *in, struct fpimg *out, long loops)
{
	static const uint32_t mxcsr_default = 0x1f80;

	__asm__ volatile(LOAD_FP "1:\n\tpause\n\tdec %[n]\n\tjnz 1b\n\t" STORE_FP("out") "ldmxcsr %[def]\n\t"
			 : [n] "+r" (loops)
			 : [in] "r" (in), [out] "r" (out), [def] "m" (mxcsr_default), FP_OFFSETS
			 : FP_CLOBBERS);
}

/* A raw thread clone: the child starts with the registers of the call, stores them into @child_out and exits. */
static long fp_clone(const struct fpimg *in, struct fpimg *out, struct fpimg *child_out, volatile int *tid, void *stack_top)
{
	static const uint32_t mxcsr_default = 0x1f80;
	long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
		     CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
	register long r10 __asm__("r10") = (long)tid;
	register long r8 __asm__("r8") = 0;
	long ret;

	__asm__ volatile(LOAD_FP "syscall\n\t"
			 "test %%rax, %%rax\n\t"
			 "jnz 2f\n\t"
			 STORE_FP("cout")
			 "mov $60, %%eax\n\t"
			 "xor %%edi, %%edi\n\t"
			 "syscall\n\t"
			 "2:\n\t" STORE_FP("out") "ldmxcsr %[def]\n\t"
			 : "=a" (ret)
			 : "a" ((long)SYS_clone), "D" (flags), "S" (stack_top), "d" (tid), "r" (r10), "r" (r8), [in] "r" (in), [out] "r" (out),
			   [cout] "r" (child_out), [def] "m" (mxcsr_default), FP_OFFSETS
			 : FP_CLOBBERS);
	return ret;
}

static int wait_status(pid_t pid)
{
	int status;

	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	return status;
}

static void test_fork(void)
{
	static struct fpimg in, out;
	long bad = 0;

	for (int i = 0; i < 200; i++) {
		make_image(&in, 1000 + i);
		long pid = fp_syscall(&in, &out, SYS_fork, 0, 0, 0);

		if (!pid)
			_exit(!same_image(&in, &out));
		bad += pid < 0 || !same_image(&in, &out) || wait_status(pid) != 0;
	}
	report("fork", !bad, bad);
}

static void test_clone(void)
{
	static struct fpimg in, out, child;
	static char stack[65536] __attribute__((aligned(16)));
	static volatile int tid;
	long bad = 0;

	for (int i = 0; i < 200; i++) {
		make_image(&in, 2000 + i);
		memset(&child, 0, sizeof(child));
		long ret = fp_clone(&in, &out, &child, &tid, stack + sizeof(stack));

		while (tid)		/* cleared by the kernel when the thread is gone */
			sched_yield();
		bad += ret <= 0 || !same_image(&in, &out) || !same_image(&in, &child);
	}
	report("clone-thread", !bad, bad);
}

/* Signal frames. */
static const struct fpimg *volatile sig_expect;
static volatile int sig_bad, sig_seen, sig_modify;

static void clobber_fp(void)
{
	static struct fpimg junk, out;

	make_image(&junk, 0xdead);
	fp_spin(&junk, &out, 1);
}

static void on_usr1(int sig, siginfo_t *info, void *ucp)
{
	uint32_t mxcsr;
	ucontext_t *uc = ucp;
	uint8_t *fp = (uint8_t *)uc->uc_mcontext.fpregs;
	const struct fpimg *want = sig_expect;
	uint32_t magic;

	(void)sig;
	(void)info;
	__asm__ volatile("stmxcsr %0" : "=m" (mxcsr));
	if (mxcsr != 0x1f80 || !fp) {		/* a handler starts with the initial FPU state */
		sig_bad |= 1;
		return;
	}
	memcpy(&magic, fp + 464, sizeof(magic));
	if (magic != 0x46505853 || memcmp(fp + 24, &want->mxcsr, 4))
		sig_bad |= 2;
	for (int i = 0; i < 16; i++)
		if (memcmp(fp + 160 + 16 * i, want->ymm[i], 16) || memcmp(fp + XSAVE_YMMH + 16 * i, want->ymm[i] + 16, 16))
			sig_bad |= 4;
	if (sig_modify) {
		fp[160 + 16 * 3] ^= 0xff;		/* xmm3 */
		fp[XSAVE_YMMH + 16 * 7] ^= 0xff;	/* ymm7 high */
	}
	clobber_fp();
	sig_seen++;
}

static void test_signal(void)
{
	static struct fpimg in, out, want;
	struct sigaction sa = { .sa_sigaction = on_usr1, .sa_flags = SA_SIGINFO };
	long bad = 0;

	sigaction(SIGUSR1, &sa, NULL);
	for (int i = 0; i < 200; i++) {
		make_image(&in, 3000 + i);
		want = in;
		sig_modify = i & 1;
		if (sig_modify) {
			want.ymm[3][0] ^= 0xff;
			want.ymm[7][16] ^= 0xff;
		}
		sig_expect = &in;
		fp_syscall(&in, &out, SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1);
		bad += !same_image(&want, &out);
	}
	report("signal-frame", !bad && !sig_bad && sig_seen == 200, bad * 1000 + sig_bad);
}

/* Context switches: more threads than CPUs, yielding, sleeping, spinning and being signalled. */
static volatile int storm_stop;
static long storm_bad;

static void on_storm(int sig)
{
	(void)sig;
	clobber_fp();
}

static void *storm_thread(void *arg)
{
	uint64_t id = (uintptr_t)arg;
	struct fpimg in, out;
	struct timespec nap = { 0, 100000 };

	for (int i = 0; i < 600; i++) {
		make_image(&in, id << 20 | i);
		if (i % 3 == 0)
			fp_syscall(&in, &out, SYS_sched_yield, 0, 0, 0);
		else if (i % 3 == 1)
			fp_spin(&in, &out, 2000 + (i & 63) * 100);
		else
			fp_syscall(&in, &out, SYS_nanosleep, (long)&nap, 0, 0);
		if (!same_image(&in, &out))
			__atomic_add_fetch(&storm_bad, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void *storm_signaller(void *arg)
{
	pthread_t *threads = arg;

	for (unsigned int i = 0; !storm_stop; i++) {
		pthread_kill(threads[i % 16], SIGUSR2);
		usleep(200);
	}
	return NULL;
}

static void test_storm(void)
{
	struct sigaction sa = { .sa_handler = on_storm, .sa_flags = SA_RESTART };
	pthread_t threads[16], signaller;
	int made = 0;

	sigaction(SIGUSR2, &sa, NULL);
	storm_stop = 0;
	for (int i = 0; i < 16; i++)
		made += !pthread_create(&threads[i], NULL, storm_thread, (void *)(uintptr_t)(i + 1));
	/* Workers stay joinable, so a signal to one that has finished is harmless. */
	int signalling = made == 16 && !pthread_create(&signaller, NULL, storm_signaller, threads);

	for (int i = 0; i < 16 && i < made; i++) {
		while (pthread_tryjoin_np(threads[i], NULL) == EBUSY)
			usleep(1000);
		if (signalling && !storm_stop) {	/* stop before the first joined handle can be signalled again */
			storm_stop = 1;
			pthread_join(signaller, NULL);
		}
	}
	report("context-switch", made == 16 && signalling && !storm_bad, storm_bad);
}

static int exec_check(void)
{
	uint32_t mxcsr;
	uint16_t cw;

	__asm__ volatile("stmxcsr %0\n\tfnstcw %1" : "=m" (mxcsr), "=m" (cw));
	return !(mxcsr == 0x1f80 && cw == 0x037f);
}

static void test_exec(const char *self)
{
	static struct fpimg in, out;
	char *argv[] = { (char *)self, "execcheck", NULL };
	long bad = 0;

	for (int i = 0; i < 20; i++) {
		make_image(&in, 4000 + i * 4 + 5);	/* non-default rounding in both words */
		pid_t pid = fork();

		if (!pid) {
			fp_syscall(&in, &out, SYS_execve, (long)self, (long)argv, (long)environ);
			_exit(2);
		}
		bad += pid < 0 || wait_status(pid) != 0;
	}
	report("exec-reset", !bad, bad);
}

static int image_in_xsave(const uint8_t *x, const struct fpimg *img)
{
	for (int i = 0; i < 16; i++)
		if (memcmp(x + 160 + 16 * i, img->ymm[i], 16) || memcmp(x + XSAVE_YMMH + 16 * i, img->ymm[i] + 16, 16))
			return 0;
	return !memcmp(x + 24, &img->mxcsr, 4) && !memcmp(x, &img->fcw, 2);
}

static void test_ptrace(void)
{
	static struct fpimg in, out, want;
	static uint8_t x[16384];
	long bad = 0;

	for (int i = 0; i < 20; i++) {
		make_image(&in, 5000 + i);
		want = in;
		want.ymm[5][1] ^= 0xff;
		want.ymm[11][20] ^= 0xff;
		pid_t pid = fork();

		if (!pid) {
			ptrace(PTRACE_TRACEME, 0, 0, 0);
			fp_syscall(&in, &out, SYS_kill, getpid(), SIGSTOP, 0);
			_exit(!same_image(&want, &out));
		}
		int status;
		struct iovec iov = { x, sizeof(x) };
		struct user_fpregs_struct fpregs;

		if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status)) {
			bad += 1;
			continue;
		}
		if (ptrace(PTRACE_GETREGSET, pid, NT_X86_XSTATE, &iov) || iov.iov_len < XSAVE_YMMH + 256 || !image_in_xsave(x, &in) ||
		    (x[464] & 7) != 7)
			bad += 100;
		if (ptrace(PTRACE_GETFPREGS, pid, 0, &fpregs) || memcmp((uint8_t *)fpregs.xmm_space, in.ymm[0], 16) ||
		    fpregs.mxcsr != in.mxcsr)
			bad += 10000;
		x[160 + 16 * 5 + 1] ^= 0xff;
		x[XSAVE_YMMH + 16 * 11 + 4] ^= 0xff;
		/* The length GETREGSET reported must be one SETREGSET accepts. */
		if (ptrace(PTRACE_SETREGSET, pid, NT_X86_XSTATE, &iov)) {
			report("ptrace-setregset", 0, errno);
			bad += 1000000;
		}
		if (ptrace(PTRACE_CONT, pid, 0, 0))
			bad += 10000000;
		status = wait_status(pid);
		bad += status != 0;
	}
	report("ptrace-regset", !bad, bad);
}

/* NT_X86_XSTATE of the single thread of the core file at @path. */
static int core_has_image(const char *path, const struct fpimg *img)
{
	int fd = open(path, O_RDONLY), found = 0;
	struct stat st;
	uint8_t *m;

	if (fd < 0 || fstat(fd, &st) || (size_t)st.st_size < sizeof(Elf64_Ehdr))
		return -1;
	m = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (m == MAP_FAILED)
		return -1;
	const Elf64_Ehdr *eh = (const void *)m;
	const Elf64_Phdr *ph = (const void *)(m + eh->e_phoff);

	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_NOTE)
			continue;
		for (uint64_t off = ph[i].p_offset; off + sizeof(Elf64_Nhdr) <= ph[i].p_offset + ph[i].p_filesz;) {
			const Elf64_Nhdr *n = (const void *)(m + off);
			uint64_t desc = off + sizeof(*n) + ((n->n_namesz + 3) & ~3u);

			if (n->n_type == NT_X86_XSTATE)
				found |= n->n_descsz >= XSAVE_YMMH + 256 && image_in_xsave(m + desc, img);
			off = desc + ((n->n_descsz + 3) & ~3u);
		}
	}
	munmap(m, st.st_size);
	return found;
}

static void test_coredump(void)
{
	static struct fpimg in, out;
	char pattern[128] = "";
	int fd = open("/proc/sys/kernel/core_pattern", O_RDONLY);

	if (fd >= 0) {
		if (read(fd, pattern, sizeof(pattern) - 1) < 0)
			pattern[0] = 0;
		close(fd);
	}
	if (pattern[0] == '|') {
		printf("{\"fixture\":\"xstate_fork\",\"case\":\"coredump\",\"skipped\":\"core_pattern is a pipe\"}\n");
		return;
	}
	make_image(&in, 6001);
	pid_t pid = fork();

	if (!pid) {
		struct rlimit lim = { RLIM_INFINITY, RLIM_INFINITY };

		setrlimit(RLIMIT_CORE, &lim);
		fp_syscall(&in, &out, SYS_kill, getpid(), SIGABRT, 0);
		_exit(2);
	}
	int status = wait_status(pid);
	char with_pid[32];

	snprintf(with_pid, sizeof(with_pid), "core.%d", pid);
	int got = core_has_image(access(with_pid, R_OK) ? "core" : with_pid, &in);

	report("coredump", WIFSIGNALED(status) && WCOREDUMP(status) && got == 1, got);
	unlink("core");
	unlink(with_pid);
}

/* The 32-bit companion (fixtures/xstate_ia32.c), when it was put beside this binary. */
static void test_ia32(const char *self)
{
	char path[512];
	const char *slash = strrchr(self, '/');

	snprintf(path, sizeof(path), "%.*sxstate_ia32-linux", slash ? (int)(slash - self + 1) : 0, self);
	if (access(path, X_OK)) {
		printf("{\"fixture\":\"xstate_fork\",\"case\":\"ia32\",\"skipped\":\"no 32-bit companion\"}\n");
		return;
	}
	pid_t pid = fork();

	if (!pid) {
		execl(path, path, (char *)NULL);
		_exit(127);
	}
	int status = wait_status(pid);

	report("ia32-signal-fork", status == 0, status);
}

static void show_file(const char *tag, const char *path)
{
	char buf[1024];
	int fd = open(path, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);

	if (fd >= 0)
		close(fd);
	if (n < 0)
		return;
	buf[n] = 0;
	printf("--- %s %s\n%s", tag, path, buf);
	fflush(stdout);
}

static long meminfo_kib(const char *key)
{
	char line[128];
	FILE *f = fopen("/proc/meminfo", "r");
	long value = -1;

	while (f && fgets(line, sizeof(line), f))
		if (!strncmp(line, key, strlen(key)))
			value = atol(line + strlen(key) + 1);
	if (f)
		fclose(f);
	return value;
}

#define PIPE_PAGES 256
#define MAX_PIPES 4096

/* Alternate one page into a kept and a dropped pipe until @floor_kib stays free, then close the dropped ones. */
static long fragment(long floor_kib)
{
	static int keep[MAX_PIPES][2], drop[MAX_PIPES][2];
	static char page[4096];
	long pairs = 0, pages = 0;
	int full = 0;

	while (!full && pairs < MAX_PIPES) {
		if (pipe(keep[pairs]) || pipe(drop[pairs]) || fcntl(keep[pairs][1], F_SETPIPE_SZ, PIPE_PAGES * 4096) < 0 ||
		    fcntl(drop[pairs][1], F_SETPIPE_SZ, PIPE_PAGES * 4096) < 0)
			break;
		for (int i = 0; i < PIPE_PAGES && !full; i++, pages++) {
			if (write(keep[pairs][1], page, sizeof(page)) != sizeof(page) || write(drop[pairs][1], page, sizeof(page)) != sizeof(page))
				full = 1;
			if (!(i % 32) && meminfo_kib("MemFree:") < floor_kib)
				full = 1;
		}
		pairs++;
	}
	for (long i = 0; i < pairs; i++) {
		close(drop[i][0]);
		close(drop[i][1]);
	}
	return pages;
}

static int hold_pipe[2];

static void *hold_thread(void *arg)
{
	char c;

	(void)arg;
	while (read(hold_pipe[0], &c, 1) < 0 && errno == EINTR)
		;
	return NULL;
}

static void test_frag(int threads, int forks)
{
	struct rlimit files = { 65536, 65536 };
	pthread_attr_t attr;
	pthread_t *t = calloc(threads, sizeof(*t));
	int made = 0, forked = 0, err = 0;

	setrlimit(RLIMIT_NOFILE, &files);
	if (pipe(hold_pipe) || !t)
		exit(2);
	long pages = fragment(6 * 1024);

	printf("{\"fixture\":\"xstate_fork\",\"event\":\"fragmented\",\"pipe_page_pairs\":%ld,\"mem_free_kib\":%ld}\n", pages, meminfo_kib("MemFree:"));
	show_file("fragmented", "/proc/buddyinfo");
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 65536);
	while (made < threads && !(err = pthread_create(&t[made], &attr, hold_thread, NULL)))
		made++;
	printf("{\"fixture\":\"xstate_fork\",\"event\":\"threads\",\"made\":%d,\"errno\":%d}\n", made, err);
	report("frag-threads", made == threads, made);
	err = 0;
	while (forked < forks) {
		pid_t pid = fork();

		if (!pid)
			_exit(0);
		if (pid < 0 || wait_status(pid) != 0) {
			err = errno;
			break;
		}
		forked++;
	}
	printf("{\"fixture\":\"xstate_fork\",\"event\":\"forks\",\"made\":%d,\"errno\":%d}\n", forked, err);
	report("frag-forks", forked == forks, forked);
	show_file("after", "/proc/buddyinfo");
	close(hold_pipe[1]);
	for (int i = 0; i < made; i++)
		pthread_join(t[i], NULL);
}

/* Fork failing on a forced allocation failure (CONFIG_FAILSLAB with the stacktrace filter: only allocations of this
 * process whose stack passes through one named function fail). */
#define FAILSLAB "/sys/kernel/debug/failslab/"
#define FAIL_FORKS 2000

static int put(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	int ok = fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value);

	if (fd >= 0)
		close(fd);
	return ok;
}

/* [start, end) of a kernel function: its /proc/kallsyms address and the next higher one. */
static int function_range(const char *name, unsigned long *start, unsigned long *end)
{
	char line[256], symbol[128], type;
	unsigned long address;
	FILE *f = fopen("/proc/kallsyms", "r");

	*start = 0;
	*end = ~0UL;
	while (f && fgets(line, sizeof(line), f))
		if (sscanf(line, "%lx %c %127s", &address, &type, symbol) == 3 && !strcmp(symbol, name))
			*start = address;
	if (f)
		rewind(f);
	while (f && fgets(line, sizeof(line), f))
		if (sscanf(line, "%lx", &address) == 1 && address > *start && address < *end)
			*end = address;
	if (f)
		fclose(f);
	return *start && *end != ~0UL;
}

/* Objects in use in the caches a fork allocates from that matter here: task_struct and the 4 KiB kmalloc caches (the images). */
static void slab_objects(long *tasks, long *images)
{
	char line[256], name[64];
	long active;
	FILE *f;

	sync();
	sleep(1);	/* RCU-delayed task frees */
	/* Return the per-CPU slabs: their free objects otherwise count as in use (about a hundred, varying with the CPU). */
	put("/sys/kernel/slab/task_struct/shrink", "1");
	put("/sys/kernel/slab/kmalloc-4k/shrink", "1");
	put("/sys/kernel/slab/kmalloc-cg-4k/shrink", "1");
	*tasks = *images = 0;
	f = fopen("/proc/slabinfo", "r");
	while (f && fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%63s %ld", name, &active) != 2)
			continue;
		if (!strcmp(name, "task_struct"))
			*tasks += active;
		else if (!strncmp(name, "kmalloc-", 8) && strlen(name) > 3 && !strcmp(name + strlen(name) - 3, "-4k"))
			*images += active;
	}
	if (f)
		fclose(f);
}

static void fail_in(const char *function)
{
	unsigned long start, end;
	char low[32], high[32], label[96];
	long tasks0, images0, tasks1, images1;
	int enomem = 0, other = 0;

	if (!function_range(function, &start, &end)) {
		report(function, 0, -ENOENT);
		return;
	}
	snprintf(low, sizeof(low), "0x%lx", start);
	snprintf(high, sizeof(high), "0x%lx", end);
	slab_objects(&tasks0, &images0);
	if (!put(FAILSLAB "require-end", high) || !put(FAILSLAB "require-start", low) || !put(FAILSLAB "probability", "100") ||
	    !put("/proc/self/make-it-fail", "1")) {
		report(function, 0, -errno);
		return;
	}
	for (int i = 0; i < FAIL_FORKS; i++) {
		long pid = syscall(SYS_fork);

		if (!pid)
			_exit(0);
		if (pid < 0 && errno == ENOMEM)
			enomem++;
		else
			other++;
		if (pid > 0)
			wait_status(pid);
	}
	put("/proc/self/make-it-fail", "0");
	put(FAILSLAB "probability", "0");
	slab_objects(&tasks1, &images1);
	printf("{\"fixture\":\"xstate_fork\",\"event\":\"failfork\",\"function\":\"%s\",\"forks\":%d,\"enomem\":%d,\"other\":%d,"
	       "\"task_struct\":[%ld,%ld],\"kmalloc_4k\":[%ld,%ld]}\n", function, FAIL_FORKS, enomem, other, tasks0, tasks1, images0, images1);
	snprintf(label, sizeof(label), "enomem-%s", function);
	report(label, enomem == FAIL_FORKS && !other, enomem);
	snprintf(label, sizeof(label), "no-leak-%s", function);
	report(label, tasks1 - tasks0 < 50 && images1 - images0 < 50, images1 - images0);
}

static void test_failfork(void)
{
	long tasks0, images0, tasks1, images1;
	pthread_t held[200];
	pthread_attr_t attr;
	int made = 0;

	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
	if (access(FAILSLAB "require-start", W_OK)) {
		report("failslab-available", 0, errno);
		return;
	}
	/* The counter used below does see the images: it moves with live threads. */
	if (pipe(hold_pipe))
		exit(2);
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 65536);
	slab_objects(&tasks0, &images0);
	while (made < 200 && !pthread_create(&held[made], &attr, hold_thread, NULL))
		made++;
	slab_objects(&tasks1, &images1);
	printf("{\"fixture\":\"xstate_fork\",\"event\":\"control\",\"threads\":%d,\"task_struct\":[%ld,%ld],\"kmalloc_4k\":[%ld,%ld]}\n",
	       made, tasks0, tasks1, images0, images1);
	report("counter-sees-images", made == 200 && tasks1 - tasks0 >= 150 && images1 - images0 >= 150, images1 - images0);
	close(hold_pipe[1]);
	for (int i = 0; i < made; i++)
		pthread_join(held[i], NULL);

	put(FAILSLAB "probability", "0");
	put(FAILSLAB "interval", "1");
	put(FAILSLAB "times", "-1");
	put(FAILSLAB "space", "0");
	put(FAILSLAB "verbose", "0");
	put(FAILSLAB "ignore-gfp-wait", "N");
	put(FAILSLAB "cache-filter", "N");
	put(FAILSLAB "task-filter", "Y");
	put(FAILSLAB "stacktrace-depth", "32");
	fail_in("lkl_xstate_alloc");			/* the image itself */
	fail_in("lkl_sched_host_priority_alloc");	/* later in copy_thread: the image exists and must be freed */

	/* With injection off again the same process forks. */
	long pid = syscall(SYS_fork);

	if (!pid)
		_exit(0);
	report("fork-after", pid > 0 && wait_status(pid) == 0, pid > 0 ? 0 : -errno);
}

int main(int argc, char **argv)
{
	unsigned int a, b, c, d;
	char self[512];
	ssize_t n;

	if (argc > 1 && !strcmp(argv[1], "execcheck"))
		return exec_check();
	n = readlink("/proc/self/exe", self, sizeof(self) - 1);
	if (n < 0)
		return 2;
	self[n] = 0;
	if (argc > 1 && !strcmp(argv[1], "frag")) {
		test_frag(argc > 2 ? atoi(argv[2]) : 1000, argc > 3 ? atoi(argv[3]) : 500);
	} else if (argc > 1 && !strcmp(argv[1], "failfork")) {
		test_failfork();
	} else if (argc > 1 && !strcmp(argv[1], "state")) {
		if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_AVX) || !(c & bit_OSXSAVE)) {
			report("avx-present", 0, 0);
			return 1;
		}
		/* The core file needs a writable directory. */
		if (chdir(!access("/tmp", W_OK) ? "/tmp" : !access("/mnt", W_OK) ? "/mnt" : "."))
			return 2;
		const char *only = argc > 2 ? argv[2] : NULL;

#define CASE(name, call) do { if (!only || !strcmp(only, name)) call; } while (0)
		CASE("fork", test_fork());
		CASE("clone", test_clone());
		CASE("signal", test_signal());
		CASE("switch", test_storm());
		CASE("exec", test_exec(self));
		CASE("ptrace", test_ptrace());
		CASE("coredump", test_coredump());
		CASE("ia32", test_ia32(self));
	} else {
		fprintf(stderr, "usage: %s state [fork|clone|signal|switch|exec|ptrace|coredump|ia32] | frag [threads forks] | failfork\n", argv[0]);
		return 2;
	}
	printf("{\"fixture\":\"xstate_fork\",\"event\":\"done\",\"failures\":%d}\n", failures);
	return failures != 0;
}
