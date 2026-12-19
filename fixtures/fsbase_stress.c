/* fsbase_stress.c: a thread's FS base must never be lost or changed behind its back: across syscalls, sleeps, signals, migration between CPUs, page faults on the TLS page itself
 * (swapped out under memory pressure), fork, and arch_prctl(ARCH_SET_FS) switches.
 *
 * Why: Borderlands 4's first fault in three boots was a read at 0xffffffffffffffe8 = %fs:-0x18 with an FS base of 0 (Wine and glibc read their TLS at negative offsets from FS),
 * after which the crash handler, reading TLS the same way, called through NULL (a fetch at 0) 43 million times.  The storms ran under heavy swap.
 *
 * Two kinds of worker threads, a hog and a kicker:
 *   A  ordinary glibc threads (pthread_create: CLONE_SETTLS bridging).  Between random operations each checks `%fs:0` == its pthread_self() and a block of __thread variables
 *      (static TLS = negative offsets from FS, the exact shape of the BL4 fault) against its pattern.  A lost base makes glibc itself fault, so that is a failure too.
 *   B  raw-syscall threads that move their FS to a private 8 KiB TCB of their own with arch_prctl(ARCH_SET_FS) (and back to glibc's now and then) and run only inline-asm syscalls
 *      while it is moved, so nothing depends on libc: after every operation `%fs:0` (self pointer), `%fs:0x28` (canary) and `%fs:-8..-0x40` (patterns) and ARCH_GET_FS are verified.
 *   operations: sched_yield, nanosleep, futex wait with timeout, a random page of the hog region (a swap-in when memory is short), MADV_PAGEOUT of the thread's own TCB / TLS page (the
 *   next %fs read faults), a signal to itself and signals from the kicker (the handler runs on a sigaltstack, no libc), sched_setaffinity to a random CPU (migration), mprotect of a
 *   page, fork (the child verifies its own FS and exits).
 *   hog: random reads and writes over `hog MiB` of anonymous memory (more than the guest's RAM with a swap disk).  kicker: SIGUSR1 at random workers.
 * A failure prints one JSON `mismatch` (raw write, no libc) with the operation history and exits 1.
 *
 * usage: fsbase_stress run <seconds> <A threads> <B threads> <hog MiB> <swap dev | -> <zswap 0|1> [opmask hex=fff]      (swap dev "-": no swap, the hog should then be small)
 * build: gcc -std=gnu11 -O2 -static -pthread -fno-pie -no-pie -fno-stack-protector -o fsbase_stress fsbase_stress.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PAGE 4096UL
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003

static volatile int g_stop;
static uint8_t *g_hog;
static size_t g_hog_bytes;
static int g_ncpu = 1;
static volatile uint64_t g_sig_hits, g_ops_a, g_ops_b, g_forks;
static unsigned g_opmask = 0xfff;			/* bit n: operation n enabled (the 8th argument, hex) */
static volatile uint64_t g_opn[2][12], g_opns[2][12];	/* per operation: count and total nanoseconds, kind A and B */

static inline uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static inline long rsc(long nr, long a, long b, long c, long d, long e, long f)
{
	long ret;
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	register long r9 __asm__("r9") = f;

	__asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
	return ret;
}

static void raw_puts(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	rsc(SYS_write, 1, (long)s, (long)n, 0, 0, 0);
}

static void raw_hex(char *out, uint64_t v)
{
	int i;

	for (i = 15; i >= 0; i--, v >>= 4)
		out[i] = "0123456789abcdef"[v & 15];
	out[16] = 0;
}

struct W {
	int id, kind;
	uint64_t tcb, pat[8], canary;
	volatile int op_hist[8];
	volatile int hist_n;
	long tid;
	char *own;				/* B: the private 8 KiB TCB block */
};
static struct W *Ws;
static int g_nw;

/* the fail path touches no TLS: raw writes only */
static __attribute__((noreturn, noinline)) void fail(struct W *w, const char *what, uint64_t got, uint64_t want, int op)
{
	char a[17], b[17], c[17], line[400], *p = line;
	const char *s;
	uint64_t fs = 0;
	int i;

	rsc(SYS_arch_prctl, ARCH_GET_FS, (long)&fs, 0, 0, 0, 0);
	raw_hex(a, got); raw_hex(b, want); raw_hex(c, fs);
	s = "{\"fixture\":\"fsbase_stress\",\"event\":\"mismatch\",\"kind\":\""; while (*s) *p++ = *s++;
	*p++ = w->kind ? 'B' : 'A';
	s = "\",\"worker\":"; while (*s) *p++ = *s++;
	*p++ = (char)('0' + (w->id / 10) % 10); *p++ = (char)('0' + w->id % 10);
	s = ",\"what\":\""; while (*s) *p++ = *s++;
	while (*what) *p++ = *what++;
	s = "\",\"got\":\"0x"; while (*s) *p++ = *s++;
	for (i = 0; a[i]; i++) *p++ = a[i];
	s = "\",\"want\":\"0x"; while (*s) *p++ = *s++;
	for (i = 0; b[i]; i++) *p++ = b[i];
	s = "\",\"arch_prctl_get_fs\":\"0x"; while (*s) *p++ = *s++;
	for (i = 0; c[i]; i++) *p++ = c[i];
	s = "\",\"op\":"; while (*s) *p++ = *s++;
	*p++ = (char)('0' + (op / 10) % 10); *p++ = (char)('0' + op % 10);
	s = ",\"history\":\""; while (*s) *p++ = *s++;
	for (i = 0; i < 8; i++) { *p++ = (char)('a' + (w->op_hist[(w->hist_n + i) & 7] & 15)); }
	*p++ = '"'; *p++ = '}'; *p++ = '\n'; *p = 0;
	raw_puts(line);
	rsc(SYS_exit_group, 1, 0, 0, 0, 0, 0);
	__builtin_unreachable();
}

static __thread uint64_t tl[8];			/* static TLS: negative offsets from FS (variant II), like the BL4 fault */

static inline uint64_t fs0(void)
{
	uint64_t v;

	__asm__ volatile("mov %%fs:0,%0" : "=r"(v));
	return v;
}

/* the check of kind A (glibc thread) */
static inline void check_a(struct W *w, int op)
{
	int i;
	uint64_t fs = 0;

	if (fs0() != w->tcb)
		fail(w, "fs:0 != pthread_self", fs0(), w->tcb, op);
	for (i = 0; i < 8; i++)
		if (((volatile uint64_t *)tl)[i] != w->pat[i])
			fail(w, "static TLS slot (negative fs offset)", ((volatile uint64_t *)tl)[i], w->pat[i], op);
	rsc(SYS_arch_prctl, ARCH_GET_FS, (long)&fs, 0, 0, 0, 0);
	if (fs != w->tcb)
		fail(w, "ARCH_GET_FS", fs, w->tcb, op);
}

/* the check of kind B: FS is the private TCB */
static inline void check_b(struct W *w, int op)
{
	uint64_t fs = 0, a, b, c;
	int i;

	__asm__ volatile("mov %%fs:0,%0" : "=r"(a));
	if (a != w->tcb)
		fail(w, "fs:0 != private tcb", a, w->tcb, op);
	__asm__ volatile("mov %%fs:0x28,%0" : "=r"(b));
	if (b != w->canary)
		fail(w, "fs:0x28 canary", b, w->canary, op);
	for (i = 1; i <= 8; i++) {
		c = *(volatile uint64_t *)(w->tcb - 8 * (uint64_t)i);
		__asm__ volatile("mov %%fs:-0x8,%0" : "=r"(a));
		if (i == 1 && a != c)
			fail(w, "fs:-8", a, c, op);
		if (c != w->pat[i - 1])
			fail(w, "private tls memory", c, w->pat[i - 1], op);
	}
	__asm__ volatile("mov %%fs:-0x18,%0" : "=r"(a));
	if (a != w->pat[2])
		fail(w, "fs:-0x18", a, w->pat[2], op);
	rsc(SYS_arch_prctl, ARCH_GET_FS, (long)&fs, 0, 0, 0, 0);
	if (fs != w->tcb)
		fail(w, "ARCH_GET_FS", fs, w->tcb, op);
}

static __attribute__((optimize("no-stack-protector"))) void on_usr1(int s, siginfo_t *si, void *uc)
{
	(void)s; (void)si; (void)uc;
	__atomic_add_fetch(&g_sig_hits, 1, __ATOMIC_RELAXED);
}

static __attribute__((optimize("no-stack-protector"))) void on_segv(int s, siginfo_t *si, void *vuc)
{
	char a[17], b[17], c[17], line[300], *p = line;
	const char *t;
	uint64_t fs = 0;
	int i;
	ucontext_t *uc = vuc;

	(void)s;
	rsc(SYS_arch_prctl, ARCH_GET_FS, (long)&fs, 0, 0, 0, 0);
	raw_hex(a, (uint64_t)si->si_addr); raw_hex(b, (uint64_t)uc->uc_mcontext.gregs[REG_RIP]); raw_hex(c, fs);
	t = "{\"fixture\":\"fsbase_stress\",\"event\":\"mismatch\",\"what\":\"SIGSEGV\",\"addr\":\"0x"; while (*t) *p++ = *t++;
	for (i = 0; a[i]; i++) *p++ = a[i];
	t = "\",\"rip\":\"0x"; while (*t) *p++ = *t++;
	for (i = 0; b[i]; i++) *p++ = b[i];
	t = "\",\"arch_prctl_get_fs\":\"0x"; while (*t) *p++ = *t++;
	for (i = 0; c[i]; i++) *p++ = c[i];
	*p++ = '"'; *p++ = '}'; *p++ = '\n'; *p = 0;
	raw_puts(line);
	rsc(SYS_exit_group, 1, 0, 0, 0, 0, 0);
}

static uint64_t rnd(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x << 13; x ^= x >> 7; x ^= x << 17;
	return *s = x;
}

static void touch_hog(uint64_t r)
{
	volatile uint8_t *p = g_hog + (r % (g_hog_bytes / PAGE)) * PAGE;

	if (r & 1)
		p[(r >> 12) & 0xfff] = (uint8_t)r;
	else
		(void)p[(r >> 12) & 0xfff];
}

static void *worker_a(void *arg)
{
	struct W *w = arg;
	uint64_t seed = 0x2545f4914f6cdd1dull * (uint64_t)(w->id + 3);
	int i, nops = 0;
	stack_t ss;
	struct timespec ts;
	int futex_word = 0;

	ss.ss_sp = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ss.ss_size = 64 * 1024;
	ss.ss_flags = 0;
	sigaltstack(&ss, NULL);
	w->tid = rsc(SYS_gettid, 0, 0, 0, 0, 0, 0);
	w->tcb = (uint64_t)pthread_self();
	for (i = 0; i < 8; i++)
		w->pat[i] = tl[i] = 0xa000000000000000ull | ((uint64_t)w->id << 32) | (uint64_t)(i * 0x1111);
	check_a(w, 99);
	while (!g_stop) {
		uint64_t r = rnd(&seed);
		int op = (int)(r % 12);
		uint64_t t0;

		if (!(g_opmask >> op & 1))
			continue;
		t0 = now_ns();
		w->op_hist[w->hist_n++ & 7] = op;
		switch (op) {
		case 0: sched_yield(); break;
		case 1: ts.tv_sec = 0; ts.tv_nsec = 20000 + (long)(r >> 8) % 400000; nanosleep(&ts, NULL); break;
		case 2: ts.tv_sec = 0; ts.tv_nsec = 100000; rsc(SYS_futex, (long)&futex_word, 0x80 /* WAIT_PRIVATE */, 0, (long)&ts, 0, 0); break;
		case 3: touch_hog(r >> 16); break;
		case 4: madvise((void *)(w->tcb & ~(PAGE - 1)), PAGE, MADV_PAGEOUT); break;	/* the TCB / TLS page goes out; the next %fs read faults */
		case 5: rsc(SYS_tgkill, getpid(), w->tid, SIGUSR1, 0, 0, 0); break;
		case 6: { cpu_set_t m; CPU_ZERO(&m); CPU_SET((int)((r >> 20) % (unsigned)g_ncpu), &m); sched_setaffinity(0, sizeof(m), &m); break; }
		case 7: { void *pg = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (pg != MAP_FAILED) { *(volatile char *)pg = 1; mprotect(pg, PAGE, PROT_NONE); mprotect(pg, PAGE, PROT_READ | PROT_WRITE); munmap(pg, PAGE); } break; }
		case 8: touch_hog(r >> 16); touch_hog(r >> 24); break;
		case 9: madvise((void *)((uint64_t)tl & ~(PAGE - 1)), PAGE, MADV_PAGEOUT); break;
		case 10:
			if (!(r & 0xf0)) {			/* fork: the child verifies its FS and static TLS */
				pid_t c = fork();

				if (c == 0) {
					check_a(w, 98);
					_exit(0);
				}
				if (c > 0) {
					int st;

					waitpid(c, &st, 0);
					__atomic_add_fetch(&g_forks, 1, __ATOMIC_RELAXED);
					if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
						fail(w, "forked child failed", (uint64_t)st, 0, 98);
				}
			}
			break;
		default: usleep(100); break;
		}
		check_a(w, op);
		__atomic_add_fetch(&g_opn[0][op], 1, __ATOMIC_RELAXED);
		__atomic_add_fetch(&g_opns[0][op], now_ns() - t0, __ATOMIC_RELAXED);
		nops++;
		if (!(nops & 255))
			__atomic_add_fetch(&g_ops_a, 256, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void *worker_b(void *arg)
{
	struct W *w = arg;
	uint64_t seed = 0x9e3779b97f4a7c15ull * (uint64_t)(w->id + 7), glibc_fs;
	int i, nops = 0, futex_word = 0;
	stack_t ss;
	struct timespec ts;
	long self;

	ss.ss_sp = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ss.ss_size = 64 * 1024;
	ss.ss_flags = 0;
	sigaltstack(&ss, NULL);
	w->own = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	w->tid = self = rsc(SYS_gettid, 0, 0, 0, 0, 0, 0);
	glibc_fs = (uint64_t)pthread_self();
	w->tcb = (uint64_t)(w->own + PAGE);
	w->canary = 0xc0ffee0000000000ull ^ ((uint64_t)w->id << 16) ^ 0x5eed;
	*(volatile uint64_t *)w->tcb = w->tcb;
	*(volatile uint64_t *)(w->tcb + 0x28) = w->canary;
	for (i = 0; i < 8; i++) {
		w->pat[i] = 0xb000000000000000ull | ((uint64_t)w->id << 32) | (uint64_t)(i * 0x2222);
		*(volatile uint64_t *)(w->tcb - 8 * (uint64_t)(i + 1)) = w->pat[i];
	}
	rsc(SYS_arch_prctl, ARCH_SET_FS, (long)w->tcb, 0, 0, 0, 0);	/* from here on: raw syscalls and inline asm only (the glibc TLS is not reachable) */
	check_b(w, 99);
	while (!g_stop) {
		uint64_t r = rnd(&seed);
		int op = (int)(r % 12);

		if (!(g_opmask >> op & 1))
			continue;
		w->op_hist[w->hist_n++ & 7] = op;
		switch (op) {
		case 0: rsc(SYS_sched_yield, 0, 0, 0, 0, 0, 0); break;
		case 1: ts.tv_sec = 0; ts.tv_nsec = 20000 + (long)(r >> 8) % 400000; rsc(SYS_nanosleep, (long)&ts, 0, 0, 0, 0, 0); break;
		case 2: ts.tv_sec = 0; ts.tv_nsec = 100000; rsc(SYS_futex, (long)&futex_word, 0x80, 0, (long)&ts, 0, 0); break;
		case 3: touch_hog(r >> 16); break;
		case 4: rsc(SYS_madvise, (long)(w->tcb & ~(PAGE - 1)), (long)PAGE, MADV_PAGEOUT, 0, 0, 0); break;
		case 5: rsc(SYS_tgkill, (long)rsc(SYS_getpid, 0, 0, 0, 0, 0, 0), self, SIGUSR1, 0, 0, 0); break;
		case 6: { uint64_t m[16] = { 0 }; int c = (int)((r >> 20) % (unsigned)g_ncpu); m[c / 64] = 1ull << (c % 64); rsc(SYS_sched_setaffinity, 0, 128, (long)m, 0, 0, 0); break; }
		case 7: rsc(SYS_mprotect, (long)(w->own), (long)PAGE, 0 /* PROT_NONE */, 0, 0, 0); rsc(SYS_mprotect, (long)(w->own), (long)PAGE, 3, 0, 0, 0); break;
		case 8: touch_hog(r >> 16); touch_hog(r >> 24); break;
		case 9: rsc(SYS_madvise, (long)(w->own), (long)(2 * PAGE), MADV_PAGEOUT, 0, 0, 0); break;
		case 10:
			if (!(r & 0x3f)) {			/* back to glibc's FS and again to the private one (arch_prctl round trip) */
				rsc(SYS_arch_prctl, ARCH_SET_FS, (long)glibc_fs, 0, 0, 0, 0);
				if (fs0() != glibc_fs)
					fail(w, "after ARCH_SET_FS(glibc): fs:0", fs0(), glibc_fs, op);
				rsc(SYS_arch_prctl, ARCH_SET_FS, (long)w->tcb, 0, 0, 0, 0);
			}
			break;
		default: rsc(SYS_getpid, 0, 0, 0, 0, 0, 0); break;
		}
		check_b(w, op);
		__atomic_add_fetch(&g_opn[1][op], 1, __ATOMIC_RELAXED);
		nops++;
		if (!(nops & 255))
			__atomic_add_fetch(&g_ops_b, 256, __ATOMIC_RELAXED);
	}
	rsc(SYS_arch_prctl, ARCH_SET_FS, (long)glibc_fs, 0, 0, 0, 0);
	return NULL;
}

static void *hog(void *arg)
{
	uint64_t seed = 0x1234567ull;

	(void)arg;
	while (!g_stop) {
		int i;

		for (i = 0; i < 64; i++)
			touch_hog(rnd(&seed));
		/* reclaim on demand: swap churn without needing a region larger than the RAM */
		madvise(g_hog + (rnd(&seed) % (g_hog_bytes / PAGE - 64)) * PAGE, 64 * PAGE, MADV_PAGEOUT);
	}
	return NULL;
}

static void *kicker(void *arg)
{
	uint64_t seed = 0xfeedull;
	struct timespec ts = { 0, 150000 };

	(void)arg;
	while (!g_stop) {
		struct W *w = &Ws[rnd(&seed) % (unsigned)g_nw];

		if (w->tid)
			rsc(SYS_tgkill, getpid(), w->tid, SIGUSR1, 0, 0, 0);
		nanosleep(&ts, NULL);
	}
	return NULL;
}

static int write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, text, strlen(text));
	close(fd);
	return n < 0 ? -errno : 0;
}

static const char *dev_node(const char *dev, char *out, size_t n)
{
	const char *name = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;
	char path[96], text[32];
	unsigned maj, min;
	FILE *f;

	if (access(dev, F_OK) == 0)
		return dev;
	snprintf(path, sizeof(path), "/sys/block/%s/dev", name);
	f = fopen(path, "r");
	if (f == NULL || fgets(text, sizeof(text), f) == NULL || sscanf(text, "%u:%u", &maj, &min) != 2) {
		if (f != NULL)
			fclose(f);
		return dev;
	}
	fclose(f);
	snprintf(out, n, "/mnt/%s", name);
	unlink(out);
	return mknod(out, S_IFBLK | 0600, makedev(maj, min)) == 0 ? out : dev;
}

static int mkswap_dev(const char *dev, uint64_t pages)
{
	unsigned char *page = calloc(1, PAGE);
	int fd = open(dev, O_WRONLY);
	uint32_t *hdr;

	if (fd < 0 || page == NULL)
		return -errno;
	hdr = (uint32_t *)(page + 1024);
	hdr[0] = 1;
	hdr[1] = (uint32_t)(pages - 1);
	hdr[2] = 0;
	memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
	if (pwrite(fd, page, PAGE, 0) != (ssize_t)PAGE) {
		close(fd);
		return -errno;
	}
	close(fd);
	free(page);
	return 0;
}

static uint64_t vm(const char *key)
{
	char line[256];
	FILE *f = fopen("/proc/vmstat", "r");
	uint64_t v = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		char name[64];
		unsigned long long x;

		if (sscanf(line, "%63s %llu", name, &x) == 2 && !strcmp(name, key))
			v = x;
	}
	fclose(f);
	return v;
}

int main(int argc, char **argv)
{
	int secs, na, nb, i, zswap, swapped = 0;
	uint64_t hog_mib, sw0, sw1, so0, so1, mj0;
	pthread_t *th, hg, kk;
	struct sigaction sa;
	cpu_set_t cs;
	stack_t ss;
	char node[96], path[128];

	if (argc < 8 || strcmp(argv[1], "run")) {
		fprintf(stderr, "usage: fsbase_stress run <seconds> <A threads> <B threads> <hog MiB> <swap dev|-> <zswap 0|1>\n");
		return 2;
	}
	secs = atoi(argv[2]); na = atoi(argv[3]); nb = atoi(argv[4]); hog_mib = strtoull(argv[5], NULL, 10); zswap = atoi(argv[7]);
	if (argc > 8)
		g_opmask = (unsigned)strtoul(argv[8], NULL, 16);
	if (!sched_getaffinity(0, sizeof(cs), &cs))
		g_ncpu = CPU_COUNT(&cs) ? (int)sysconf(_SC_NPROCESSORS_ONLN) : 1;
	if (g_ncpu < 1)
		g_ncpu = 1;
	if (strcmp(argv[6], "-")) {
		const char *dev = dev_node(argv[6], node, sizeof(node));
		uint64_t swap_pages = 0;
		int fd;

		snprintf(path, sizeof(path), "/sys/block/%s/size", strrchr(argv[6], '/') ? strrchr(argv[6], '/') + 1 : argv[6]);
		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			char text[32] = { 0 };

			if (read(fd, text, sizeof(text) - 1) > 0)
				swap_pages = strtoull(text, NULL, 10) / 8;
			close(fd);
		}
		write_file("/sys/module/zswap/parameters/enabled", zswap ? "Y" : "N");
		syscall(SYS_swapoff, dev);
		if (swap_pages < 1024 || mkswap_dev(dev, swap_pages) != 0 || syscall(SYS_swapon, dev, 0) != 0) {
			printf("{\"fixture\":\"fsbase_stress\",\"event\":\"result\",\"ok\":false,\"why\":\"swapon failed errno %d\"}\n", errno);
			return 2;
		}
		swapped = 1;
	}
	g_hog_bytes = (size_t)hog_mib * 1024 * 1024;
	g_hog = mmap(NULL, g_hog_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (g_hog == MAP_FAILED) {
		printf("{\"fixture\":\"fsbase_stress\",\"event\":\"result\",\"ok\":false,\"why\":\"mmap\"}\n");
		return 2;
	}
	madvise(g_hog, g_hog_bytes, MADV_NOHUGEPAGE);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_usr1;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
	sigaction(SIGUSR1, &sa, NULL);
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	sigaction(SIGSEGV, &sa, NULL);
	ss.ss_sp = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ss.ss_size = 64 * 1024;
	ss.ss_flags = 0;
	sigaltstack(&ss, NULL);
	g_nw = na + nb;
	Ws = calloc((size_t)g_nw, sizeof(struct W));
	th = calloc((size_t)g_nw, sizeof(pthread_t));
	sw0 = vm("pswpin"); so0 = vm("pswpout"); mj0 = vm("pgmajfault");
	for (i = 0; i < g_nw; i++) {
		Ws[i].id = i;
		Ws[i].kind = i >= na;
		pthread_create(&th[i], NULL, i >= na ? worker_b : worker_a, &Ws[i]);
	}
	pthread_create(&hg, NULL, hog, NULL);
	pthread_create(&kk, NULL, kicker, NULL);
	sleep((unsigned)secs);
	g_stop = 1;
	for (i = 0; i < g_nw; i++)
		pthread_join(th[i], NULL);
	pthread_join(hg, NULL);
	pthread_join(kk, NULL);
	sw1 = vm("pswpin"); so1 = vm("pswpout");
	printf("{\"fixture\":\"fsbase_stress\",\"event\":\"opstats\",\"opmask\":\"%x\",\"a_n\":[", g_opmask);
	for (i = 0; i < 12; i++)
		printf("%s%llu", i ? "," : "", (unsigned long long)g_opn[0][i]);
	printf("],\"a_us_avg\":[");
	for (i = 0; i < 12; i++)
		printf("%s%llu", i ? "," : "", (unsigned long long)(g_opn[0][i] ? g_opns[0][i] / g_opn[0][i] / 1000 : 0));
	printf("],\"b_n\":[");
	for (i = 0; i < 12; i++)
		printf("%s%llu", i ? "," : "", (unsigned long long)g_opn[1][i]);
	printf("]}\n");
	printf("{\"fixture\":\"fsbase_stress\",\"event\":\"result\",\"ok\":true,\"a\":%d,\"b\":%d,\"hog_mib\":%llu,\"swap\":%d,\"zswap\":%d,\"ops_a\":%llu,\"ops_b\":%llu,\"signals\":%llu,\"forks\":%llu,"
	       "\"pswpin\":%llu,\"pswpout\":%llu,\"majflt\":%llu,\"ncpu\":%d}\n",
	       na, nb, (unsigned long long)hog_mib, swapped, zswap, (unsigned long long)g_ops_a, (unsigned long long)g_ops_b, (unsigned long long)g_sig_hits, (unsigned long long)g_forks,
	       (unsigned long long)(sw1 - sw0), (unsigned long long)(so1 - so0), (unsigned long long)(vm("pgmajfault") - mj0), g_ncpu);
	return 0;
}
